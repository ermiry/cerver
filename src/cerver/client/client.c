#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/avl.h"
#include "cerver/collections/dlist.h"
#include "cerver/collections/internal.h"

#include "cerver/auth/auth.h"
#include "cerver/auth/sessions.h"
#include "cerver/client/client.h"
#include "cerver/client/internal.h"
#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"
#include "cerver/connection/internal.h"
#include "cerver/connection/lifecycle.h"
#include "cerver/connection/registry.h"
#include "cerver/core/cerver.h"
#include "cerver/core/internal.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/events.h"
#include "cerver/handler/handler.h"
#include "cerver/handler/internal.h"
#include "cerver/handler/receive.h"
#include "cerver/network/network.h"
#include "cerver/network/internal.h"
#include "cerver/network/udp.h"
#include "cerver/packets/internal.h"
#include "cerver/packets/packets.h"

#include "cerver/game/game.h"
#include "cerver/game/internal.h"

#include "cerver/threads/thread.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

static u64 next_client_id = 0;

// the clients whose event runs before the handler of their connection starts
static ClientStart *client_starts = NULL;
static pthread_mutex_t client_starts_mutex = PTHREAD_MUTEX_INITIALIZER;

// returns the cerver whose event runs, NULL if the client is not in an event
static Cerver *client_start_cerver (const Client *client) {

	(void) pthread_mutex_lock (&client_starts_mutex);

	const ClientStart *start = client_starts;
	while (start && (start->client != client)) start = start->next;

	Cerver *cerver = start ? start->cerver : NULL;

	(void) pthread_mutex_unlock (&client_starts_mutex);

	return cerver;

}

static bool client_is_starting (const Client *client) { return (client_start_cerver (client) != NULL); }

// the events of the connection run, and its handler has not started
static bool client_connection_is_starting (const Client *client, const Connection *connection) {

	(void) pthread_mutex_lock (&client_starts_mutex);

	const ClientStart *start = client_starts;
	while (start && ((start->client != client) || (start->connection != connection))) start = start->next;

	(void) pthread_mutex_unlock (&client_starts_mutex);

	return (start != NULL);

}

// the cerver forgets the sock fd of a connection that left its client in its event
static void client_start_fd_release (Cerver *cerver, const Client *client, const i32 sock_fd) {

	if (client_get_with_sock_fd (cerver, sock_fd) == client) {
		if (cerver->handler_type == CERVER_HANDLER_TYPE_POLL) (void) cerver_poll_unregister_sock_fd (cerver, sock_fd);

		(void) htab_remove (cerver->client_sock_fd_map, &sock_fd, sizeof (i32));
	}

}

#pragma region aux

ClientConnection *client_connection_aux_new (
	Client *client, Connection *connection
) {

	ClientConnection *cc = (ClientConnection *) malloc (sizeof (ClientConnection));
	if (cc) {
		cc->connection_thread_id = 0;
		cc->client = client;
		cc->connection = connection;
	}

	return cc;

}

void client_connection_aux_delete (ClientConnection *cc) { if (cc) free (cc); }

#pragma endregion

#pragma region stats

// the stats and their packets per type live inside the client
static void client_stats_init (ClientStats *client_stats) {

	(void) memset (client_stats, 0, sizeof (ClientStats));

	client_stats->received_packets = &client_stats->received_packets_storage;
	client_stats->sent_packets = &client_stats->sent_packets_storage;

}

void client_stats_print (Client *client) {

	if (client) {
		if (client->stats) {
			cerver_log_msg ("\nClient's stats:\n");
			cerver_log_msg ("Threshold time:            %ld", client->stats->threshold_time);

			cerver_log_msg ("N receives done:           %lu", client->stats->n_receives_done);

			cerver_log_msg ("Total bytes received:      %lu", client->stats->total_bytes_received);
			cerver_log_msg ("Total bytes sent:          %lu", client->stats->total_bytes_sent);

			cerver_log_msg ("N packets received:        %lu", client->stats->n_packets_received);
			cerver_log_msg ("N packets sent:            %lu", client->stats->n_packets_sent);

			cerver_log_msg ("\nReceived packets:");
			packets_per_type_print (client->stats->received_packets);

			cerver_log_msg ("\nSent packets:");
			packets_per_type_print (client->stats->sent_packets);
		}

		else {
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_CLIENT,
				"Client does not have a reference to a client stats!"
			);
		}
	}

	else {
		cerver_log (
			LOG_TYPE_WARNING, LOG_TYPE_CLIENT,
			"Can't get stats of a NULL client!"
		);
	}

}

// the file stats live inside the client
static void client_file_stats_init (ClientFileStats *file_stats) {

	(void) memset (file_stats, 0, sizeof (ClientFileStats));

}

void client_file_stats_print (Client *client) {

	if (client) {
		if (client->file_stats) {
			cerver_log_msg ("Files requests:                %lu", client->file_stats->n_files_requests);
			cerver_log_msg ("Success requests:              %lu", client->file_stats->n_success_files_requests);
			cerver_log_msg ("Bad requests:                  %lu", client->file_stats->n_bad_files_requests);
			cerver_log_msg ("Files sent:                    %lu", client->file_stats->n_files_sent);
			cerver_log_msg ("Failed files sent:             %lu", client->file_stats->n_bad_files_sent);
			cerver_log_msg ("Files bytes sent:              %lu\n", client->file_stats->n_bytes_sent);

			cerver_log_msg ("Files upload requests:         %lu", client->file_stats->n_files_upload_requests);
			cerver_log_msg ("Success uploads:               %lu", client->file_stats->n_success_files_uploaded);
			cerver_log_msg ("Bad uploads:                   %lu", client->file_stats->n_bad_files_upload_requests);
			cerver_log_msg ("Bad files received:            %lu", client->file_stats->n_bad_files_received);
			cerver_log_msg ("Files bytes received:          %lu\n", client->file_stats->n_bytes_received);
		}
	}

}

#pragma endregion

#pragma region main

const char *client_connections_status_to_string (
	const ClientConnectionsStatus status
) {

	switch (status) {
		#define XX(num, name, string, description) case CLIENT_CONNECTIONS_STATUS_##name: return #string;
		CLIENT_CONNECTIONS_STATUS_MAP(XX)
		#undef XX
	}

	return client_connections_status_to_string (CLIENT_CONNECTIONS_STATUS_NONE);

}

const char *client_connections_status_description (
	const ClientConnectionsStatus status
) {

	switch (status) {
		#define XX(num, name, string, description) case CLIENT_CONNECTIONS_STATUS_##name: return #description;
		CLIENT_CONNECTIONS_STATUS_MAP(XX)
		#undef XX
	}

	return client_connections_status_description (CLIENT_CONNECTIONS_STATUS_NONE);

}

#pragma region recycle

static FreeList client_recycled = FREELIST_INITIALIZER (
	Client, recycle_next, CLIENT_RECYCLE_LIMIT
);

// a new client initializes its synchronization values once,
// a recycled one keeps them, and also its connections list, that is empty
static Client *client_allocate (void) {

	Client *client = (Client *) freelist_pop (&client_recycled);
	if (!client) {
		client = (Client *) malloc (sizeof (Client));
		if (client) {
			client->connections = NULL;

			(void) pthread_mutex_init (&client->session_lock, NULL);
			(void) pthread_mutex_init (&client->lock_storage, NULL);
			(void) pthread_cond_init (&client->updates_cond, NULL);

			thread_group_init (&client->event_threads);
		}
	}

	return client;

}

static void client_destroy (void *client_ptr) {

	Client *client = (Client *) client_ptr;

	dlist_delete (client->connections);

	(void) pthread_mutex_destroy (&client->session_lock);
	(void) pthread_mutex_destroy (&client->lock_storage);
	(void) pthread_cond_destroy (&client->updates_cond);

	thread_group_end (&client->event_threads);

	free (client);

}

// keeps the client to be reused, or releases it if there are enough,
// its connections are deleted and the list is kept
static void client_recycle (Client *client) {

	dlist_reset (client->connections);

	if (freelist_push (&client_recycled, client)) {
		client_destroy (client);
	}

}

// the recycled clients are released when the library is unloaded
__attribute__ ((destructor)) static void client_recycled_drain (void) {

	freelist_drain (&client_recycled, client_destroy);

}

