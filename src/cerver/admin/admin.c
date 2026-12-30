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
#include "cerver/connection/end.h"
#include "cerver/connection/registry.h"
#include "cerver/core/cerver.h"
#include "cerver/game/game.h"
#include "cerver/game/internal.h"

#include "cerver/handler/errors.h"
#include "cerver/handler/events.h"
#include "cerver/handler/handler.h"
#include "cerver/network/socket.h"
#include "cerver/packets/internal.h"
#include "cerver/packets/packets.h"

#include "cerver/threads/bsem.h"
#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region admin

const char *admin_connections_status_to_string (
	const AdminConnectionsStatus status
) {

	switch (status) {
		#define XX(num, name, string, description) case ADMIN_CONNECTIONS_STATUS_##name: return #string;
		ADMIN_CONNECTIONS_STATUS_MAP(XX)
		#undef XX
	}

	return admin_connections_status_to_string (ADMIN_CONNECTIONS_STATUS_NONE);

}

const char *admin_connections_status_description (
	const AdminConnectionsStatus status
) {

	switch (status) {
		#define XX(num, name, string, description) case ADMIN_CONNECTIONS_STATUS_##name: return #description;
		ADMIN_CONNECTIONS_STATUS_MAP(XX)
		#undef XX
	}

	return admin_connections_status_description (ADMIN_CONNECTIONS_STATUS_NONE);

}

Admin *admin_new (void) {

	Admin *admin = (Admin *) malloc (sizeof (Admin));
	if (admin) {
		admin->admin_cerver = NULL;

		admin->id = NULL;

		admin->client = NULL;

		admin->data = NULL;
		admin->delete_data = NULL;

		admin->bad_packets = 0;
	}

	return admin;

}

void admin_delete (void *admin_ptr) {

	if (admin_ptr) {
		Admin *admin = (Admin *) admin_ptr;

		str_delete (admin->id);

		client_delete (admin->client);

		if (admin->data) {
			if (admin->delete_data) admin->delete_data (admin->data);
		}

		free (admin);
	}

}

Admin *admin_create (void) {

	Admin *admin = admin_new ();
	if (admin) {
		time_t rawtime = 0;
		(void) time (&rawtime);
		admin->id = str_create ("%ld-%d", rawtime, random_int_in_range (0, 100));
	}

	return admin;

}

Admin *admin_create_with_client (Client *client) {

	Admin *admin = NULL;

	if (client) {
		admin = admin_create ();
		if (admin) admin->client = client;
	}

	return admin;

}

int admin_comparator_with_id (const void *a, const void *b) {

	if (a && b) return strcmp (((Admin *) a)->id->str, ((Admin *) b)->id->str);

	else if (a && !b) return -1;
	else if (!a && b) return 1;
	return 0;

}

// sets dedicated admin data and a way to delete it, if NULL, it won't be deleted
void admin_set_data (
	Admin *admin, void *data, Action delete_data
) {

	if (admin) {
		admin->data = data;
		admin->delete_data = delete_data;
	}

}

static Connection *admin_connection_get_with_sock_fd (
	Admin *admin, const i32 sock_fd
) {

	Connection *retval = NULL;

	if (admin) {
		Connection *connection = NULL;
		for (
			ListElement *le_sub = dlist_start (admin->client->connections);
			le_sub; le_sub = le_sub->next
		) {
			connection = (Connection *) le_sub->data;
			if ((sock_fd > -1) && (connection->socket->sock_fd == sock_fd)) {
				retval = connection;
				break;
			}
		}
	}

	return retval;

}

// gets an admin by a matching connection in its client with the specified sock fd
Admin *admin_get_with_sock_fd (
	AdminCerver *admin_cerver, const i32 sock_fd
) {

	Admin *retval = NULL;

	if (admin_cerver) {
		// the on hold poll registers the admins while the admin poll searches them
		(void) pthread_mutex_lock (admin_cerver->admins->mutex);

		for (
			ListElement *le = dlist_start (admin_cerver->admins);
			le; le = le->next
		) {
			if (admin_connection_get_with_sock_fd (
				(Admin *) le->data, sock_fd)
			) {
				retval = (Admin *) le->data;
				break;
			}
		}

		(void) pthread_mutex_unlock (admin_cerver->admins->mutex);
	}

	return retval;

}

