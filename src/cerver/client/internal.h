/**
 * @file client/internal.h
 * @internal
 * @brief The methods that the parts of the client share, never exported by libcerver.so.
 */

#ifndef _CERVER_CLIENT_INTERNAL_H_
#define _CERVER_CLIENT_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/client/client.h"
#include "cerver/connection/connection.h"
#include "cerver/files/files.h"
#include "cerver/files/send.h"
#include "cerver/handler/receive.h"
#include "cerver/packets/packets.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Allocates a ClientConnection with a client and one of its connections.
 *
 * @param[in] client the client
 * @param[in] connection the connection
 * @return the new ClientConnection, released with client_connection_aux_delete (); NULL if it could not be
 * allocated
 */
CERVER_HIDDEN ClientConnection *client_connection_aux_new (
	Client *client, Connection *connection
);

/**
 * @internal
 * @brief Starts a client that is not running: it sets it as running and starts its handlers.
 *
 * @param[in,out] client the client
 * @retval 0 the client was started, or it was already running
 * @retval 1 a NULL client or its handlers failed to start
 */
CERVER_HIDDEN u8 client_start (Client *client);

/**
 * @internal
 * @brief Releases the action of an event, its response and its arguments.
 *
 * @param[in] ptr the event, it can be NULL
 */
CERVER_HIDDEN void client_event_delete (void *ptr);

/**
 * @internal
 * @brief Releases the action of an error and its arguments.
 *
 * @param[in] client_error_ptr the error, it can be NULL
 */
CERVER_HIDDEN void client_error_delete (void *client_error_ptr);

/**
 * @internal
 * @brief Handles a PACKET_TYPE_ERROR packet: it triggers the error of the client of its type.
 *
 * @param[in] packet the packet
 */
CERVER_HIDDEN void client_error_packet_handler (Packet *packet);

/**
 * @internal
 * @brief Work that the current thread does for a client and that client_teardown () waits for: its caller has it in
 * its stack until it ends.
 */
typedef struct ClientThreadWork {

	const Client *client;						/**< @brief The client that the thread works for. */
	const struct ClientThreadWork *previous;	/**< @brief The work that this one runs inside of, NULL if none. */

} ClientThreadWork;

/**
 * @internal
 * @brief The current thread starts a work that client_teardown () waits for.
 *
 * @param[out] work the work, in the stack of the caller
 * @param[in] client the client
 */
CERVER_HIDDEN void client_thread_work_start (ClientThreadWork *work, const Client *client);

/**
 * @internal
 * @brief The last work that the current thread started has ended.
 *
 * @param[in] work the work
 */
CERVER_HIDDEN void client_thread_work_end (const ClientThreadWork *work);

/**
 * @internal
 * @brief Counts an async thread of the client that starts (delta > 0) or ends, and wakes up the threads that wait
 * for them.
 *
 * @param[in,out] client the client, one without its lock is ignored
 * @param[in] delta positive for a new thread, otherwise one that ended
 */
CERVER_HIDDEN void client_async_thread_count (Client *client, const int delta);

/**
 * @internal
 * @brief Creates a detachable async thread of the client, counted for client_requests_wait () and
 * client_teardown ().
 *
 * @param[in] cc the client and the connection, the thread owns it; released when the thread could not be created
 * @param[in] work the method of the thread
 * @retval 0 the thread was created
 * @retval 1 the thread could not be created
 */
CERVER_HIDDEN unsigned int client_async_thread_create (
	ClientConnection *cc, void *(*work) (void *)
);

/**
 * @internal
 * @brief The comparator that finds a connection by its address, and not by its fd.
 *
 * @param[in] a a connection
 * @param[in] b another connection
 * @return 0 if they are the same one, otherwise 1
 */
CERVER_HIDDEN int client_connection_same (const void *a, const void *b);

/**
 * @internal
 * @brief Returns whether the client has the connection, without reading the connection.
 *
 * @param[in] client the client, with its lock held
 * @param[in] connection the connection, it can be a deleted one
 * @return true if it is in the list of the client
 */
CERVER_HIDDEN bool client_connection_is_registered (
	const Client *client, const Connection *connection
);

