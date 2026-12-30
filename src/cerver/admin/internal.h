/**
 * @file admin/internal.h
 * @internal
 * @brief The methods that the parts of the admin cerver share, never exported by libcerver.so.
 */

#ifndef _CERVER_ADMIN_INTERNAL_H_
#define _CERVER_ADMIN_INTERNAL_H_

#include <stdbool.h>
#include <time.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/admin/admin.h"
#include "cerver/admin/cerver.h"
#include "cerver/admin/stats.h"
#include "cerver/client/client.h"
#include "cerver/connection/connection.h"
#include "cerver/packets/packets.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Allocates the stats of the admin cerver, all in zero.
 *
 * @return the new stats, NULL if they could not be allocated
 */
CERVER_HIDDEN AdminCerverStats *admin_cerver_stats_new (void);

/**
 * @internal
 * @brief Releases the stats of the admin cerver.
 *
 * @param[in] admin_cerver_stats the stats, they can be NULL
 */
CERVER_HIDDEN void admin_cerver_stats_delete (AdminCerverStats *admin_cerver_stats);

/**
 * @internal
 * @brief Counts a packet that was sent to an admin in the stats.
 *
 * @param[in,out] stats the stats
 * @param[in] packet_type the type of the packet
 * @param[in] sent the bytes that were sent
 */
CERVER_HIDDEN void admin_cerver_packet_send_update_stats (
	AdminCerverStats *stats, PacketType packet_type, size_t sent
);

/**
 * @internal
 * @brief The client and the first connection of an admin, where its packets are sent.
 */
typedef struct AdminTarget {

	/** @brief The client of the admin. */
	Client *client;
	/** @brief The first connection of the admin. */
	Connection *connection;

} AdminTarget;

/**
 * @internal
 * @brief Returns where the packets of an admin are sent, without a reference to them.
 *
 * @param[in] admin the admin, with a connection
 * @return its client and its first connection
 */
CERVER_HIDDEN AdminTarget admin_target_get (const Admin *admin);

/**
 * @internal
 * @brief Works as admin_send_packet (), with the client and the connection of the admin.
 *
 * @param[in,out] admin_cerver the admin cerver, its stats count the packet
 * @param[in] target the client and the connection, the admin can have ended when they have a reference
 * @param[in,out] packet the packet
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN u8 admin_target_send_packet (AdminCerver *admin_cerver, const AdminTarget *target, Packet *packet);

/**
 * @internal
 * @brief Works as admin_send_packet_split (), see admin_target_send_packet ().
 *
 * @param[in,out] admin_cerver the admin cerver, its stats count the packet
 * @param[in] target the client and the connection
 * @param[in,out] packet the packet
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN u8 admin_target_send_packet_split (
	AdminCerver *admin_cerver, const AdminTarget *target, Packet *packet
);

/**
 * @internal
 * @brief Works as admin_send_packet_pieces (), see admin_target_send_packet ().
 *
 * @param[in,out] admin_cerver the admin cerver, its stats count the packet
 * @param[in] target the client and the connection
 * @param[in,out] packet the packet
 * @param[in] pieces the pieces
 * @param[in] sizes the size of each piece
 * @param[in] n_pieces the number of pieces
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN u8 admin_target_send_packet_pieces (
	AdminCerver *admin_cerver, const AdminTarget *target, Packet *packet,
	void **pieces, size_t *sizes, u32 n_pieces
);

/**
 * @internal
 * @brief Waits until the broadcasts of the other threads to the admins return, they use the admin cerver.
 *
 * @param[in] admin_cerver the admin cerver
 */
CERVER_HIDDEN void admin_cerver_broadcasts_wait (const AdminCerver *admin_cerver);

/**
 * @internal
 * @brief Works as admin_send_packet (), but it does not wait after a deadline, see packet_send_to_until ().
 *
 * @param[in] admin the admin
 * @param[in] packet the packet
 * @param[in] deadline the deadline (CLOCK_MONOTONIC), many sends can share it
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN u8 admin_send_packet_until (
	const Admin *admin, const Packet *packet, const struct timespec *deadline
);

/**
 * @internal
 * @brief Removes the socket of a connection from the admin poll, see admin_cerver_poll_unregister_sock_fd ().
 *
 * @param[in,out] admin_cerver the admin cerver
 * @param[in] connection the connection
 * @retval 0 the socket was removed
 * @retval 1 a NULL argument, or the socket is not in the poll
 */