// gets an admin by a matching client's session id
Admin *admin_get_with_session_id (
	AdminCerver *admin_cerver, const char *session_id
) {

	Admin *retval = NULL;

	if (admin_cerver && session_id) {
		(void) pthread_mutex_lock (admin_cerver->admins->mutex);

		Admin *admin = NULL;
		for (
			ListElement *le = dlist_start (admin_cerver->admins);
			le; le = le->next
		) {
			admin = (Admin *) le->data;
			if (client_session_id_is (admin->client, session_id)) {
				retval = admin;
				break;
			}
		}

		(void) pthread_mutex_unlock (admin_cerver->admins->mutex);
	}

	return retval;

}

// the notice of the teardown has the mutex of the admins while it sends, so the lock of the game cerver is not held to
// wait for it
static void admin_cerver_lock (AdminCerver *admin_cerver) {

	game_cerver_lock (admin_cerver->cerver);

	while (pthread_mutex_trylock (admin_cerver->admins->mutex)) {
		game_cerver_unlock (admin_cerver->cerver);

		(void) pthread_mutex_lock (admin_cerver->admins->mutex);
		(void) pthread_mutex_unlock (admin_cerver->admins->mutex);

		game_cerver_lock (admin_cerver->cerver);
	}

}

// one that is asked to disconnect does not get more connections
// returns true if the admin can have them, and the admin when it got this one
static bool admin_connection_add (
	AdminCerver *admin_cerver, Admin *admin, Connection *connection, Admin **added
) {

	// client_drop () asks the connections of the client with this mutex
	(void) pthread_mutex_lock (admin->client->connections->mutex);

	const bool found = !admin->client->drop_client;
	if (found && !admin_cerver_poll_reserve_connection (admin_cerver, connection)) {
		if (!connection_register_to_client (admin->client, connection)) *added = admin;

		else {
			connection->client = NULL;
			(void) admin_cerver_poll_unregister_connection (admin_cerver, connection);
		}
	}

	(void) pthread_mutex_unlock (admin->client->connections->mutex);

	return found;

}

// the admin of the session id gets the connection in the same step that finds it, with its place in the poll
Admin *admin_connection_add_with_session_id (
	AdminCerver *admin_cerver, const char *session_id, Connection *connection, bool *found
) {

	Admin *retval = NULL;

	// the threads that send to the lobby of an admin read its connections with this lock
	admin_cerver_lock (admin_cerver);

	Admin *admin = admin_get_with_session_id (admin_cerver, session_id);

	*found = admin && admin_connection_add (admin_cerver, admin, connection, &retval);

	(void) pthread_mutex_unlock (admin_cerver->admins->mutex);
	game_cerver_unlock (admin_cerver->cerver);

	return retval;

}

// what the admin poll thread finds when it takes a connection out of its admin
typedef struct AdminConnectionTaken {

	bool taken;					// the admin had the connection
	bool last;					// the admin has no more connections, and it was unregistered
	bool disconnected;			// the admin asked to disconnect, its events are the ones of the request

} AdminConnectionTaken;

// an admin without connections leaves the list in the same step,
// so the ones that send to the admins or search them always find a connection
static AdminConnectionTaken admin_connection_take (
	AdminCerver *admin_cerver, Admin *admin, Connection *connection
) {

	AdminConnectionTaken result = { false, false, false };

	// the threads that send to the lobby of an admin read its connections with this lock
	admin_cerver_lock (admin_cerver);

	// out of the poll while its sock fd is still open, so no other connection has it,
	// and before it leaves its admin, that the poll searches
	if (
		connection && client_connection_is_registered (admin->client, connection)
		&& (connection->socket->sock_fd > -1)
	) {
		(void) admin_cerver_poll_unregister_connection (admin_cerver, connection);
	}

	(void) pthread_mutex_lock (admin->client->connections->mutex);
	result.taken = connection && dlist_remove (admin->client->connections, connection, client_connection_same);
	result.disconnected = admin->client->drop_client;

	// a packet can have the connection for longer than the lobby
	if (result.taken) connection->lobby = NULL;

	result.last = dlist_is_empty (admin->client->connections) && client_take_end (admin->client);
	(void) pthread_mutex_unlock (admin->client->connections->mutex);

	if (result.last) (void) admin_cerver_unregister_admin (admin_cerver, admin);

	(void) pthread_mutex_unlock (admin_cerver->admins->mutex);
	game_cerver_unlock (admin_cerver->cerver);

	return result;

}

