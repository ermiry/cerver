#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <sys/poll.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/config.h"

#include "cerver/admin/admin.h"
#include "cerver/admin/cerver.h"
#include "cerver/admin/internal.h"
#include "cerver/admin/poll.h"
#include "cerver/client/client.h"
#include "cerver/client/internal.h"
#include "cerver/connection/connection.h"
#include "cerver/connection/internal.h"
#include "cerver/core/cerver.h"
#include "cerver/core/data.h"
#include "cerver/core/update.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/events.h"
#include "cerver/handler/handler.h"
#include "cerver/packets/packets.h"

#include "cerver/threads/bsem.h"
#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region main

AdminCerver *admin_cerver_new (void) {

	AdminCerver *admin_cerver = (AdminCerver *) malloc (sizeof (AdminCerver));
	if (admin_cerver) {
		admin_cerver->cerver = NULL;

		admin_cerver->admins = NULL;

		admin_cerver->authenticate = NULL;

		admin_cerver->max_admins = ADMIN_CERVER_DEFAULT_MAX_ADMINS;
		admin_cerver->max_admin_connections = ADMIN_CERVER_DEFAULT_MAX_ADMIN_CONNECTIONS;

		admin_cerver->n_bad_packets_limit = ADMIN_CERVER_DEFAULT_MAX_BAD_PACKETS;

		admin_cerver->receive_buffer_size = ADMIN_CERVER_DEFAULT_RECEIVE_BUFFER_SIZE;

		admin_cerver->fds = NULL;
		admin_cerver->max_n_fds = ADMIN_CERVER_DEFAULT_POLL_FDS;
		admin_cerver->current_n_fds = 0;
		admin_cerver->poll_timeout = ADMIN_CERVER_DEFAULT_POLL_TIMEOUT;
		admin_cerver->poll_lock = NULL;

		admin_cerver->app_packet_handler = NULL;
		admin_cerver->app_error_packet_handler = NULL;
		admin_cerver->custom_packet_handler = NULL;

		admin_cerver->num_handlers_alive = 0;
		admin_cerver->num_handlers_working = 0;
		admin_cerver->handlers_lock = NULL;

		admin_cerver->app_packet_handler_delete_packet = true;
		admin_cerver->app_error_packet_handler_delete_packet = true;
		admin_cerver->custom_packet_handler_delete_packet = true;

		admin_cerver->check_packets = ADMIN_CERVER_DEFAULT_CHECK_PACKETS;

		admin_cerver->update_thread_id = 0;
		admin_cerver->update = NULL;
		admin_cerver->update_args = NULL;
		admin_cerver->delete_update_args = NULL;
		admin_cerver->update_ticks = ADMIN_CERVER_DEFAULT_UPDATE_TICKS;

		admin_cerver->update_interval_thread_id = 0;
		admin_cerver->update_interval = NULL;
		admin_cerver->update_interval_args = NULL;
		admin_cerver->delete_update_interval_args = NULL;
		admin_cerver->update_interval_secs = ADMIN_CERVER_DEFAULT_UPDATE_INTERVAL_SECONDS;

		admin_cerver->stats = NULL;
	}

	return admin_cerver;

}

void admin_cerver_delete (AdminCerver *admin_cerver) {

	if (admin_cerver) {
		dlist_delete (admin_cerver->admins);

		if (admin_cerver->fds) free (admin_cerver->fds);

		if (admin_cerver->poll_lock) {
			pthread_mutex_destroy (admin_cerver->poll_lock);
			free (admin_cerver->poll_lock);
		}

		handler_delete (admin_cerver->app_packet_handler);
		handler_delete (admin_cerver->app_error_packet_handler);
		handler_delete (admin_cerver->custom_packet_handler);

		if (admin_cerver->handlers_lock) {
			pthread_mutex_destroy (admin_cerver->handlers_lock);
			free (admin_cerver->handlers_lock);
		}

		admin_cerver_stats_delete (admin_cerver->stats);

		free (admin_cerver);
	}

}