/**
 * @internal
 * @brief Removes a connection from its client and from the structures of the cerver, closes it and deletes it. A
 * client that has no more connections is also removed from the cerver and deleted, by a single thread. It must be
 * called by the thread that receives from the connection.
 *
 * @param[in,out] cerver the cerver
 * @param[in,out] client the client, invalid when it had no more connections
 * @param[in] connection the connection, compared by its address
 * @return CLIENT_CONNECTIONS_STATUS_DROPPED when the connection (or the client) was dropped,
 * CLIENT_CONNECTIONS_STATUS_ERROR when the client does not have it
 */
CERVER_HIDDEN ClientConnectionsStatus client_remove_connection (
	struct _Cerver *cerver, Client *client, Connection *connection
);

/**
 * @internal
 * @brief Removes a connection from its client, closes it and deletes it. It must be called by the thread that receives
 * from the connection, or when no thread does.
 *
 * @param[in] cerver the cerver
 * @param[in,out] client the client
 * @param[in] connection the connection, compared by its address, invalid after a successful call
 * @retval 0 the connection was dropped
 * @retval 1 the client does not have it
 */
CERVER_HIDDEN u8 client_connection_drop_received (
	struct _Cerver *cerver, Client *client, Connection *connection
);

/**
 * @internal
 * @brief Marks a client that asked to disconnect and asks its other connections to end. The thread that receives from
 * each connection removes it with client_remove_connection (), and the last one deletes the client.
 *
 * @param[in,out] cerver the cerver
 * @param[in,out] client the client, only valid after the call while the thread of connection does not remove it
 * @param[in] connection the connection of the request, that its thread removes next, NULL to ask all of them
 * @return true if the client was not disconnecting, so the caller triggers CERVER_EVENT_CLIENT_DISCONNECTED
 */
CERVER_HIDDEN bool client_disconnect_request (
	struct _Cerver *cerver, Client *client, const Connection *connection
);

/**
 * @internal
 * @brief Removes a connection that was closed while its thread received from it, as client_remove_connection (). It
 * does nothing when the client does not have it anymore.
 *
 * @param[in,out] cerver the cerver
 * @param[in,out] client the client that the connection had; it can be a deleted one, that the map of the cerver does
 * not have for the sock fd
 * @param[in] connection the connection, it can be a deleted one
 * @param[in] socket the socket that was received, with a reference
 * @param[in] sock_fd the fd that the socket had
 * @param[in] handled if its handler received from it: the player of the client leaves its lobby with it. If not, the
 * player stays while the client has another connection
 */
CERVER_HIDDEN void client_remove_closed_connection (
	struct _Cerver *cerver, Client *client, Connection *connection,
	const struct _Socket *socket, const i32 sock_fd,
	const bool handled
);

/**
 * @internal
 * @brief Checks if a client has a connection.
 *
 * @param[in] client the client, it must be alive
 * @param[in] connection the connection, it is only compared: it can be a deleted one
 */
CERVER_HIDDEN bool client_connection_has (Client *client, const Connection *connection);

/**
 * @internal
 * @brief A client whose event runs before the handler of its connection starts.
 *
 * The action can take the connection out of the client while other threads end the rest of its connections, so the
 * client is not deleted until client_start_end (). It lives in the stack of the thread that runs the event.
 */
typedef struct _ClientStart {

	/** @internal @brief The cerver. */
	struct _Cerver *cerver;
	/** @internal @brief The client. */
	Client *client;
	/** @internal @brief The connection of the events, only compared: it can be a deleted one. */
	const Connection *connection;
	/** @internal @brief A thread of the cerver removed the last connection of the client, whose event is pending. */
	bool dropped;
	/** @internal @brief The next client whose event runs. */
	struct _ClientStart *next;

} ClientStart;

/**
 * @internal
 * @brief The current thread starts to run the events of a connection of the client.
 *
 * @param[out] start the start, that must be alive until client_start_end ()
 * @param[in] cerver the cerver
 * @param[in] client the client, that has the connection
 * @param[in] connection the connection
 */
CERVER_HIDDEN void client_start_begin (
	ClientStart *start, struct _Cerver *cerver, Client *client, const Connection *connection
);

/**
 * @internal
 * @brief Removes the connection from the client, without deleting it, also when a thread of the cerver receives from
 * it. It is for the threads that own the connection, the application uses client_connection_remove ().
 *
 * @param[in,out] client the client
 * @param[in] connection the connection
 * @retval 0 the connection was removed
 * @retval 1 the client does not have it, or it is ending
 */