#pragma endregion

Client *client_new (void) {

	Client *client = client_allocate ();
	if (client) {
		client->id = 0;
		client->session_id = NULL;

		(void) memset (client->name, 0, CLIENT_NAME_SIZE);

		client->drop_client = false;

		client->data = NULL;
		client->delete_data = NULL;

		client->running = false;
		client->time_started = 0;
		client->uptime = 0;

		client->last_activity = time (NULL);

		client->num_handlers_alive = 0;
		client->num_handlers_working = 0;
		client->handlers_lock = NULL;
		client->app_packet_handler = NULL;
		client->app_error_packet_handler = NULL;
		client->custom_packet_handler = NULL;

		client->max_received_packet_size = CLIENT_DEFAULT_MAX_RECEIVED_PACKET_SIZE;

		client->check_packets = false;
		client->max_bad_packets = CLIENT_DEFAULT_MAX_BAD_PACKETS;

		client->lock = NULL;

		client->n_update_threads = 0;

		client->n_async_threads = 0;

		client->teardown_requested = false;
		client->tearing_down = false;

		for (unsigned int i = 0; i < CLIENT_MAX_EVENTS; i++)
			client->events[i] = NULL;

		for (unsigned int i = 0; i < CLIENT_MAX_ERRORS; i++)
			client->errors[i] = NULL;

		client->n_paths = 0;
		for (unsigned int i = 0; i < CLIENT_FILES_MAX_PATHS; i++)
			client->paths[i] = NULL;

		client->uploads_path = NULL;

		client->file_upload_handler = client_file_receive;

		client->file_upload_cb = NULL;

		client->file_stats = NULL;

		client->stats = NULL;

		client->recycle_next = NULL;

		client->tls = NULL;

		client->receive_resync = CLIENT_DEFAULT_RECEIVE_RESYNC;

		client->ended = false;
		client->deleted = false;
		client->references = 1;
		client->handlers_deferred = false;
	}

	return client;

}

Client *client_reference (Client *client) {

	const unsigned int previous = __atomic_fetch_add (&client->references, 1, __ATOMIC_RELAXED);

	#ifdef CERVER_DEBUG
	assert (previous);
	#else
	(void) previous;
	#endif

	return client;

}

bool client_reference_take_last (Client *client) {

	return !__atomic_sub_fetch (&client->references, 1, __ATOMIC_ACQ_REL);

}

void client_release (Client *client) {

	// an update thread gives its reference back with the lock held: it has to leave it first
	if (client->lock) {
		(void) pthread_mutex_lock (client->lock);
		(void) pthread_mutex_unlock (client->lock);
	}

	str_delete (client->session_id);
	client->session_id = NULL;

	if (client->data) {
		if (client->delete_data) client->delete_data (client->data);
		else free (client->data);
	}

	if (client->handlers_lock) {
		pthread_mutex_destroy (client->handlers_lock);
		free (client->handlers_lock);
	}

	for (unsigned int i = 0; i < CLIENT_MAX_EVENTS; i++)
		if (client->events[i]) client_event_delete (client->events[i]);

	for (unsigned int i = 0; i < CLIENT_MAX_ERRORS; i++)
		if (client->errors[i]) client_error_delete (client->errors[i]);

	for (unsigned int i = 0; i < CLIENT_FILES_MAX_PATHS; i++)
		str_delete (client->paths[i]);

	str_delete (client->uploads_path);

	client_tls_delete (client->tls);
	client->tls = NULL;

	// the stats, the lock and the synchronization values live inside the client
	client_recycle (client);

}

void client_unreference (Client *client) {

	if (client_reference_take_last (client)) client_release (client);

}

bool client_take_end (Client *client) {

	const bool taken = !client->ended;

	client->drop_client = true;
	client->ended = true;

	return taken;

}

// a client that never had its list, or whose teardown already released it, has no connections
static void client_end_connections (Client *client) {

	if (client->connections) {
		(void) pthread_mutex_lock (client->connections->mutex);
		(void) client_take_end (client);
		(void) pthread_mutex_unlock (client->connections->mutex);

		Connection *connection = NULL;
		do {
			// a thread that ends a connection finds it in the list and takes its reference with the lock
			if (client->lock) (void) pthread_mutex_lock (client->lock);
			connection = (Connection *) dlist_remove_start (client->connections);
			if (client->lock) (void) pthread_mutex_unlock (client->lock);

			// without a mutex: a packet of its send queue can have the last reference of another client
			connection_delete (connection);
		} while (connection);
	}

}

void client_packet_handlers_delete (Client *client) {

	handler_delete (client->app_packet_handler);
	client->app_packet_handler = NULL;

	handler_delete (client->app_error_packet_handler);
	client->app_error_packet_handler = NULL;

	handler_delete (client->custom_packet_handler);
	client->custom_packet_handler = NULL;

}

// an update thread can be using them: the one of a connection that was taken out, or this one
static bool client_packet_handlers_defer (Client *client) {

	bool deferred = false;

	if (client->lock) {
		(void) pthread_mutex_lock (client->lock);

		deferred = client->n_update_threads;
		client->handlers_deferred = deferred;

		(void) pthread_mutex_unlock (client->lock);
	}

	return deferred;

}

// the client ends here with its connections, and the packets that wait for the thread of a handler
// can still have its memory
// the events of its connections can call it at the same time, each one with a reference of its thread
void client_delete (void *ptr) {

	Client *client = (Client *) ptr;

	if (client && !__atomic_exchange_n (&client->deleted, true, __ATOMIC_ACQ_REL)) {
		client_end_connections (client);

		// the packets in the queues of its own handlers have references to it
		if (!client_packet_handlers_defer (client)) client_packet_handlers_delete (client);

		client_unreference (client);
	}

}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

void client_delete_dummy (void *ptr) {}

#pragma GCC diagnostic pop

// creates a new client and inits its values
Client *client_create (void) {

	Client *client = client_new ();
	if (client) {
		// clients are created by the cerver threads and by the app at the same time
		client->id = __atomic_fetch_add (&next_client_id, 1, __ATOMIC_RELAXED);

		(void) c_string_copy_bounded (client->name, CLIENT_DEFAULT_NAME, CLIENT_NAME_SIZE);

		(void) time (&client->connected_timestamp);

		// a recycled client keeps its empty connections list
		if (!client->connections) {
			client->connections = dlist_init (
				connection_delete, connection_comparator
			);
		}

		client->lock = &client->lock_storage;

		client_file_stats_init (&client->file_stats_storage);
		client->file_stats = &client->file_stats_storage;

		client_stats_init (&client->stats_storage);
		client->stats = &client->stats_storage;

		// the connections of a client are used without a check
		if (!client->connections) {
			client_delete (client);
			client = NULL;
		}
	}

	return client;

}

// creates a new client and registers a new connection
Client *client_create_with_connection (
	Cerver *cerver,
	const i32 sock_fd, const struct sockaddr_storage *address
) {

	Client *client = client_create ();
	if (client) {
		Connection *connection = connection_create (sock_fd, address, cerver->protocol);
		if (connection) connection_register_to_client (client, connection);
		else {
			// failed to create a new connection
			client_delete (client);
			client = NULL;
		}
	}

	return client;

}

// sets the client's name, a NULL name keeps the current one
void client_set_name (Client *client, const char *name) {

	if (client && name) {
		(void) c_string_copy_bounded (client->name, name, CLIENT_NAME_SIZE);
	}

}

// sets the client's session id
// returns 0 on succes, 1 on error
u8 client_set_session_id (
	Client *client, const char *session_id
) {

	u8 retval = 1;

	if (client) {
		String *next = session_id ? str_new (session_id) : NULL;

		(void) pthread_mutex_lock (&client->session_lock);
		String *previous = client->session_id;
		client->session_id = next;
		(void) pthread_mutex_unlock (&client->session_lock);

		str_delete (previous);

		retval = 0;
	}

	return retval;

}