AdminConnectionsStatus admin_remove_connection (
	AdminCerver *admin_cerver, Admin *admin, Connection *connection
) {

	AdminConnectionsStatus status = ADMIN_CONNECTIONS_STATUS_ERROR;

	const AdminConnectionTaken result = admin_connection_take (admin_cerver, admin, connection);
	const bool events = result.taken && !result.disconnected;

	if (result.taken) {
		connection_drop (admin_cerver->cerver, connection);

		status = ADMIN_CONNECTIONS_STATUS_NONE;
	}

	if (events) cerver_event_trigger (CERVER_EVENT_ADMIN_CLOSE_CONNECTION, admin_cerver->cerver, NULL, NULL);

	if (result.last) {
		// its client is ending, so it can not join a lobby again
		game_client_end (admin_cerver->cerver, admin->client);

		admin_delete (admin);

		if (events) cerver_event_trigger (CERVER_EVENT_ADMIN_DROPPED, admin_cerver->cerver, NULL, NULL);

		status = ADMIN_CONNECTIONS_STATUS_DROPPED;
	}

	return status;

}

// removes the connection from the admin referred to by the sock fd
// checks if there is another active connection in the admin, if not it will be dropped
// returns the resulting status after the operation
AdminConnectionsStatus admin_remove_connection_with_sock_fd (
	AdminCerver *admin_cerver,
	Admin *admin, const i32 sock_fd
) {

	AdminConnectionsStatus status = ADMIN_CONNECTIONS_STATUS_ERROR;

	if (admin_cerver && admin) {
		(void) pthread_mutex_lock (admin_cerver->admins->mutex);

		Connection *connection = admin_connection_get_with_sock_fd (admin, sock_fd);
		const bool empty = dlist_is_empty (admin->client->connections);

		(void) pthread_mutex_unlock (admin_cerver->admins->mutex);

		if (connection || empty) status = admin_remove_connection (admin_cerver, admin, connection);
	}

	return status;

}

// the connection is only in its admin when the application did not drop it,
// and the socket tells the connection from a new one with the same address
void admin_remove_closed_connection (
	AdminCerver *admin_cerver, Admin *admin, Connection *connection, const Socket *socket, const i32 sock_fd
) {

	(void) pthread_mutex_lock (admin_cerver->admins->mutex);

	bool registered = false;
	for (ListElement *le = dlist_start (admin_cerver->admins); le && !registered; le = le->next) {
		registered = (le->data == admin);
	}

	const bool closed = registered
		&& client_connection_is_registered (admin->client, connection) && (connection->socket == socket);

	(void) pthread_mutex_unlock (admin_cerver->admins->mutex);

	if (closed) {
		(void) admin_cerver_poll_unregister_sock_fd (admin_cerver, sock_fd);

		(void) admin_remove_connection (admin_cerver, admin, connection);
	}

}

// the authentication of another connection can still use it,
// so the other ones of the admin are only asked to end, and the poll removes them
void admin_disconnect (AdminCerver *admin_cerver, Admin *admin, Connection *connection) {

	(void) pthread_mutex_lock (admin_cerver->admins->mutex);

	(void) pthread_mutex_lock (admin->client->connections->mutex);

	const bool first = !admin->client->drop_client;
	admin->client->drop_client = true;

	for (ListElement *le = dlist_start (admin->client->connections); le; le = le->next) {
		if (le->data != connection) (void) connection_drop_request ((Connection *) le->data);
	}

	(void) pthread_mutex_unlock (admin->client->connections->mutex);

	(void) pthread_mutex_unlock (admin_cerver->admins->mutex);

	(void) admin_remove_connection (admin_cerver, admin, connection);

	if (first) cerver_event_trigger (CERVER_EVENT_ADMIN_DISCONNECTED, admin_cerver->cerver, NULL, NULL);

}