CERVER_HIDDEN u8 client_connection_remove_owned (Client *client, Connection *connection);

/**
 * @internal
 * @brief The actions of the events returned.
 *
 * When one of them took the connection out of the client, the place and the sock fd that it had in the cerver are
 * released, and a client without more connections leaves its lobby and is deleted.
 *
 * @param[in] start a start that began
 * @param[in] connection the connection, it is only compared: it can be a deleted one
 * @param[in] sock_fd the sock fd that the connection had before the events
 * @return true if the client still has the connection, false when the client must not be used anymore
 */
CERVER_HIDDEN bool client_start_end (const ClientStart *start, const Connection *connection, const i32 sock_fd);

/**
 * @internal
 * @brief Searches the client of a session id and adds the connection to it, in a single step.
 *
 * @param[in,out] cerver the cerver, with sessions
 * @param[in] session_id the session id
 * @param[in,out] connection the connection
 * @return the client; NULL if no client has the session id, or if the one that has it is ending
 */
CERVER_HIDDEN Client *client_connection_add_with_session_id (
	struct _Cerver *cerver, const char *session_id, Connection *connection
);

/**
 * @internal
 * @brief Takes a connection that is not in the poll nor in the maps of the cerver out of its client. The connection
 * is not closed, and a client that has no more connections is removed from the cerver and deleted.
 *
 * @param[in,out] cerver the cerver
 * @param[in,out] client the client, invalid when it had no more connections
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void client_connection_give_back (
	struct _Cerver *cerver, Client *client, Connection *connection
);

/**
 * @internal
 * @brief Asks the update thread of the connection to end it, when it has one.
 *
 * @param[in,out] connection the connection
 * @return true if the connection has an update thread, that ends it
 */
CERVER_HIDDEN bool client_connection_end_request (Connection *connection);

/**
 * @internal
 * @brief Reads and handles the next packet of a connection in this thread, without its update thread.
 *
 * A read that fails, or a cerver that closes the connection (its receive or a close packet ends it), only closes the
 * connection: it stays registered to the client until its caller ends it.
 *
 * @param[in,out] client the client
 * @param[in,out] connection the connection, connected and without an update thread
 * @retval 0 the packet was handled and the connection is still active
 * @retval 1 the packet could not be read or the connection was closed
 */
CERVER_HIDDEN unsigned int client_connection_read_direct (
	Client *client, Connection *connection
);

/**
 * @internal
 * @brief The default file upload handler: it saves the file in the uploads path of the client, as
 * `<uploads path>/<time>-<random>-<filename>`, with file_receive_unique (), that tries another random number while
 * the name exists (since the 1.9.5; it was `<time>-<filename>` and overwrote a file with the same name).
 *
 * @param[in,out] client the client, with its uploads path
 * @param[in,out] connection the connection
 * @param[in] file_header the header of the file
 * @param[in] file_data the first bytes of the file, that came with its packet
 * @param[in] file_data_len the size of file_data
 * @param[out] saved_filename the name of the saved file, allocated with malloc ()
 * @retval 0 the file was saved
 * @retval 1 the file could not be received
 */
CERVER_HIDDEN u8 client_file_receive (
	Client *client, Connection *connection,
	FileHeader *file_header,
	const char *file_data, size_t file_data_len,
	char **saved_filename
);

/**
 * @internal
 * @brief Handles a packet that a client received, checking it first when the client checks its packets.
 *
 * @param[in] packet the packet
 * @retval 0 the packet was handled
 * @retval 1 the packet was bad or could not be handled
 */
CERVER_HIDDEN u8 client_packet_handler (Packet *packet);

/**
 * @internal
 * @brief Assembles the packets from the received buffers, no matter where the buffers are split, and handles
 * them.
 *
 * @param[in,out] receive_handle the receive of the connection
 */
CERVER_HIDDEN void client_receive_handle_buffer (ReceiveHandle *receive_handle);

/**
 * @internal
 * @brief Performs the recv () of the socket of the connection and handles its failures.
 *
 * @param[in,out] client the client
 * @param[in,out] connection the connection
 * @param[out] buffer the buffer
 * @param[in] buffer_size the size of the buffer
 * @param[out] rc the bytes received
 * @return RECEIVE_ERROR_NONE, RECEIVE_ERROR_TIMEOUT, or the error of the receive
 */