// copies the client's session id into session_id, cut to size - 1 bytes and NUL terminated,
// it can be called from any thread while the client exists
// returns the number of bytes copied, 0 if the client does not have a session id
size_t client_get_session_id (
	const Client *client, char *session_id, const size_t size
) {

	size_t copied = 0;

	if (client && session_id && size) {
		(void) pthread_mutex_lock ((pthread_mutex_t *) &client->session_lock);

		if (client->session_id) {
			copied = (client->session_id->len < (size - 1)) ? client->session_id->len : (size - 1);
			(void) memcpy (session_id, client->session_id->str, copied);
		}

		(void) pthread_mutex_unlock ((pthread_mutex_t *) &client->session_lock);

		session_id[copied] = '\0';
	}

	return copied;

}

// returns the client's app data
void *client_get_data (Client *client) {

	return (client ? client->data : NULL);

}

// sets client's data and a way to destroy it
// deletes the previous data of the client
void client_set_data (
	Client *client, void *data, Action delete_data
) {

	if (client) {
		if (client->data) {
			if (client->delete_data) client->delete_data (client->data);
			else free (client->data);
		}

		client->data = data;
		client->delete_data = delete_data;
	}

}

// the client owns its handlers: a different one deletes the one it replaces,
// the same one again is kept
static void client_handler_replace (
	Client *client, Handler **slot, Handler *handler
) {

	if (*slot && (*slot != handler)) handler_delete (*slot);

	*slot = handler;
	if (handler) {
		handler->type = HANDLER_TYPE_CLIENT;
		handler->client = client;
	}

}

// sets customs PACKET_TYPE_APP and PACKET_TYPE_APP_ERROR packet types handlers
void client_set_app_handlers (
	Client *client,
	Handler *app_handler, Handler *app_error_handler
) {

	if (client) {
		client_handler_replace (client, &client->app_packet_handler, app_handler);
		client_handler_replace (client, &client->app_error_packet_handler, app_error_handler);
	}

}

// sets a PACKET_TYPE_CUSTOM packet type handler
void client_set_custom_handler (
	Client *client, Handler *custom_handler
) {

	if (client) client_handler_replace (client, &client->custom_packet_handler, custom_handler);

}

// only handle packets with size <= max_received_packet_size
// if the packet is bigger it will be considered a bad packet 
void client_set_max_received_packet_size (
	Client *client, size_t max_received_packet_size
) {

	if (client) client->max_received_packet_size = max_received_packet_size;

}

// set whether to check or not incoming packets
// check packet's header protocol id & version compatibility
// if packets do not pass the checks, won't be handled and will be inmediately destroyed
// packets size must be cheked in individual methods (handlers)
// by default, this option is turned off
void client_set_check_packets (
	Client *client, bool check_packets
) {

	if (client) {
		client->check_packets = check_packets;
	}

}

void client_set_max_bad_packets (
	Client *client, u8 max_bad_packets
) {

	if (client) client->max_bad_packets = max_bad_packets;

}

// a corrupted stream continues at its next valid header, the default value is CLIENT_DEFAULT_RECEIVE_RESYNC
void client_set_receive_resync (
	Client *client, bool value
) {

	if (client) client->receive_resync = value;

}

// compare clients based on their client ids
int client_comparator_client_id (
	const void *a, const void *b
) {

	if (a && b) {
		Client *client_a = (Client *) a;
		Client *client_b = (Client *) b;

		if (client_a->id < client_b->id) return -1;
		else if (client_a->id == client_b->id) return 0;
		else return 1;
	}

	return 0;

}

bool client_session_id_is (Client *client, const char *session_id) {

	(void) pthread_mutex_lock (&client->session_lock);
	const bool same = client->session_id && !strcmp (client->session_id->str, session_id);
	(void) pthread_mutex_unlock (&client->session_lock);

	return same;

}

// compare clients based on their session ids
int client_comparator_session_id (
	const void *a, const void *b
) {

	int result = 0;
	if (a && b && (a != b)) {
		// always in the same order, so two threads that compare them do not wait for each other
		pthread_mutex_t *first = &((Client *) a)->session_lock;
		pthread_mutex_t *second = &((Client *) b)->session_lock;
		if ((uintptr_t) first > (uintptr_t) second) {
			first = &((Client *) b)->session_lock;
			second = &((Client *) a)->session_lock;
		}

		(void) pthread_mutex_lock (first);
		(void) pthread_mutex_lock (second);

		result = str_compare (((Client *) a)->session_id, ((Client *) b)->session_id);

		(void) pthread_mutex_unlock (second);
		(void) pthread_mutex_unlock (first);
	}

	else if (a && !b) result = -1;
	else if (!a && b) result = 1;

	return result;

}

// a connection with an update thread, or that a cerver receives from, is ended by its thread,
// so its socket is never closed while the thread uses it
// any other connection is closed now
static void client_connections_close (Client *client) {

	if (client->lock) (void) pthread_mutex_lock (client->lock);

	// the threads of a cerver change the list with its mutex
	(void) pthread_mutex_lock (client->connections->mutex);

	for (ListElement *le = dlist_start (client->connections); le; le = le->next) {
		Connection *connection = (Connection *) le->data;

		if (connection_is_received (connection)) (void) connection_drop_request (connection);
		else if (!client_connection_end_request (connection)) connection_close (connection);
	}

	if (client->lock) (void) pthread_mutex_unlock (client->lock);

	// from here the thread that receives from the last connection can delete the client
	(void) pthread_mutex_unlock (client->connections->mutex);

}

// closes all client connections
u8 client_disconnect (Client *client) {

	u8 retval = 1;

	if (client) {
		client_connections_close (client);

		retval = 0;
	}

	return retval;

}

// the client got disconnected from the cerver, so correctly clear our data
void client_got_disconnected (Client *client) {

	if (client) {
		// close any ongoing connection
		client_connections_close (client);

		// reset client
		__atomic_store_n (&client->running, false, __ATOMIC_SEQ_CST);
		client->time_started = 0;
	}

}

// called with the mutex of the connections
static bool client_is_received (Client *client) {

	bool received = false;

	for (ListElement *le = dlist_start (client->connections); le && !received; le = le->next) {
		received = connection_is_received ((Connection *) le->data);
	}

	return received;

}

// what a thread that drops a client has to do
typedef enum ClientDrop {

	CLIENT_DROP_NONE,			// another thread ends the client, or it already did
	CLIENT_DROP_REQUEST,		// the threads that receive from its connections end it
	CLIENT_DROP_END				// this thread ends it, and no other one can

} ClientDrop;

// a client that nobody receives from does not get another player nor more connections
static ClientDrop client_drop_take (Client *client) {

	ClientDrop drop = CLIENT_DROP_NONE;

	(void) pthread_mutex_lock (client->connections->mutex);

	if (!client->ended) {
		if (client_is_received (client) || client_is_starting (client)) drop = CLIENT_DROP_REQUEST;
		else if (client_take_end (client)) drop = CLIENT_DROP_END;
	}

	(void) pthread_mutex_unlock (client->connections->mutex);

	return drop;

}

// drops a client form the cerver
// unregisters the client from the cerver and the deletes him
void client_drop (Cerver *cerver, Client *client) {

	if (cerver && client) {
		// the receive loop removes its peers, and the last one deletes the client
		if (udp_client_drop (cerver, client)) return;

		switch (client_drop_take (client)) {
			// the threads that receive from its connections remove them, and the last one deletes the client
			case CLIENT_DROP_REQUEST:
				(void) client_disconnect_request (cerver, client, NULL);
				break;

			// nobody receives from it, so its player leaves its lobby here
			case CLIENT_DROP_END:
				game_client_end (cerver, client);

				client_unregister_from_cerver (cerver, client);
				client_delete (client);
				break;

			// a handler can have a packet of a client that ended
			default: break;
		}
	}

}

// the connect () of the connection asks its client for the TLS,
// it is set before the connection can be seen in the list
// returns 0 on success, 1 on error
static int client_connection_insert (Client *client, Connection *connection) {

	int retval = 1;

	Client *previous = connection->client;
	__atomic_store_n (&connection->client, client, __ATOMIC_RELEASE);

	// the threads of its connections go through the list with the lock
	if (client->lock) (void) pthread_mutex_lock (client->lock);

	if (client->connections) {
		(void) pthread_mutex_lock (client->connections->mutex);
		if (!client->ended) retval = dlist_insert_at_end (client->connections, connection);
		(void) pthread_mutex_unlock (client->connections->mutex);
	}

	if (client->lock) (void) pthread_mutex_unlock (client->lock);

	if (retval) __atomic_store_n (&connection->client, previous, __ATOMIC_RELEASE);

	return retval;

}