u8 admin_target_send_packet (AdminCerver *admin_cerver, const AdminTarget *target, Packet *packet) {

	u8 retval = 1;

	packet_set_network_values (packet, NULL, target->client, target->connection, NULL);

	size_t sent = 0;
	if (!packet_send (packet, 0, &sent, false)) {
		admin_cerver_packet_send_update_stats (admin_cerver->stats, packet->packet_type, sent);

		retval = 0;
	}

	else {
		cerver_log_error ("Failed to send packet to admin!");
	}

	return retval;

}

u8 admin_target_send_packet_split (AdminCerver *admin_cerver, const AdminTarget *target, Packet *packet) {

	u8 retval = 1;

	size_t sent = 0;
	if (!packet_send_to_split (packet, &sent, NULL, target->client, target->connection, NULL)) {
		admin_cerver_packet_send_update_stats (admin_cerver->stats, packet->packet_type, sent);

		retval = 0;
	}

	else {
		cerver_log_error ("admin_send_packet_split () - Failed to send packet!");
	}

	return retval;

}

u8 admin_target_send_packet_pieces (
	AdminCerver *admin_cerver, const AdminTarget *target, Packet *packet,
	void **pieces, size_t *sizes, u32 n_pieces
) {

	u8 retval = 1;

	packet_set_network_values (packet, NULL, target->client, target->connection, NULL);

	size_t sent = 0;
	if (!packet_send_pieces (packet, pieces, sizes, n_pieces, 0, &sent)) {
		admin_cerver_packet_send_update_stats (admin_cerver->stats, packet->packet_type, sent);

		retval = 0;
	}

	else {
		cerver_log_error ("admin_send_packet_in_pieces () - Failed to send packet!");
	}

	return retval;

}

AdminTarget admin_target_get (const Admin *admin) {

	return (AdminTarget) { admin->client, (Connection *) dlist_start (admin->client->connections)->data };

}

// sends a packet to the first connection of the specified admin
// returns 0 on success, 1 on error
u8 admin_send_packet (Admin *admin, Packet *packet) {

	u8 retval = 1;

	if (admin && packet) {
		const AdminTarget target = admin_target_get (admin);
		retval = admin_target_send_packet (admin->admin_cerver, &target, packet);
	}

	return retval;

}

u8 admin_send_packet_until (
	const Admin *admin, const Packet *packet, const struct timespec *deadline
) {

	const u8 retval = packet_send_to_until (
		packet, deadline,
		NULL, admin->client, (Connection *) dlist_start (admin->client->connections)->data
	);

	if (!retval) {
		admin_cerver_packet_send_update_stats (
			admin->admin_cerver->stats, packet->packet_type, packet->packet_size
		);
	}

	else {
		cerver_log_error ("Failed to send packet to admin!");
	}

	return retval;

}

// sends a packet to the first connection of the specified admin using packet_send_to_split ()
// returns 0 on success, 1 on error
u8 admin_send_packet_split (Admin *admin, Packet *packet) {

	u8 retval = 1;

	if (admin && packet) {
		const AdminTarget target = admin_target_get (admin);
		retval = admin_target_send_packet_split (admin->admin_cerver, &target, packet);
	}

	return retval;

}

// sends a packet in pieces to the first connection of the specified admin
// returns 0 on success, 1 on error
u8 admin_send_packet_pieces (
	Admin *admin, Packet *packet,
	void **pieces, size_t *sizes, u32 n_pieces
) {

	u8 retval = 1;

	if (admin && packet) {
		const AdminTarget target = admin_target_get (admin);
		retval = admin_target_send_packet_pieces (admin->admin_cerver, &target, packet, pieces, sizes, n_pieces);
	}

	return retval;

}

#pragma endregion