AdminCerver *admin_cerver_create (void) {

	AdminCerver *admin_cerver = admin_cerver_new ();
	if (admin_cerver) {
		admin_cerver->admins = dlist_init (admin_delete, admin_comparator_with_id);

		admin_cerver->stats = admin_cerver_stats_new ();
	}

	return admin_cerver;

}

// sets the authentication methods to be used to successfully authenticate admin credentials
// must return 0 on success, 1 on error
void admin_cerver_set_authenticate (
	AdminCerver *admin_cerver, delegate authenticate
) {

	if (admin_cerver) admin_cerver->authenticate = authenticate;

}

// sets the max numbers of admins allowed at any given time
void admin_cerver_set_max_admins (
	AdminCerver *admin_cerver, u8 max_admins
) {

	if (admin_cerver) admin_cerver->max_admins = max_admins;

}

// sets the max number of connections allowed per admin
void admin_cerver_set_max_admin_connections (
	AdminCerver *admin_cerver, u8 max_admin_connections
) {

	if (admin_cerver) admin_cerver->max_admin_connections = max_admin_connections;

}

// sets the mac number of packets to tolerate before dropping an admin connection
// n_bad_packets_limit for NON auth admins
// n_bad_packets_limit_auth for authenticated clients
// -1 to use defaults (5 and 20)
void admin_cerver_set_bad_packets_limit (
	AdminCerver *admin_cerver, i32 n_bad_packets_limit
) {

	if (admin_cerver) {
		admin_cerver->n_bad_packets_limit = n_bad_packets_limit > 0 ?
			n_bad_packets_limit : ADMIN_CERVER_DEFAULT_MAX_BAD_PACKETS;
	}

}

// sets the admin cerver's receive buffer size used for recv ()
void admin_cerver_set_receive_buffer_size (
	AdminCerver *admin_cerver, const size_t buffer_size
) {

	if (admin_cerver) {
		admin_cerver->receive_buffer_size = buffer_size;
	}

}

// sets the max number of poll fds for the admin cerver
void admin_cerver_set_max_fds (
	AdminCerver *admin_cerver, u32 max_n_fds
) {

	// the poll array is created with the cerver, after it the size can not change
	if (admin_cerver && max_n_fds && !admin_cerver->fds) admin_cerver->max_n_fds = max_n_fds;

}

// sets a custom poll time out to use for admins
void admin_cerver_set_poll_timeout (
	AdminCerver *admin_cerver, u32 poll_timeout
) {

	if (admin_cerver) admin_cerver->poll_timeout = poll_timeout;

}

// the admin cerver owns its handlers: a different one deletes the one it replaces,
// the same one again is kept
static void admin_cerver_handler_replace (
	AdminCerver *admin_cerver, Handler **slot, Handler *handler
) {

	if (*slot && (*slot != handler)) handler_delete (*slot);

	*slot = handler;
	if (handler) {
		handler->type = HANDLER_TYPE_ADMIN;
		handler->cerver = admin_cerver->cerver;
	}

}

// sets customs PACKET_TYPE_APP and PACKET_TYPE_APP_ERROR packet types handlers
void admin_cerver_set_app_handlers (
	AdminCerver *admin_cerver, Handler *app_handler, Handler *app_error_handler
) {

	if (admin_cerver) {
		admin_cerver_handler_replace (admin_cerver, &admin_cerver->app_packet_handler, app_handler);
		admin_cerver_handler_replace (admin_cerver, &admin_cerver->app_error_packet_handler, app_error_handler);
	}

}

// sets option to automatically delete PACKET_TYPE_APP packets after use
// if set to false, user must delete the packets manualy
// by the default, packets are deleted by cerver
void admin_cerver_set_app_handler_delete (
	AdminCerver *admin_cerver, bool delete_packet
) {

	if (admin_cerver) admin_cerver->app_packet_handler_delete_packet = delete_packet;

}