// a connection that is taken out of its client can outlive it
static void client_connection_forget (const Client *client, Connection *connection) {

	// the thread of the connection can be reading it, and another client can be taking the connection
	Client *expected = (Client *) client;
	(void) __atomic_compare_exchange_n (
		&connection->client, &expected, (Client *) NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
	);

}

// a connection without a mutex never connected, and nobody ends it
static bool client_connection_is_ending (Connection *connection) {

	if (!connection->mutex) return false;

	(void) pthread_mutex_lock (connection->mutex);
	const bool ending = connection->ending;
	(void) pthread_mutex_unlock (connection->mutex);

	return ending;

}

// takes a connection out of the list of its client; from then on it belongs to who took it out
// the thread that ends a connection deletes it, so one that is ending stays in the client
// returns 0 on success, 1 when the client does not have it or it is ending
static u8 client_connection_take_out (Client *client, Connection *connection, const bool owner) {

	u8 retval = 1;

	// the event of the connection runs: its owner can close the fd before the event returns
	i32 starting_fd = -1;

	// the threads that send to the lobby of the client take its connections with this lock
	Cerver *cerver = client_start_cerver (client);
	if (cerver) game_cerver_lock (cerver);

	if (client->lock) (void) pthread_mutex_lock (client->lock);

	// the thread that receives from it can not remove it meanwhile
	(void) pthread_mutex_lock (client->connections->mutex);

	// one that is not in the list can be a deleted one
	const bool found = client_connection_is_registered (client, connection) && !client_connection_is_ending (connection);

	// the thread of the cerver that receives from it uses its client until it ends
	if (
		found
		&& (owner || !connection_is_received (connection) || client_connection_is_starting (client, connection))
	) {
		(void) dlist_remove (client->connections, connection, client_connection_same);
		client_connection_forget (client, connection);

		if (connection->socket && client_connection_is_starting (client, connection)) {
			starting_fd = connection->socket->sock_fd;
		}

		connection_release (connection);

		retval = 0;
	}

	(void) pthread_mutex_unlock (client->connections->mutex);

	if (client->lock) (void) pthread_mutex_unlock (client->lock);

	if (cerver) game_cerver_unlock (cerver);

	// another connection can take the fd while the event runs
	if (cerver && (starting_fd > -1)) client_start_fd_release (cerver, client, starting_fd);

	return retval;

}

u8 client_connection_remove_owned (Client *client, Connection *connection) {

	return client_connection_take_out (client, connection, true);

}

// adds a new connection to the end of the client to the client's connection list
// without adding it to any other structure
// returns 0 on success, 1 on error
u8 client_connection_add (Client *client, Connection *connection) {

	u8 retval = 1;

	if (client && connection) {
		retval = (u8) client_connection_insert (client, connection);
	}

	return retval;

}

// removes the connection from the client
// returns 0 on success, 1 on error
u8 client_connection_remove (
	Client *client, Connection *connection
) {

	u8 retval = 1;

	if (client && connection) retval = client_connection_take_out (client, connection, false);

	return retval;

}

// closes the connection & then removes it from the client
// finally deletes the connection
// returns 0 on success, 1 on error
u8 client_connection_drop_received (
	Cerver *cerver, Client *client, Connection *connection
) {

	u8 retval = 1;

	if (dlist_remove (client->connections, connection, client_connection_same)) {
		connection_drop (cerver, connection);

		retval = 0;
	}

	return retval;

}

// returns true if a thread receives from the connection, that is asked to end
static bool client_connection_drop_request (Client *client, Connection *connection) {

	(void) pthread_mutex_lock (client->connections->mutex);

	const bool received = (
		client_connection_is_registered (client, connection) && connection_is_received (connection)
	);
	if (received) (void) connection_drop_request (connection);

	(void) pthread_mutex_unlock (client->connections->mutex);

	return received;

}

// returns 0 on success, 1 on error
u8 client_connection_drop (
	Cerver *cerver, Client *client, Connection *connection
) {

	u8 retval = 1;

	if (cerver && client && connection) {
		// the receive loop of an UDP cerver or the thread that receives from it removes it
		const bool requested = udp_connection_drop (cerver, client, connection)
			|| client_connection_drop_request (client, connection);

		retval = requested ? 0 : client_connection_drop_received (cerver, client, connection);
	}

	return retval;

}

void client_set_dropped (Client *client) {

	(void) pthread_mutex_lock (client->connections->mutex);
	client->drop_client = true;
	(void) pthread_mutex_unlock (client->connections->mutex);

}

// what a thread finds when it takes its connection out of the client
typedef struct ClientConnectionTaken {

	bool taken;					// the client had the connection
	bool last;					// the client has no more connections, and this thread ends it
	bool disconnected;			// the client asked to disconnect, its events are the ones of the request

} ClientConnectionTaken;

// takes the connection of a thread out of its client, in a single step that also tells who ends the client:
// a client that is ending, or without connections, does not get more of them, so only one thread is the last
// the threads of a game cerver go through the connections of its clients with its lock
static ClientConnectionTaken client_connection_take_from_cerver (
	Cerver *cerver, Client *client, Connection *connection
) {

	ClientConnectionTaken result = { false, false, false };

	game_cerver_lock (cerver);
	(void) pthread_mutex_lock (client->connections->mutex);

	result.taken = (dlist_remove (client->connections, connection, client_connection_same) != NULL);
	result.disconnected = client->drop_client;

	// a packet can have the connection for longer than the lobby
	if (result.taken) connection->lobby = NULL;

	// the application can take the connections out before their threads end,
	// and the thread that runs an event of the client ends it after the action
	result.last = dlist_is_empty (client->connections) && (result.taken || !client->drop_client)
		&& !client_is_starting (client) && client_take_end (client);

	(void) pthread_mutex_unlock (client->connections->mutex);
	game_cerver_unlock (cerver);

	return result;

}

// the connection can be compared even when it was deleted
bool client_connection_has (Client *client, const Connection *connection) {

	(void) pthread_mutex_lock (client->connections->mutex);
	const bool has = client_connection_is_registered (client, connection);
	(void) pthread_mutex_unlock (client->connections->mutex);

	return has;

}

// with a thread for each connection, a client that asked to disconnect already left the cerver
static void client_end_from_cerver (Cerver *cerver, Client *client, const bool disconnected) {

	if (!disconnected || (cerver->handler_type != CERVER_HANDLER_TYPE_THREADS)) {
		(void) client_remove_from_cerver (cerver, client);
	}

	client_delete (client);

}

// removes a connection from its client and from the structures of the cerver, closes it and deletes it
// the client without more connections is removed from the cerver and deleted
ClientConnectionsStatus client_remove_connection (
	Cerver *cerver, Client *client, Connection *connection
) {

	// out of the poll & the maps while its sock fd is still open, so no other connection has it
	if (client_connection_has (client, connection) && (connection->socket->sock_fd > -1)) {
		(void) connection_remove_from_cerver (cerver, connection);
	}

	const ClientConnectionTaken result = client_connection_take_from_cerver (cerver, client, connection);
	const bool events = result.taken && !result.disconnected;

	if (result.taken) connection_drop (cerver, connection);

	if (events) cerver_event_trigger (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, cerver, NULL, NULL);

	if (result.last) {
		client_end_from_cerver (cerver, client, result.disconnected);

		if (events) cerver_event_trigger (CERVER_EVENT_CLIENT_DROPPED, cerver, NULL, NULL);
	}

	return (result.taken || result.last) ? CLIENT_CONNECTIONS_STATUS_DROPPED : CLIENT_CONNECTIONS_STATUS_ERROR;

}

// takes a connection that is not in the poll nor in the maps out of its client, without closing it
void client_connection_give_back (
	Cerver *cerver, Client *client, Connection *connection
) {

	// the thread of a connection that is ending can have checked the player before it joined again
	game_connection_reject (cerver, client, connection);

	const ClientConnectionTaken result = client_connection_take_from_cerver (cerver, client, connection);
	if (result.taken) {
		game_cerver_lock (cerver);
		connection->client = NULL;
		connection->lobby = NULL;
		connection->leaving = false;
		game_cerver_unlock (cerver);
	}

	if (result.last) {
		// the action of an event could join its client to a lobby again
		game_client_end (cerver, client);

		client_end_from_cerver (cerver, client, result.disconnected);

		if (!result.disconnected) cerver_event_trigger (CERVER_EVENT_CLIENT_DROPPED, cerver, NULL, NULL);
	}

}

