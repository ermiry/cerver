/**
 * @file connection/internal.h
 * @internal
 * @brief The methods that the parts of the connections share, never exported by libcerver.so.
 */

#ifndef _CERVER_CONNECTION_INTERNAL_H_
#define _CERVER_CONNECTION_INTERNAL_H_

#include <stdbool.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/connection/connection.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief The current thread starts to handle data that it received from the connection, that it can close.
 *
 * @param[in] connection the connection, NULL when another thread will receive from it next
 * @return the previous one, for connection_receiving_end ()
 */
CERVER_HIDDEN const Connection *connection_receiving_start (const Connection *connection);

/**
 * @internal
 * @brief The received data was handled.
 *
 * @param[in] previous the value that connection_receiving_start () returned, it is not read
 */
CERVER_HIDDEN void connection_receiving_end (const Connection *previous);

/**
 * @internal
 * @brief The connection is deleted, a new one with the same address is not the one that the thread receives from.
 *
 * @param[in] connection the connection
 */
CERVER_HIDDEN void connection_receiving_deleted (const Connection *connection);

/**
 * @internal
 * @brief A thread of a cerver receives from the connection, and it is the one that removes it.
 *
 * @param[in] connection a connection with a socket
 * @return true if it has one
 */
CERVER_HIDDEN bool connection_is_received (Connection *connection);

/**
 * @internal
 * @brief The connection leaves the cerver: no thread receives from it, and the one that has it closes it.
 *
 * @param[in,out] connection a connection with a socket
 */
CERVER_HIDDEN void connection_release (Connection *connection);

/**
 * @internal
 * @brief Takes a reference to the connection: connection_delete () ends it, and its memory waits for the reference.
 *
 * @param[in,out] connection a connection whose owner can not delete it meanwhile, like in the thread that receives from it
 * @return the connection, whose reference is given back with connection_unreference ()
 */
CERVER_HIDDEN Connection *connection_reference (Connection *connection);

/**
 * @internal
 * @brief Gives a reference back; the last one releases the connection, that was already ended.
 *
 * It does not wait for any thread, so a handler can be the one that releases it.
 *
 * @param[in] connection the connection
 */
CERVER_HIDDEN void connection_unreference (Connection *connection);

/**
 * @internal
 * @brief Shuts down the socket of a connection with attempt reconnect, that does not connect again.
 *
 * It does not wait for its update thread, and the connection is still the one of its client, that ends it. A connect that
 * is in progress ends first, and then its socket is closed.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void connection_reconnect_stop (Connection *connection);

/**
 * @internal
 * @brief The update thread of the connection does not read its socket anymore: any other thread can close it since here.
 *
 * The socket of a connection that was stopped is closed.
 *
 * @param[in,out] connection a connection with a mutex, in its update thread or when that one could not be created
 */
CERVER_HIDDEN void connection_update_close_end (Connection *connection);

/**
 * @internal
 * @brief Closes the socket of a connection that is not active, after who stopped it shut it down.
 *
 * @param[in,out] connection a connection with a mutex, in the thread that closes its socket
 */
CERVER_HIDDEN void connection_update_close (Connection *connection);

/**
 * @internal
 * @brief Tells who waits for the update thread of a connection that it is active again.
 *
 * @param[in,out] connection a connection with a mutex, that is active
 */
CERVER_HIDDEN void connection_update_connected (Connection *connection);

/**
 * @internal
 * @brief Deletes the packets of the send queue that were not sent.
 *
 * @param[in,out] connection a connection with a send queue, that has another reference than the ones of the packets
 */
CERVER_HIDDEN void connection_send_queue_clear (Connection *connection);

/**
 * @internal
 * @brief Closes the socket of an active connection and sets it as disconnected.
 *
 * It is the end that the library uses for the connections that no other thread receives from.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void connection_close (Connection *connection);

/**
 * @internal
 * @brief Sets the stats in zero, with their packets per type in their own storage.
 *
 * @param[out] stats the stats
 */
CERVER_HIDDEN void connection_stats_init (ConnectionStats *stats);

/**
 * @internal
 * @brief Releases stats that were allocated, not the ones embedded in the connection.
 *
 * @param[in] connection the connection
 * @param[in] stats the stats, they can be NULL
 */
CERVER_HIDDEN void connection_stats_delete (
	Connection *connection, ConnectionStats *stats
);

/**
 * @internal
 * @brief Takes a deleted connection to reuse it, or allocates a new one with its embedded mutexes and condition.
 *
 * @return the connection, NULL if it could not be allocated
 */