// sets option to automatically delete PACKET_TYPE_APP_ERROR packets after use
// if set to false, user must delete the packets manualy
// by the default, packets are deleted by cerver
void admin_cerver_set_app_error_handler_delete (
	AdminCerver *admin_cerver, bool delete_packet
) {

	if (admin_cerver) admin_cerver->app_error_packet_handler_delete_packet = delete_packet;

}

// sets a PACKET_TYPE_CUSTOM packet type handler
void admin_cerver_set_custom_handler (
	AdminCerver *admin_cerver, Handler *custom_handler
) {

	if (admin_cerver) {
		admin_cerver_handler_replace (admin_cerver, &admin_cerver->custom_packet_handler, custom_handler);
	}

}

// sets option to automatically delete PACKET_TYPE_CUSTOM packets after use
// if set to false, user must delete the packets manualy
// by the default, packets are deleted by cerver
void admin_cerver_set_custom_handler_delete (
	AdminCerver *admin_cerver, bool delete_packet
) {

	if (admin_cerver) admin_cerver->custom_packet_handler_delete_packet = delete_packet;

}

// returns the total number of handlers currently alive (ready to handle packets)
unsigned int admin_cerver_get_n_handlers_alive (
	AdminCerver *admin_cerver
) {

	unsigned int retval = 0;

	// an admin cerver that has not started does not have the lock
	if (admin_cerver && admin_cerver->handlers_lock) {
		(void) pthread_mutex_lock (admin_cerver->handlers_lock);
		retval = admin_cerver->num_handlers_alive;
		(void) pthread_mutex_unlock (admin_cerver->handlers_lock);
	}

	return retval;

}

// returns the total number of handlers currently working (handling a packet)
unsigned int admin_cerver_get_n_handlers_working (
	AdminCerver *admin_cerver
) {

	unsigned int retval = 0;

	// the handlers count themselves with __atomic while they handle a packet
	if (admin_cerver) {
		retval = __atomic_load_n (&admin_cerver->num_handlers_working, __ATOMIC_SEQ_CST);
	}

	return retval;

}

// set whether to check or not incoming packets
// check packet's header protocol id & version compatibility
// if packets do not pass the checks, won't be handled and will be inmediately destroyed
// packets size must be cheked in individual methods (handlers)
// by default, this option is turned off
void admin_cerver_set_check_packets (
	AdminCerver *admin_cerver, bool check_packets
) {

	if (admin_cerver) {
		admin_cerver->check_packets = check_packets;
	}

}

// sets a custom update function to be executed every n ticks
// a new thread will be created that will call your method each tick
// the update args will be passed to your method as a CerverUpdate &
// will only be deleted at cerver teardown if you set the delete_update_args ()
void admin_cerver_set_update (
	AdminCerver *admin_cerver,
	Action update, void *update_args, void (*delete_update_args)(void *),
	const u8 fps
) {

	if (admin_cerver) {
		admin_cerver->update = update;
		admin_cerver->update_args = update_args;
		admin_cerver->delete_update_args = delete_update_args;
		admin_cerver->update_ticks = fps;
	}

}

// sets a custom update method to be executed every x seconds (in intervals)
// a new thread will be created that will call your method every x seconds
// the update args will be passed to your method as a CerverUpdate &
// will only be deleted at cerver teardown if you set the delete_update_args ()
void admin_cerver_set_update_interval (
	AdminCerver *admin_cerver,
	Action update, void *update_args, void (*delete_update_args)(void *),
	const u32 interval
) {

	if (admin_cerver) {
		admin_cerver->update_interval = update;
		admin_cerver->update_interval_args = update_args;
		admin_cerver->delete_update_interval_args = delete_update_args;
		admin_cerver->update_interval_secs = interval;
	}

}