// each connection is removed by the thread that receives from it,
// so the other ones of the client are only asked to end
// returns true if the client was not disconnecting
bool client_disconnect_request (
	Cerver *cerver, Client *client, const Connection *connection
) {

	// its session id can be the one of a new client before the last thread ends,
	// a poll keeps it because the teardown of the cerver releases the clients that it has
	if (cerver->handler_type == CERVER_HANDLER_TYPE_THREADS) (void) client_remove_from_cerver (cerver, client);

	(void) pthread_mutex_lock (client->connections->mutex);

	// the application could have taken the connection out, then its thread ends the client without the mark
	const bool first = !client->drop_client;
	if (first && dlist_is_not_empty (client->connections)) client->drop_client = true;

	for (ListElement *le = dlist_start (client->connections); le; le = le->next) {
		if (le->data != connection) (void) connection_drop_request ((Connection *) le->data);
	}

	// from here the last of its threads can delete the client
	(void) pthread_mutex_unlock (client->connections->mutex);

	return first;

}

// a handler of the application can end the connection that is received, and it stays in the client
// the client is the one that the map has for the sock fd that the connection had,
// and the socket tells the connection from a new one with the same address
void client_remove_closed_connection (
	Cerver *cerver, Client *client, Connection *connection, const Socket *socket, const i32 sock_fd,
	const bool handled
) {

	bool closed = false;

	// the client that is not in the map was already deleted
	if (client && (client_get_with_sock_fd (cerver, sock_fd) == client)) {
		(void) pthread_mutex_lock (client->connections->mutex);
		closed = client_connection_is_registered (client, connection) && (connection->socket == socket);
		(void) pthread_mutex_unlock (client->connections->mutex);
	}

	if (closed) {
		(void) connection_remove_sock_fd_from_cerver (cerver, connection, sock_fd);

		// the player of the client leaves its lobby
		if (handled) game_connection_end (cerver, client, connection);
		else game_connection_reject (cerver, client, connection);

		(void) client_remove_connection (cerver, client, connection);
	}

}

void client_start_begin (
	ClientStart *start, Cerver *cerver, Client *client, const Connection *connection
) {

	start->cerver = cerver;
	start->client = client;
	start->connection = connection;

	(void) pthread_mutex_lock (&client_starts_mutex);
	start->next = client_starts;
	client_starts = start;
	(void) pthread_mutex_unlock (&client_starts_mutex);

}

// with the mutex of the connections when the client has more, so the thread that removes the last one sees it
// before or after
static void client_start_remove (const ClientStart *start) {

	(void) pthread_mutex_lock (&client_starts_mutex);

	ClientStart **link = &client_starts;
	while (*link != start) link = &(*link)->next;
	*link = start->next;

	(void) pthread_mutex_unlock (&client_starts_mutex);

}

// the threads of the connections that remain can have checked the player before it joined again
// the client is alive while it has the start
static void client_start_player_end (Cerver *cerver, const Client *client) {

	game_cerver_lock (cerver);
	const bool ending = player_client_is_ending (client);
	game_cerver_unlock (cerver);

	// only once: without connections its player could join again, until the client is marked as ending
	if (ending) (void) game_client_leave (cerver, client);

}

// the connection is of the application, that can have deleted it: only the sock fd that it had is used
static void client_start_release (const ClientStart *start, const i32 sock_fd) {

	Cerver *cerver = start->cerver;
	Client *client = start->client;

	client_start_fd_release (cerver, client, sock_fd);

	client_start_player_end (cerver, client);

	(void) pthread_mutex_lock (client->connections->mutex);

	const bool disconnected = client->drop_client;
	const bool last = dlist_is_empty (client->connections) && client_take_end (client);
	if (!last) client_start_remove (start);

	(void) pthread_mutex_unlock (client->connections->mutex);

	// the client of a player is alive until it left its lobby
	if (last) {
		game_client_end (cerver, client);
		client_start_remove (start);
		client_end_from_cerver (cerver, client, disconnected);
	}

}

bool client_start_end (const ClientStart *start, const Connection *connection, const i32 sock_fd) {

	Client *client = start->client;

	(void) pthread_mutex_lock (client->connections->mutex);

	const bool has = client_connection_is_registered (client, connection);
	if (has) client_start_remove (start);

	(void) pthread_mutex_unlock (client->connections->mutex);

	if (!has) client_start_release (start, sock_fd);

	return has;

}

// removes the connection from the client referred to by the sock fd
// and also remove the client & connection from the cerver's structures when needed
// also checks if there is another active connection in the client, if not it will be dropped
// returns the resulting status after the operation
ClientConnectionsStatus client_remove_connection_with_sock_fd (
	Cerver *cerver, Client *client, const i32 sock_fd
) {

	return (cerver && client) ?
		client_remove_connection (cerver, client, connection_get_with_sock_fd_from_client (client, sock_fd)) :
		CLIENT_CONNECTIONS_STATUS_ERROR;

}

// registers all the active connections from a client to the cerver's structures (like maps)
// returns 0 on success registering at least one, 1 if all connections failed
u8 client_register_connections_to_cerver (
	Cerver *cerver, Client *client
) {

	u8 retval = 1;

	if (cerver && client) {
		u8 n_failed = 0;          // n connections that failed to be registered

		Connection *connection = NULL;
		for (ListElement *le = dlist_start (client->connections); le; le = le->next) {
			connection = (Connection *) le->data;
			if (connection_register_to_cerver (cerver, client, connection))
				n_failed++;
		}

		 // check how many connections have failed
		if (n_failed == client->connections->size) {
			#ifdef CLIENT_DEBUG
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_CLIENT,
				"Failed to register all the connections for client %lu (id) to cerver %s",
				client->id, cerver->info->name
			);
			#endif
		}

		else retval = 0;        // at least one connection is active
	}

	return retval;

}

// unregiters all the active connections from a client from the cerver's structures (like maps)
// returns 0 on success unregistering at least 1 connection, 1 failed to unregister all
u8 client_unregister_connections_from_cerver (
	Cerver *cerver, Client *client
) {

	u8 retval = 1;

	if (cerver && client) {
		u8 n_failed = 0;        // n connections that failed to unregister

		Connection *connection = NULL;
		for (ListElement *le = dlist_start (client->connections); le; le = le->next) {
			connection = (Connection *) le->data;
			if (connection_unregister_from_cerver (cerver, connection))
				n_failed++;
		}

		// check how many connections have failed
		if ((n_failed > 0) && (n_failed == client->connections->size)) {
			#ifdef CLIENT_DEBUG
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_CLIENT,
				"Failed to unregister all the connections for client %lu (id) from cerver %s",
				client->id, cerver->info->name
			);
			#endif

			// client_drop (cerver, client);       // drop the client ---> no active connections
		}

		else retval = 0;        // at least one connection is active
	}

	return retval;

}

// registers all the active connections from a client to the cerver's poll
// returns 0 on success registering at least one, 1 if all connections failed
u8 client_register_connections_to_cerver_poll (
	Cerver *cerver, Client *client
) {

	u8 retval = 1;

	if (cerver && client) {
		u8 n_failed = 0;          // n connections that failed to be registered

		// register all the client connections to the cerver poll
		Connection *connection = NULL;
		for (ListElement *le = dlist_start (client->connections); le; le = le->next) {
			connection = (Connection *) le->data;
			if (connection_register_to_cerver_poll (cerver, connection))
				n_failed++;
		}

		// check how many connections have failed
		if (n_failed == client->connections->size) {
			#ifdef CLIENT_DEBUG
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_CLIENT,
				"Failed to register all the connections for client %lu (id) to cerver %s poll",
				client->id, cerver->info->name
			);
			#endif
		}

		else retval = 0;        // at least one connection is active
	}

	return retval;

}