CERVER_HIDDEN ReceiveError client_receive_actual (
	Client *client, Connection *connection,
	char *buffer, const size_t buffer_size,
	size_t *rc
);

/**
 * @internal
 * @brief Handles a datagram that an UDP connection received: a plain one, or one with the token of the connection
 * once it has one.
 *
 * @param[in,out] client the client
 * @param[in,out] connection the connection
 * @param[in] datagram the datagram
 * @param[in] size the size of the datagram
 * @retval 0 the packet of the datagram was handled
 * @retval 1 the datagram was not valid
 */
CERVER_HIDDEN u8 client_receive_datagram (
	Client *client, Connection *connection,
	const char *datagram, const size_t size
);

/**
 * @internal
 * @brief Reads an amount of bytes from the socket of the connection into the buffer.
 *
 * It only returns once the requested bytes have been received or on an error; a timeout receives again.
 *
 * @param[in,out] client the client
 * @param[in,out] connection the connection
 * @param[out] buffer the buffer
 * @param[in] buffer_size the size of the buffer
 * @param[in] requested_data the bytes to read
 * @retval RECEIVE_ERROR_NONE every byte was received
 * @retval RECEIVE_ERROR_FAILED the receive failed before
 */
CERVER_HIDDEN ReceiveError client_receive_data (
	Client *client, Connection *connection,
	char *buffer, const size_t buffer_size,
	size_t requested_data
);

/**
 * @internal
 * @brief The client is ending: it does not get another player, not even with its other connections.
 *
 * @param[in,out] client the client
 */
CERVER_HIDDEN void client_set_dropped (Client *client);

/**
 * @internal
 * @brief Registers a client with its only connection as client_register_to_cerver (), but the connection only takes
 * its place in the poll: cerver_handler_register_connection () starts to receive from it.
 *
 * @param[in,out] cerver the cerver
 * @param[in,out] client the client
 * @retval 0 the client is registered
 * @retval 1 it could not be registered, or the poll is full
 */
CERVER_HIDDEN u8 client_register_to_cerver_reserved (struct _Cerver *cerver, Client *client);

/**
 * @internal
 * @brief Takes a reference to the client: client_delete () ends it, and its memory waits for the reference.
 *
 * @param[in,out] client a client that can not be deleted meanwhile, like in the thread that receives from one of its
 * connections, that stays in the client until that thread removes it
 * @return the client, whose reference is given back with client_unreference ()
 */
CERVER_HIDDEN Client *client_reference (Client *client);

/**
 * @internal
 * @brief Gives a reference back; the last one releases the client and the data of the application.
 *
 * It does not wait for any thread nor take a lock of the cerver, so a handler can be the one that releases it.
 *
 * @param[in] client the client
 */
CERVER_HIDDEN void client_unreference (Client *client);

/**
 * @internal
 * @brief Deletes the packet handlers of a client that was deleted, and the packets in their queues.
 *
 * @param[in,out] client the client, that no update thread uses to handle packets; without its lock
 */
CERVER_HIDDEN void client_packet_handlers_delete (Client *client);

/**
 * @internal
 * @brief The first part of client_unreference (), for a thread that has a lock of the client.
 *
 * @param[in,out] client the client, it is only used after it by who got the last reference
 * @return true when it was the last reference: the thread calls client_release () without any lock
 */
CERVER_HIDDEN bool client_reference_take_last (Client *client);

/**
 * @internal
 * @brief Releases the client and the data of the application, after client_reference_take_last () returned true.
 *
 * @param[in] client the client
 */
CERVER_HIDDEN void client_release (Client *client);

/**
 * @internal
 * @brief Takes the end of the client, with the mutex of its connections: only the thread that gets it deletes the client,
 * that does not get another player nor more connections.
 *
 * @param[in,out] client the client
 * @return false when another thread already has it
 */
CERVER_HIDDEN bool client_take_end (Client *client);

/**
 * @internal
 * @brief Checks if the client has a session id, that another thread can change.
 *
 * @param[in,out] client the client
 * @param[in] session_id the session id
 * @return true if it is the one of the client
 */
CERVER_HIDDEN bool client_session_id_is (Client *client, const char *session_id);

#ifdef __cplusplus
}
#endif

#endif