// returns the current number of connected admins
u8 admin_cerver_get_current_admins (AdminCerver *admin_cerver) {

	return admin_cerver ? (u8) dlist_size (admin_cerver->admins) : 0;

}

typedef struct AdminBroadcast {

	Packet *packet;
	bool split;

	// NULL sends the packet
	void **pieces;
	size_t *sizes;
	u32 n_pieces;

} AdminBroadcast;

// the broadcasts that did not return, each one in the stack of its thread, also the ones that wait for their turn:
// they are not in the admin cerver, because an application can have it by value
typedef struct AdminBroadcasting {

	const AdminCerver *admin_cerver;
	pthread_t thread;
	bool sending;

	struct AdminBroadcasting *next;

} AdminBroadcasting;

static AdminBroadcasting *admin_broadcasts = NULL;
static pthread_mutex_t admin_broadcasts_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t admin_broadcasts_cond = PTHREAD_COND_INITIALIZER;

// with the mutex: another thread sends to the admins of this admin cerver, or waits for its turn when sending is false
static bool admin_cerver_is_broadcasting (const AdminCerver *admin_cerver, const bool sending) {

	bool broadcasting = false;
	for (const AdminBroadcasting *other = admin_broadcasts; other && !broadcasting; other = other->next) {
		broadcasting = (other->admin_cerver == admin_cerver) && (other->sending || !sending)
			&& !pthread_equal (other->thread, pthread_self ());
	}

	return broadcasting;

}

// one broadcast of each admin cerver at a time, so all the admins get them in the same order
static void admin_cerver_broadcast_enter (AdminBroadcasting *broadcasting) {

	(void) pthread_mutex_lock (&admin_broadcasts_mutex);

	// before it waits, so the teardown also waits for it
	broadcasting->next = admin_broadcasts;
	admin_broadcasts = broadcasting;

	while (admin_cerver_is_broadcasting (broadcasting->admin_cerver, true)) {
		(void) pthread_cond_wait (&admin_broadcasts_cond, &admin_broadcasts_mutex);
	}

	broadcasting->sending = true;

	(void) pthread_mutex_unlock (&admin_broadcasts_mutex);

}

static void admin_cerver_broadcast_leave (const AdminBroadcasting *broadcasting) {

	(void) pthread_mutex_lock (&admin_broadcasts_mutex);

	AdminBroadcasting **place = &admin_broadcasts;
	while (*place != broadcasting) place = &(*place)->next;
	*place = broadcasting->next;

	(void) pthread_cond_broadcast (&admin_broadcasts_cond);

	(void) pthread_mutex_unlock (&admin_broadcasts_mutex);

}

void admin_cerver_broadcasts_wait (const AdminCerver *admin_cerver) {

	(void) pthread_mutex_lock (&admin_broadcasts_mutex);

	while (admin_cerver_is_broadcasting (admin_cerver, false)) {
		(void) pthread_cond_wait (&admin_broadcasts_cond, &admin_broadcasts_mutex);
	}

	(void) pthread_mutex_unlock (&admin_broadcasts_mutex);

}

// the admins of a broadcast, each one with a reference: they can end while it sends,
// and with CLIENT_STATS the stats of the client are written after the send
// returns NULL without admins, or when there is no memory for them
static AdminTarget *admin_cerver_targets (AdminCerver *admin_cerver, size_t *n_targets, u8 *errors) {

	AdminTarget *targets = NULL;

	// the admins are registered and removed by other threads
	(void) pthread_mutex_lock (admin_cerver->admins->mutex);

	const size_t n_admins = dlist_size (admin_cerver->admins);
	if (n_admins) {
		targets = (AdminTarget *) calloc (n_admins, sizeof (AdminTarget));
		*errors = targets ? 0 : 1;
	}

	for (ListElement *le = dlist_start (admin_cerver->admins); targets && le; le = le->next) {
		targets[*n_targets] = admin_target_get ((const Admin *) le->data);

		(void) client_reference (targets[*n_targets].client);
		(void) connection_reference (targets[*n_targets].connection);

		*n_targets += 1;
	}

	(void) pthread_mutex_unlock (admin_cerver->admins->mutex);

	return targets;

}