// unregisters all the active connections from a client from the cerver's poll
// returns 0 on success unregistering at least 1 connection, 1 failed to unregister all
// the client is not dropped when every connection fails: its caller still uses it and decides
u8 client_unregister_connections_from_cerver_poll (
	Cerver *cerver, Client *client
) {

	u8 retval = 1;

	if (cerver && client) {
		u8 n_failed = 0;        // n connections that failed to unregister

		// unregister all the client connections from the cerver poll
		Connection *connection = NULL;
		for (ListElement *le = dlist_start (client->connections); le; le = le->next) {
			connection = (Connection *) le->data;
			if (connection_unregister_from_cerver_poll (cerver, connection))
				n_failed++;
		}

		// check how many connections have failed
		if (n_failed == client->connections->size) {
			#ifdef CLIENT_DEBUG
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_CLIENT,
				"Failed to unregister all the connections for client %lu (id) from cerver %s poll",
				client->id, cerver->info->name
			);
			#endif
		}

		else retval = 0;        // at least one connection is active
	}

	return retval;

}

// removes the client from cerver data structures, not taking into account its connections
Client *client_remove_from_cerver (
	Cerver *cerver, Client *client
) {

	Client *retval = NULL;

	if (cerver && client) {
		// the generator of the application can give the same session id to two clients
		if (avl_remove_data (cerver->clients, client)) {
			retval = client;

			#ifdef CLIENT_DEBUG
			cerver_log (
				LOG_TYPE_SUCCESS, LOG_TYPE_CLIENT,
				"Unregistered a client from cerver %s.", cerver->info->name
			);
			#endif

			CERVER_STATS_SUBTRACT (cerver->stats->current_n_connected_clients, 1);
			#ifdef CERVER_STATS
			cerver_log (
				LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
				"Connected clients to cerver %s: %lu.",
				cerver->info->name, cerver->stats->current_n_connected_clients
			);
			#endif
		}

		else {
			#ifdef CLIENT_DEBUG
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_CERVER,
				"Received NULL ptr when attempting to remove a client from cerver's %s client tree.",
				cerver->info->name
			);
			#endif
		}
	}

	return retval;

}

static void client_register_to_cerver_internal (
	Cerver *cerver, Client *client
) {

	(void) avl_insert_node (cerver->clients, client);

	#ifdef CLIENT_DEBUG
	cerver_log (
		LOG_TYPE_SUCCESS, LOG_TYPE_CLIENT,
		"Registered a new client to cerver %s.",
		cerver->info->name
	);
	#endif

	cerver_stats_count_client (cerver);

	#ifdef CERVER_STATS
	cerver_log (
		LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
		"Connected clients to cerver %s: %lu.",
		cerver->info->name,
		cerver->stats->current_n_connected_clients
	);
	#endif

}

static u8 client_register_to_cerver_poll (Cerver *cerver, Client *client, const bool reserved) {

	return reserved ?
		cerver_poll_reserve_connection (cerver, (Connection *) dlist_start (client->connections)->data) :
		client_register_connections_to_cerver_poll (cerver, client);

}

static u8 client_register_to_cerver_actual (
	Cerver *cerver, Client *client, const bool reserved
) {

	u8 retval = 1;

	if (cerver && client) {
		if (!client_register_connections_to_cerver (cerver, client)) {
			switch (cerver->handler_type) {
				case CERVER_HANDLER_TYPE_NONE: break;

				case CERVER_HANDLER_TYPE_POLL: {
					if (!client_register_to_cerver_poll (cerver, client, reserved)) {
						client_register_to_cerver_internal (cerver, client);

						retval = 0;
					}

					// the caller releases the client and its connections
					else {
						(void) client_unregister_connections_from_cerver (cerver, client);
					}
				} break;

				case CERVER_HANDLER_TYPE_THREADS: {
					client_register_to_cerver_internal (cerver, client);

					retval = 0;
				} break;

				default: break;
			}
		}
	}

	return retval;

}

// registers a client to the cerver --> add it to cerver's structures
// registers all of the current active client connections to the cerver poll
// returns 0 on success, 1 on error
u8 client_register_to_cerver (
	Cerver *cerver, Client *client
) {

	return client_register_to_cerver_actual (cerver, client, false);

}

u8 client_register_to_cerver_reserved (
	Cerver *cerver, Client *client
) {

	return client_register_to_cerver_actual (cerver, client, true);

}

static bool client_has_closed_connections (const Client *client) {

	bool closed = false;
	for (ListElement *le = dlist_start (client->connections); le && !closed; le = le->next) {
		closed = (((Connection *) le->data)->socket->sock_fd < 0);
	}

	return closed;

}

// a connection that the application closed does not have its sock fd anymore, but the map still does
static void client_unregister_closed_sock_fds (Cerver *cerver, const Client *client) {

	i32 sock_fd = -1;
	while (htab_get_key_with_value (cerver->client_sock_fd_map, client, &sock_fd, sizeof (i32))) {
		// the map goes last, it keeps a new connection with the same fd out of the cerver
		if (cerver->handler_type == CERVER_HANDLER_TYPE_POLL) {
			(void) cerver_poll_unregister_sock_fd (cerver, sock_fd);
		}

		(void) htab_remove (cerver->client_sock_fd_map, &sock_fd, sizeof (i32));
	}

}

// unregisters a client from a cerver -- removes it from cerver's structures
Client *client_unregister_from_cerver (
	Cerver *cerver, Client *client
) {

	Client *retval = NULL;

	if (cerver && client) {
		if (client->connections->size > 0) {
			// unregister the connections from the cerver
			client_unregister_connections_from_cerver (cerver, client);

			// unregister all the client connections from the cerver
			// client_unregister_connections_from_cerver (cerver, client);
			Connection *connection = NULL;
			for (ListElement *le = dlist_start (client->connections); le; le = le->next) {
				connection = (Connection *) le->data;
				connection_unregister_from_cerver_poll (cerver, connection);
			}

			if (client_has_closed_connections (client)) client_unregister_closed_sock_fds (cerver, client);
		}

		// remove the client from the cerver's clients
		retval = client_remove_from_cerver (cerver, client);
	}

	return retval;

}

// gets the client associated with a sock fd using the client-sock fd map
Client *client_get_with_sock_fd (Cerver *cerver, i32 sock_fd) {

	Client *client = NULL;

	if (cerver) {
		const i32 *key = &sock_fd;
		void *client_data = htab_get (
			cerver->client_sock_fd_map,
			key, sizeof (i32)
		);

		if (client_data) client = (Client *) client_data;
	}

	return client;

}

// searches the avl tree to get the client associated with the session id
// the cerver must support sessions
Client *client_get_with_session_id (
	Cerver *cerver, const char *session_id
) {

	Client *client = NULL;

	if (cerver && session_id) {
		// create our search query
		Client *client_query = client_new ();
		if (client_query) {
			client_set_session_id (client_query, session_id);

			void *data = avl_get_node_data_safe (cerver->clients, client_query, NULL);
			if (data) client = (Client *) data;     // found

			client_delete (client_query);
		}
	}

	return client;

}

typedef struct ClientConnectionAdd {

	Connection *connection;
	Client *client;				// the client that has the connection now

} ClientConnectionAdd;

// runs with the lock of the tree, so the client is not deleted
// one without connections is being ended by the thread of its last one
static void client_connection_add_found (void *client_ptr, void *add_ptr) {

	Client *client = (Client *) client_ptr;
	ClientConnectionAdd *add = (ClientConnectionAdd *) add_ptr;

	(void) pthread_mutex_lock (client->connections->mutex);

	if (!client->drop_client && dlist_is_not_empty (client->connections)) {
		if (!connection_register_to_client (client, add->connection)) add->client = client;
		else add->connection->client = NULL;
	}

	(void) pthread_mutex_unlock (client->connections->mutex);

}

// searches the client of the session id and adds the connection to it in a single step
// returns the client, NULL if there is none that can have the connection
Client *client_connection_add_with_session_id (
	Cerver *cerver, const char *session_id, Connection *connection
) {

	ClientConnectionAdd add = { connection, NULL };

	Client *client_query = client_new ();
	if (client_query) {
		(void) client_set_session_id (client_query, session_id);

		// the threads of a game cerver go through the connections of the client with its lock,
		// that is always taken before the one of the tree
		game_cerver_lock (cerver);
		(void) avl_get_node_data_apply (
			cerver->clients, client_query, NULL, client_connection_add_found, &add
		);
		game_cerver_unlock (cerver);

		client_delete (client_query);
	}

	return add.client;

}