CERVER_HIDDEN Connection *connection_allocate (void);

/**
 * @internal
 * @brief Keeps a deleted connection to be reused, or destroys it when there are #CONNECTION_RECYCLE_LIMIT.
 *
 * @param[in] connection the connection
 */
CERVER_HIDDEN void connection_recycle (Connection *connection);

/**
 * @internal
 * @brief Deletes the mutexes and the condition of the connection that are not the embedded ones.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void connection_synchronization_delete (Connection *connection);

/**
 * @internal
 * @brief The TLS of the TCP connections of a client: a connect takes it once, for all of its steps.
 *
 * @param[in] client the client, it can be NULL
 * @param[in] connection the connection
 * @return the TLS, released with client_tls_delete (), NULL in the clear
 */
CERVER_HIDDEN struct _ClientTls *connection_client_tls_take (const struct _Client *client, const Connection *connection);

/**
 * @internal
 * @brief A connection that had TLS never connects in the clear, also when it was taken out of its client.
 *
 * @param[in] connection the connection
 * @param[in] client_tls the one of connection_client_tls_take (), NULL in the clear
 * @return true when the connection needs TLS and there is none, so no attempt can connect
 */
CERVER_HIDDEN bool connection_connect_lacks_tls (const Connection *connection, const struct _ClientTls *client_tls);

/**
 * @internal
 * @brief Tries once every resolved address of the cerver until one connects, with the TLS set in the socket, see
 * connection_connect_handshake ().
 *
 * @param[in,out] connection the connection
 * @param[in,out] client_tls the one of connection_client_tls_take (), NULL in the clear
 * @param[in] fresh true in the first round, when the socket of connection_init () can be used
 * @retval 0 an address connected
 * @retval 1 every address failed, or the connection was ended
 */
CERVER_HIDDEN u8 connection_connect_round (Connection *connection, struct _ClientTls *client_tls, const bool fresh);

/**
 * @internal
 * @brief Runs the handshake of a connection that connection_connect_round () connected with TLS: its sends fail until
 * it ends.
 *
 * @param[in,out] connection the connection
 * @param[in] client_tls the one of connection_connect_round ()
 * @retval 0 the handshake ended, or there is no TLS
 * @retval 1 the handshake failed or the connection was ended, its socket must be closed
 */
CERVER_HIDDEN u8 connection_connect_handshake (Connection *connection, const struct _ClientTls *client_tls);

/**
 * @internal
 * @brief Connects like connection_connect (), with the TLS of the client that the caller already checked.
 *
 * @param[in,out] connection the connection
 * @param[in] client the client, it can be NULL
 * @retval 0 the connection was established
 * @retval 1 it failed to connect
 */
CERVER_HIDDEN int connection_connect_with_client (Connection *connection, const struct _Client *client);

/**
 * @internal
 * @brief The send thread of the connection: it sends and deletes the packets of the queue until it is stopped.
 *
 * @param[in] connection_ptr the connection
 * @return NULL
 */
CERVER_HIDDEN void *connection_send_thread (void *connection_ptr);

/**
 * @internal
 * @brief Returns whether the connection is active, read with __atomic.
 *
 * @param[in] connection the connection
 * @return true while the connection is active
 * @threadsafety Safe from any thread: a client teardown and the reconnection thread read it at the same time.
 */
CERVER_HIDDEN bool connection_is_active (const Connection *connection);

/**
 * @internal
 * @brief Sets whether the connection is active, written with __atomic.
 *
 * @param[in,out] connection the connection
 * @param[in] active the new value
 */
CERVER_HIDDEN void connection_set_active (Connection *connection, const bool active);

/**
 * @internal
 * @brief Takes the end of an active connection: it sets it inactive and returns whether it was active.
 *
 * @param[in,out] connection the connection
 * @return true only for the one thread that took it, the one that ends the connection
 * @threadsafety Safe from any thread: two threads that end the same connection never both end it.
 */
CERVER_HIDDEN bool connection_take_end (Connection *connection);

/**
 * @internal
 * @brief Removes a connection that was closed from the poll and the maps of the cerver, by the fd that it had.
 *
 * @param[in,out] cerver the cerver
 * @param[in] connection the connection
 * @param[in] sock_fd the fd that its socket had
 * @retval 0 it was removed
 * @retval 1 the poll or the maps did not have the fd
 */
CERVER_HIDDEN u8 connection_remove_sock_fd_from_cerver (
	struct _Cerver *cerver, const Connection *connection, const i32 sock_fd
);

#ifdef __cplusplus
}
#endif

#endif