static u8 admin_cerver_broadcast_to_admin (
	AdminCerver *admin_cerver, const AdminTarget *target, const AdminBroadcast *broadcast
) {

	u8 retval = 1;

	if (broadcast->split) {
		retval = admin_target_send_packet_split (admin_cerver, target, broadcast->packet);
	}

	else if (broadcast->pieces) {
		retval = admin_target_send_packet_pieces (
			admin_cerver, target, broadcast->packet, broadcast->pieces, broadcast->sizes, broadcast->n_pieces
		);
	}

	else {
		retval = admin_target_send_packet (admin_cerver, target, broadcast->packet);
	}

	return retval;

}

// an admin that does not read holds its broadcast, and the next ones, for up to the send timeout: without the lock of
// the admins, because the threads that authenticate and receive from the others need it
static u8 admin_cerver_broadcast (AdminCerver *admin_cerver, const AdminBroadcast *broadcast) {

	u8 errors = 0;

	AdminBroadcasting broadcasting = { admin_cerver, pthread_self (), false, NULL };
	admin_cerver_broadcast_enter (&broadcasting);

	size_t n_targets = 0;
	AdminTarget *targets = admin_cerver_targets (admin_cerver, &n_targets, &errors);

	for (size_t idx = 0; idx < n_targets; idx++) {
		errors |= admin_cerver_broadcast_to_admin (admin_cerver, &targets[idx], broadcast);
	}

	// without a lock, the last reference deletes the data of the application; before the broadcast leaves,
	// so the teardown waits for it too: the application can release what its delete method uses after that
	for (size_t idx = 0; idx < n_targets; idx++) {
		connection_unreference (targets[idx].connection);
		client_unreference (targets[idx].client);
	}

	free (targets);

	admin_cerver_broadcast_leave (&broadcasting);

	return errors;

}

// broadcasts a packet to all connected admins in an admin cerver
// returns 0 on success, 1 on error
u8 admin_cerver_broadcast_to_admins (
	AdminCerver *admin_cerver, Packet *packet
) {

	const AdminBroadcast broadcast = { packet, false, NULL, NULL, 0 };

	return (admin_cerver && packet) ? admin_cerver_broadcast (admin_cerver, &broadcast) : 1;

}

// broadcasts a packet to all connected admins in an admin cerver using packet_send_to_split ()
// returns 0 on success, 1 on error
u8 admin_cerver_broadcast_to_admins_split (
	AdminCerver *admin_cerver, Packet *packet
) {

	const AdminBroadcast broadcast = { packet, true, NULL, NULL, 0 };

	return (admin_cerver && packet) ? admin_cerver_broadcast (admin_cerver, &broadcast) : 1;

}

// broadcasts a packet to all connected admins in an admin cerver using packet_send_pieces ()
// returns 0 on success, 1 on error
u8 admin_cerver_broadcast_to_admins_pieces (
	AdminCerver *admin_cerver, Packet *packet,
	void **pieces, size_t *sizes, u32 n_pieces
) {

	const AdminBroadcast broadcast = { packet, false, pieces, sizes, n_pieces };

	return (admin_cerver && packet) ? admin_cerver_broadcast (admin_cerver, &broadcast) : 1;

}