// the connections that get a packet
typedef struct ClientBroadcast {

	Cerver *cerver;
	Packet *packet;

	PacketTarget *targets;
	size_t size;
	size_t count;

	// the first target that was not counted
	size_t next;

	// the UDP ones are sent in the walk
	size_t sent;

} ClientBroadcast;

typedef void (*ClientBroadcastAction) (ClientBroadcast *broadcast, Client *client, Connection *connection);

static void client_broadcast_size (ClientBroadcast *broadcast, Client *client, Connection *connection) {

	(void) client;

	if (connection->socket) broadcast->size += 1;

}

// the TCP ones can wait for a client that does not read, so they are sent without the locks
// one that arrives after the count is left out
static void client_broadcast_add (ClientBroadcast *broadcast, Client *client, Connection *connection) {

	if (!connection->socket) return;

	if (connection->protocol != PROTOCOL_TCP) {
		packet_set_network_values (broadcast->packet, broadcast->cerver, client, connection, NULL);
		if (!packet_send (broadcast->packet, 0, NULL, false)) broadcast->sent += 1;
	}

	else if (broadcast->count < broadcast->size) {
		PacketTarget *target = &broadcast->targets[broadcast->count];
		target->socket = socket_reference (connection->socket);
		target->send_timeout = (time_t) connection->send_timeout;
		broadcast->count += 1;
	}

}

#if defined (CLIENT_STATS) || defined (CONNECTION_STATS)

// the connections that are still in the cerver, they keep the order of the targets
static void client_broadcast_count (ClientBroadcast *broadcast, Client *client, Connection *connection) {

	size_t idx = broadcast->next;
	while ((idx < broadcast->count) && (broadcast->targets[idx].socket != connection->socket)) idx += 1;

	if (idx < broadcast->count) {
		packet_target_count (broadcast->packet, &broadcast->targets[idx], client, connection);
		broadcast->next = idx + 1;
	}

}

#endif

// with the mutex of the tree, that keeps its clients
static void client_broadcast_walk (
	const AVLNode *node, ClientBroadcast *broadcast, const ClientBroadcastAction action
) {

	if (node) {
		client_broadcast_walk (node->right, broadcast, action);

		Client *client = (Client *) node->id;
		if (client) {
			(void) pthread_mutex_lock (client->connections->mutex);

			for (ListElement *le = dlist_start (client->connections); le; le = le->next) {
				action (broadcast, client, (Connection *) le->data);
			}

			(void) pthread_mutex_unlock (client->connections->mutex);
		}

		client_broadcast_walk (node->left, broadcast, action);
	}

}

// the node can be one that was deleted, so it is only compared
static bool client_broadcast_has_node (const AVLNode *root, const AVLNode *node) {

	return root && (
		(root == node)
		|| client_broadcast_has_node (root->left, node)
		|| client_broadcast_has_node (root->right, node)
	);

}

static void client_broadcast_send (ClientBroadcast *broadcast) {

	for (size_t i = 0; i < broadcast->count; i++) {
		packet_target_send (broadcast->packet, &broadcast->targets[i], 0, broadcast->cerver, NULL);
		if (!broadcast->targets[i].failed) broadcast->sent += 1;
	}

	#if defined (CLIENT_STATS) || defined (CONNECTION_STATS)
	(void) pthread_mutex_lock (broadcast->cerver->clients->mutex);
	client_broadcast_walk (broadcast->cerver->clients->root, broadcast, client_broadcast_count);
	(void) pthread_mutex_unlock (broadcast->cerver->clients->mutex);
	#endif

	for (size_t i = 0; i < broadcast->count; i++) socket_delete (broadcast->targets[i].socket);

}

// sends the packet to the clients of the node, or to all of them without one
// returns 0 on success, 1 on error
static u8 client_broadcast (Cerver *cerver, Packet *packet, const AVLNode *node, size_t *sent) {

	ClientBroadcast broadcast;
	(void) memset (&broadcast, 0, sizeof (ClientBroadcast));
	broadcast.cerver = cerver;
	broadcast.packet = packet;

	(void) pthread_mutex_lock (cerver->clients->mutex);

	const bool found = !node || client_broadcast_has_node (cerver->clients->root, node);
	if (found) {
		const AVLNode *start = node ? node : cerver->clients->root;

		client_broadcast_walk (start, &broadcast, client_broadcast_size);
		if (broadcast.size) {
			broadcast.targets = (PacketTarget *) calloc (broadcast.size, sizeof (PacketTarget));
			if (broadcast.targets) client_broadcast_walk (start, &broadcast, client_broadcast_add);
		}
	}

	(void) pthread_mutex_unlock (cerver->clients->mutex);

	const bool no_memory = broadcast.size && !broadcast.targets;
	if (!found) {
		cerver_log_error (
			"client_broadcast_to_all_avl () - the node is not of cerver %s, use cerver_broadcast_to_all_clients ()",
			cerver->info->name
		);
	}

	else if (no_memory) {
		cerver_log_error ("No memory to send a packet to the clients of cerver %s", cerver->info->name);
	}

	packet_set_network_values (packet, cerver, NULL, NULL, NULL);
	if (broadcast.targets) client_broadcast_send (&broadcast);
	free (broadcast.targets);

	if (sent) *sent = broadcast.sent;

	return (found && !no_memory) ? 0 : 1;

}

// broadcast a packet to the clients of a node of the cerver's clients
void client_broadcast_to_all_avl (
	AVLNode *node,
	Cerver *cerver,
	Packet *packet
) {

	if (node && cerver && cerver->clients && packet) (void) client_broadcast (cerver, packet, node, NULL);

}

// sends a packet to every connection of every client of the cerver
// returns 0 on success, 1 on error
u8 cerver_broadcast_to_all_clients (Cerver *cerver, Packet *packet, size_t *sent) {

	u8 retval = 1;

	if (sent) *sent = 0;

	if (cerver && packet) {
		// the clients of an UDP cerver are not in the tree
		if (cerver->clients && (cerver->protocol == PROTOCOL_TCP)) {
			retval = client_broadcast (cerver, packet, NULL, sent);
		}

		else {
			cerver_log_error (
				"cerver_broadcast_to_all_clients () - cerver %s is an UDP one or it has not started", cerver->info->name
			);
		}
	}

	return retval;

}

#pragma endregion


#pragma region client

static u8 client_app_handler_start (Client *client) {

	u8 retval = 0;

	if (client) {
		if (client->app_packet_handler) {
			if (!client->app_packet_handler->direct_handle) {
				if (!handler_start (client->app_packet_handler)) {
					#ifdef CLIENT_DEBUG
					cerver_log_success (
						"Client %s app_packet_handler has started!",
						client->name
					);
					#endif
				}

				else {
					cerver_log_error (
						"Failed to start client %s app_packet_handler!",
						client->name
					);

					retval = 1;
				}
			}
		}

		else {
			cerver_log_warning (
				"Client %s does not have an app_packet_handler",
				client->name
			);
		}
	}

	return retval;

}

static u8 client_app_error_handler_start (Client *client) {

	u8 retval = 0;

	if (client) {
		if (client->app_error_packet_handler) {
			if (!client->app_error_packet_handler->direct_handle) {
				if (!handler_start (client->app_error_packet_handler)) {
					#ifdef CLIENT_DEBUG
					cerver_log_success (
						"Client %s app_error_packet_handler has started!",
						client->name
					);
					#endif
				}

				else {
					cerver_log_error (
						"Failed to start client %s app_error_packet_handler!",
						client->name
					);

					retval = 1;
				}
			}
		}

		else {
			cerver_log_warning (
				"Client %s does not have an app_error_packet_handler",
				client->name
			);
		}
	}

	return retval;

}