CERVER_HIDDEN u8 admin_cerver_poll_unregister_connection (
	AdminCerver *admin_cerver, Connection *connection
);

/**
 * @internal
 * @brief The thread of the admin poll: receives the packets of the admins until the cerver stops.
 *
 * @param[in] cerver_ptr the cerver
 * @return NULL
 */
CERVER_HIDDEN void *admin_poll (void *cerver_ptr);

/**
 * @internal
 * @brief Takes a slot of the admin poll for a connection that is not polled yet.
 * admin_cerver_poll_register_connection () starts to poll it.
 *
 * @param[in,out] admin_cerver the admin cerver
 * @param[in] connection the connection
 * @retval 0 the slot is reserved
 * @retval 1 the poll is full
 */
CERVER_HIDDEN u8 admin_cerver_poll_reserve_connection (
	AdminCerver *admin_cerver, const Connection *connection
);

/**
 * @internal
 * @brief Registers an admin as admin_cerver_register_admin (), but its connection only takes its place in the poll.
 *
 * @param[in,out] admin_cerver the admin cerver
 * @param[in,out] admin the admin, it can be NULL
 * @retval 0 the admin was registered
 * @retval 1 it could not be registered
 */
CERVER_HIDDEN u8 admin_cerver_register_admin_reserved (AdminCerver *admin_cerver, Admin *admin);

/**
 * @internal
 * @brief Searches the admin of a session id and adds the connection to it, with its place in the poll.
 *
 * @param[in,out] admin_cerver the admin cerver
 * @param[in] session_id the session id
 * @param[in,out] connection the connection
 * @param[out] found true if there is an admin with the session id
 * @return the admin, NULL when it was not found or the connection could not be added
 */
CERVER_HIDDEN Admin *admin_connection_add_with_session_id (
	AdminCerver *admin_cerver, const char *session_id, Connection *connection, bool *found
);

/**
 * @internal
 * @brief Removes a connection from its admin, closes it and deletes it. An admin without more connections is also
 * unregistered and deleted.
 *
 * @param[in,out] admin_cerver the admin cerver
 * @param[in,out] admin the admin, invalid when it had no more connections
 * @param[in] connection the connection, compared by its address
 * @return the same status as admin_remove_connection_with_sock_fd ()
 */
CERVER_HIDDEN AdminConnectionsStatus admin_remove_connection (
	AdminCerver *admin_cerver, Admin *admin, Connection *connection
);

/**
 * @internal
 * @brief Removes a connection that was closed by an action of the application, as admin_remove_connection (). It does
 * nothing when the admin does not have it anymore.
 *
 * @param[in,out] admin_cerver the admin cerver
 * @param[in] admin the admin, it can be a deleted one
 * @param[in] connection the connection, it can be a deleted one
 * @param[in] socket the socket of the connection, with a reference
 * @param[in] sock_fd the fd that the socket had
 */
CERVER_HIDDEN void admin_remove_closed_connection (
	AdminCerver *admin_cerver, Admin *admin, Connection *connection, const struct _Socket *socket, const i32 sock_fd
);

/**
 * @internal
 * @brief Removes the connection of an admin that asked to disconnect, and asks its other connections to end.
 *
 * @param[in,out] admin_cerver the admin cerver
 * @param[in,out] admin the admin, invalid when it had no more connections
 * @param[in] connection the connection of the request
 */
CERVER_HIDDEN void admin_disconnect (AdminCerver *admin_cerver, Admin *admin, Connection *connection);

/**
 * @internal
 * @brief Waits for the poll and the update threads of the admins, and for the threads of their handlers, of a cerver
 * that stopped, before the data that they use is released. All of them share a wait of #CERVER_DRAIN_GRACE_TIMEOUT
 * seconds after the timeout of the poll.
 *
 * @param[in,out] admin_cerver the admin cerver, NULL does nothing
 * @return false when one of them did not end: nothing that it can use can be released
 */
CERVER_HIDDEN bool admin_cerver_threads_wait (AdminCerver *admin_cerver);

/**
 * @internal
 * @brief Detaches the threads that admin_cerver_threads_wait () did not join, so they release their own resources when
 * they end. Only for a cerver that nobody tears down again: the next teardown would not wait for them.
 *
 * @param[in,out] admin_cerver the admin cerver, NULL does nothing
 */
CERVER_HIDDEN void admin_cerver_threads_detach (AdminCerver *admin_cerver);

#ifdef __cplusplus
}
#endif

#endif