// registers a newly created admin to the admin cerver structures (internal & poll)
// this will allow the admin cerver to start handling admin's packets
// returns 0 on success, 1 on error
// the limits of the admin cerver, 0 is no limit
static bool admin_cerver_register_allowed (
	const AdminCerver *admin_cerver, const Admin *admin
) {

	bool allowed = true;

	if (admin_cerver->max_admins && (dlist_size (admin_cerver->admins) >= admin_cerver->max_admins)) {
		cerver_log_warning (
			"Cerver %s ADMIN has reached its %u admins",
			admin_cerver->cerver->info->name, (unsigned int) admin_cerver->max_admins
		);

		allowed = false;
	}

	else if (
		admin_cerver->max_admin_connections
		&& (dlist_size (admin->client->connections) > admin_cerver->max_admin_connections)
	) {
		cerver_log_warning (
			"Cerver %s ADMIN rejected an admin with more than %u connections",
			admin_cerver->cerver->info->name, (unsigned int) admin_cerver->max_admin_connections
		);

		allowed = false;
	}

	return allowed;

}

static u8 admin_cerver_register_admin_actual (
	AdminCerver *admin_cerver, Admin *admin, const bool reserved
) {

	u8 retval = 1;

	if (admin_cerver && admin && admin->client && admin_cerver_register_allowed (admin_cerver, admin)) {
		Connection *connection = (Connection *) dlist_start (admin->client->connections)->data;

		if (!(reserved ?
			admin_cerver_poll_reserve_connection (admin_cerver, connection) :
			admin_cerver_poll_register_connection (admin_cerver, connection)
		)) {
			// set before the threads that send to the admins can find it
			admin->admin_cerver = admin_cerver;

			(void) dlist_insert_at_end (admin_cerver->admins, admin);

			CERVER_STATS_ADD (admin_cerver->stats->current_connected_admins, 1);
			CERVER_STATS_ADD (admin_cerver->stats->total_n_admins, 1);

			#ifdef CERVER_STATS
			cerver_log (
				LOG_TYPE_CERVER, LOG_TYPE_ADMIN,
				"Cerver %s ADMIN current connected admins: %lu",
				admin_cerver->cerver->info->name,
				CERVER_STATS_GET (admin_cerver->stats->current_connected_admins)
			);
			#endif

			retval = 0;     // success
		}
	}

	return retval;

}

u8 admin_cerver_register_admin (
	AdminCerver *admin_cerver, Admin *admin
) {

	return admin_cerver_register_admin_actual (admin_cerver, admin, false);

}

u8 admin_cerver_register_admin_reserved (
	AdminCerver *admin_cerver, Admin *admin
) {

	return admin_cerver_register_admin_actual (admin_cerver, admin, true);

}

// the ids of two admins can be the same
static int admin_same (const void *a, const void *b) {

	return (a == b) ? 0 : 1;

}

// unregisters an existing admin from the admin cerver structures (internal & poll)
// returns 0 on success, 1 on error
u8 admin_cerver_unregister_admin (
	AdminCerver *admin_cerver, Admin *admin
) {

	u8 retval = 1;

	if (admin_cerver && admin) {
		if (dlist_remove (admin_cerver->admins, admin, admin_same)) {
			// unregister all his active connections from the poll array
			for (
				ListElement *le = dlist_start (admin->client->connections);
				le; le = le->next
			) {
				admin_cerver_poll_unregister_connection (
					admin_cerver, (Connection *) le->data
				);
			}

			admin->admin_cerver = NULL;

			CERVER_STATS_SUBTRACT (admin_cerver->stats->current_connected_admins, 1);

			#ifdef CERVER_STATS
			cerver_log (
				LOG_TYPE_CERVER, LOG_TYPE_ADMIN,
				"Cerver %s ADMIN current connected admins: %lu",
				admin_cerver->cerver->info->name,
				CERVER_STATS_GET (admin_cerver->stats->current_connected_admins)
			);
			#endif

			retval = 0;
		}
	}

	return retval;

}

// unregisters an admin from the cerver & then deletes it
// returns 0 on success, 1 on error
u8 admin_cerver_drop_admin (
	AdminCerver *admin_cerver, Admin *admin
) {

	u8 retval = 1;

	if (admin_cerver && admin) {
		retval = admin_cerver_unregister_admin (admin_cerver, admin);
		admin_delete (admin);
	}

	return retval;

}

#pragma endregion