static u8 client_custom_handler_start (Client *client) {

	u8 retval = 0;

	if (client) {
		if (client->custom_packet_handler) {
			if (!client->custom_packet_handler->direct_handle) {
				if (!handler_start (client->custom_packet_handler)) {
					#ifdef CLIENT_DEBUG
					cerver_log_success (
						"Client %s custom_packet_handler has started!",
						client->name
					);
					#endif
				}

				else {
					cerver_log_error (
						"Failed to start client %s custom_packet_handler!",
						client->name
					);

					retval = 1;
				}
			}
		}

		else {
			cerver_log_warning (
				"Client %s does not have a custom_packet_handler",
				client->name
			);
		}
	}

	return retval;

}

static u8 client_handlers_start_each (Client *client) {

	u8 errors = 0;

	errors |= client_app_handler_start (client);

	errors |= client_app_error_handler_start (client);

	errors |= client_custom_handler_start (client);

	return errors;

}

// starts all client's handlers
static u8 client_handlers_start (Client *client) {

	u8 errors = 0;

	if (client) {
		#ifdef CLIENT_DEBUG
		cerver_log_debug (
			"Initializing %s handlers...", client->name
		);
		#endif

		// a client that starts again (after its connections ended) keeps its lock
		if (!client->handlers_lock) {
			client->handlers_lock = thread_mutex_new ();
		}

		// the handlers mark themselves alive with the lock
		errors |= client->handlers_lock ? client_handlers_start_each (client) : 1;

		if (!errors) {
			#ifdef CLIENT_DEBUG
			cerver_log_success (
				"Done initializing client %s handlers!", client->name
			);
			#endif
		}
	}

	return errors;

}

u8 client_start (Client *client) {

	u8 retval = 1;

	if (client) {
		// threads that start its connections at once start its handlers only one time
		if (client->lock) (void) pthread_mutex_lock (client->lock);

		// check if we already have the client poll running
		// the update threads stop the client when the cerver closes its last connection
		if (!client_is_running (client)) {
			time (&client->time_started);
			__atomic_store_n (&client->running, true, __ATOMIC_SEQ_CST);

			if (!client_handlers_start (client)) {
				retval = 0;
			}

			else {
				__atomic_store_n (&client->running, false, __ATOMIC_SEQ_CST);
			}
		}

		else {
			// client is already running because of an active connection
			retval = 0;
		}

		if (client->lock) (void) pthread_mutex_unlock (client->lock);
	}

	return retval;

}

// a connection that could not be registered is not released by the teardown of its client:
// its socket from connection_init () is closed here, connection_delete () only closes an active one
static Connection *client_connection_create_unregistered (Connection *connection) {

	cerver_log_error ("Failed to register a new connection to its client!");

	(void) socket_close (connection->socket);
	connection_delete (connection);

	return NULL;

}

// creates a new connection that is ready to connect and registers it to the client
Connection *client_connection_create (
	Client *client,
	const char *ip_address, u16 port,
	Protocol protocol, bool use_ipv6
) {

	Connection *connection = NULL;

	if (client) {
		connection = connection_create_empty ();
		if (connection) {
			connection_set_values (connection, ip_address, port, protocol, use_ipv6);
			connection_init (connection);

			if (connection_register_to_client (client, connection)) {
				connection = client_connection_create_unregistered (connection);
			}

			else connection_set_synchronization (connection);
		}
	}

	return connection;

}

// registers an existing connection to a client
// retuns 0 on success, 1 on error
int client_connection_register (
	Client *client, Connection *connection
) {

	int retval = 1;

	if (client && connection) {
		retval = client_connection_insert (client, connection);
	}

	return retval;

}

// unregister an exitsing connection from the client
// returns 0 on success, 1 on error or if the connection does not belong to the client
int client_connection_unregister (
	Client *client, Connection *connection
) {

	int retval = 1;

	if (client && connection) {
		retval = client_connection_take_out (client, connection, false);
	}

	return retval;

}

// passes the received bytes of the next packet to the shared receive,
// that assembles the packet and dispatches it when it is complete
static void client_connection_get_next_packet_feed (
	Client *client, Connection *connection,
	char *buffer, const size_t size
) {

	CERVER_STATS_ADD (client->stats->n_receives_done, 1);
	CERVER_STATS_ADD (client->stats->total_bytes_received, size);

	#ifdef CONNECTION_STATS
	CERVER_STATS_ADD (connection->stats->n_receives_done, 1);
	CERVER_STATS_ADD (connection->stats->total_bytes_received, size);
	#endif

	connection->receive_handle.buffer = buffer;
	connection->receive_handle.buffer_size = size;
	connection->receive_handle.received_size = size;

	client_receive_handle_buffer (&connection->receive_handle);

}

// receives exactly size bytes of the next packet and feeds them
static ReceiveError client_connection_get_next_packet_piece (
	Client *client, Connection *connection,
	char *buffer, const size_t size
) {

	const ReceiveError error = client_receive_data (
		client, connection, buffer, size, size
	);

	if (error == RECEIVE_ERROR_NONE) {
		client_connection_get_next_packet_feed (client, connection, buffer, size);
	}

	return error;

}

// reads the header and then the body of the next packet in pieces of a fixed buffer,
// so the bytes after it stay in the socket, and the packet is assembled, checked against
// the max packet size of the client and dispatched by the same receive that the update thread uses
static unsigned int client_connection_get_next_packet_actual (
	Client *client, Connection *connection
) {

	char buffer[CLIENT_NEXT_PACKET_BUFFER_SIZE];

	connection->receive_handle.client = client;
	connection->receive_handle.connection = connection;

	const ReceiveError error = client_receive_data (
		client, connection, buffer, PACKET_HEADER_SIZE, PACKET_HEADER_SIZE
	);

	if (error != RECEIVE_ERROR_NONE) return 1;

	PacketHeader header;
	const bool valid_header = (
		packet_header_decode ((const u8 *) buffer, &header) == PACKET_HEADER_RESULT_NONE
	);

	#ifdef CLIENT_RECEIVE_DEBUG
	if (valid_header) packet_header_log (&header);
	#endif

	const bool valid_size = valid_header
		&& (header.packet_size >= PACKET_HEADER_SIZE)
		&& (header.packet_size <= (u64) client->max_received_packet_size);

	// an invalid header or size closes the connection, a packet with only its header is dispatched,
	// in both cases the connection must not be used after it
	client_connection_get_next_packet_feed (client, connection, buffer, PACKET_HEADER_SIZE);

	if (!valid_size) return 1;

	size_t remaining = (size_t) header.packet_size - PACKET_HEADER_SIZE;
	while (remaining > 0) {
		const size_t piece = (remaining < CLIENT_NEXT_PACKET_BUFFER_SIZE)
			? remaining : CLIENT_NEXT_PACKET_BUFFER_SIZE;

		if (client_connection_get_next_packet_piece (client, connection, buffer, piece) != RECEIVE_ERROR_NONE) {
			return 1;
		}

		remaining -= piece;
	}

	return 0;

}

// a datagram is received whole and its packet is handled like in the update thread
static unsigned int client_connection_get_next_datagram (
	Client *client, Connection *connection
) {

	unsigned int retval = 1;

	char *buffer = (char *) malloc (MAX_UDP_PACKET_SIZE);
	if (buffer) {
		size_t received = 0;

		ReceiveError error = RECEIVE_ERROR_TIMEOUT;
		while (error == RECEIVE_ERROR_TIMEOUT) {
			error = client_receive_actual (
				client, connection, buffer, MAX_UDP_PACKET_SIZE, &received
			);
		}

		if (error == RECEIVE_ERROR_NONE) {
			CERVER_STATS_ADD (client->stats->n_receives_done, 1);
			CERVER_STATS_ADD (client->stats->total_bytes_received, received);

			retval = client_receive_datagram (client, connection, buffer, received);
		}

		free (buffer);
	}

	return retval;

}

// performs a receive in the connection's socket
// to get a complete packet & handle it
// returns 0 on success, 1 on error
unsigned int client_connection_get_next_packet (
	Client *client, Connection *connection
) {

	unsigned int retval = 1;

	if (client && connection) {
		// a handler of the packet can not tear the client down: this thread still uses it
		ClientThreadWork work;
		client_thread_work_start (&work, client);

		retval = (connection->protocol == PROTOCOL_UDP)
			? client_connection_get_next_datagram (client, connection)
			: client_connection_get_next_packet_actual (client, connection);

		client_thread_work_end (&work);
	}

	return retval;

}

#pragma endregion
