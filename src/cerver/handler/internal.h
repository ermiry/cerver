/**
 * @file handler/internal.h
 * @internal
 * @brief What the events and the errors of the cerver share, and the methods of the handler that other parts of
 * cerver use, never exported by libcerver.so.
 */

#ifndef _CERVER_HANDLER_INTERNAL_H_
#define _CERVER_HANDLER_INTERNAL_H_

#include <stdbool.h>
#include <time.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/handler/handler.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _Connection;

/**
 * @internal
 * @brief Stops a handler as handler_stop (), up to a limit.
 *
 * @param[in,out] handler the handler, it can be NULL or without a thread
 * @param[in] limit the absolute time (CLOCK_REALTIME) until its thread is waited for, NULL for no limit
 * @return false when its thread did not end before the limit: the handler keeps it, and it can be stopped again
 */
CERVER_HIDDEN bool handler_stop_until (Handler *handler, const struct timespec *limit);

/**
 * @internal
 * @brief Whether the current thread is the one of a handler with a queue.
 *
 * @param[in] handler the handler, it can be NULL
 * @return true when the thread runs the handler
 */
CERVER_HIDDEN bool handler_is_current (const Handler *handler);

/**
 * @internal
 * @brief Detaches a handler with a queue when the current thread is the one of it, because nothing joins it later.
 *
 * @param[in,out] handler the handler, it can be NULL
 * @return true when the thread runs the handler
 */
CERVER_HIDDEN bool handler_detach_current (Handler *handler);

struct _Cerver;

/**
 * @internal
 * @brief Whether the current thread runs a direct handler with a packet of a cerver.
 *
 * @param[in] cerver the cerver, it is only compared
 * @return true when a direct handler of the cerver did not return in this thread
 */
CERVER_HIDDEN bool handler_direct_is_current (const struct _Cerver *cerver);

/**
 * @internal
 * @brief The arguments of an action, shared by its event and by the data of each trigger: the last one that releases
 * them deletes them, so an event that is replaced or unregistered while its action runs in a thread does not delete
 * the arguments that the action uses.
 */
struct _CerverActionArgs {

	/** @internal @brief The arguments of the action. */
	void *args;
	/** @internal @brief Releases the arguments, NULL to keep them. */
	Action delete_args;
	/** @internal @brief The event and the data of its triggers that point to them, read with __atomic. */
	unsigned int references;

};

/** @internal @brief The shared arguments of an action, see struct _CerverActionArgs. */
typedef struct _CerverActionArgs CerverActionArgs;

/**
 * @internal
 * @brief Creates the shared arguments of an action with one reference, the one of its event.
 *
 * @param[in] args the arguments, NULL creates nothing
 * @param[in] delete_args releases the arguments, it can be NULL
 * @return the shared arguments, NULL for NULL arguments or without memory
 */
CERVER_HIDDEN CerverActionArgs *cerver_action_args_create (void *args, Action delete_args);

/**
 * @internal
 * @brief Takes a reference to the shared arguments of an action.
 *
 * @param[in,out] action_args the shared arguments, it can be NULL
 * @return the same shared arguments
 */
CERVER_HIDDEN CerverActionArgs *cerver_action_args_reference (CerverActionArgs *action_args);

/**
 * @internal
 * @brief Releases a reference to the shared arguments of an action; the last one deletes the arguments.
 *
 * @param[in,out] action_args the shared arguments, it can be NULL
 */
CERVER_HIDDEN void cerver_action_args_release (CerverActionArgs *action_args);

/**
 * @internal
 * @brief Registers in the main poll a connection that the cerver already accepted, like the ones that come back from
 * the poll of a lobby: the max of cerver_set_poll_fds () is only for the new ones.
 *
 * @param[in,out] cerver the cerver
 * @param[in] connection the connection
 * @retval 0 the connection was registered
 * @retval 1 on error
 */
CERVER_HIDDEN u8 cerver_poll_return_connection (struct _Cerver *cerver, struct _Connection *connection);

/**
 * @internal
 * @brief Opens the fd that the process keeps in reserve, when it is not open: with it a connection can still be
 * accepted and closed when the process runs out of fds, instead of staying in the listen backlog.
 *
 * @threadsafety Safe from any thread, the reserve is one for the process.
 */
CERVER_HIDDEN void cerver_accept_reserve_fd_open (void);

/**
 * @internal
 * @brief Rejects the connection that waits in a listening socket of a process without fds: it closes the reserve
 * fd, accepts the connection with the fd that it leaves, closes it and opens the reserve again.
 *
 * @param[in] listen_fd the listening socket, that never waits when no connection does
 * @return true when a connection waited and it was rejected; a process without fds gets EMFILE from accept ()
 * also when no connection waits
 * @threadsafety Safe from any thread.
 */
CERVER_HIDDEN bool cerver_accept_reserve_fd_reject (const int listen_fd);

/**
 * @internal
 * @brief Removes the connection of a receive from the cerver when a handler closed it while it was received.
 *
 * @param[in] cr the receive
 * @param[in] sock_fd the fd that was received
 */
CERVER_HIDDEN void cerver_receive_remove_closed (CerverReceive *cr, const i32 sock_fd);

/**
 * @internal
 * @brief Gets the bytes that complete what the receive handle is assembling: a header, or the packet of one.
 *
 * @param[in] receive_handle the receive handle
 * @return the bytes, at least one
 */
CERVER_HIDDEN size_t receive_handle_missing (const ReceiveHandle *receive_handle);

/**
 * @internal
 * @brief Takes a slot of the main poll for a connection that is not polled yet. It counts as one of its connections,
 * cerver_poll_register_connection () starts to poll it and cerver_poll_unregister_sock_fd () releases it.
 *
 * @param[in,out] cerver the cerver
 * @param[in] connection the connection
 * @retval 0 the slot is reserved
 * @retval 1 the poll is full
 */
CERVER_HIDDEN u8 cerver_poll_reserve_connection (struct _Cerver *cerver, struct _Connection *connection);

/**
 * @internal
 * @brief Checks if the main poll of the cerver has a fd, also when its place is only reserved.
 *
 * @param[in,out] cerver the cerver, with a main poll
 * @param[in] sock_fd the fd
 */
CERVER_HIDDEN bool cerver_poll_has_sock_fd (struct _Cerver *cerver, const i32 sock_fd);

/**
 * @internal
 * @brief Checks if a connection has a slot of the main poll and it is not polled yet.
 *
 * @param[in] cerver the cerver
 * @param[in] sock_fd the fd of the connection
 * @return true if its slot is reserved
 */
CERVER_HIDDEN bool cerver_poll_is_reserved (struct _Cerver *cerver, const i32 sock_fd);

/**
 * @internal
 * @brief Releases the slot of a connection when it is only reserved.
 *
 * @param[in,out] cerver the cerver
 * @param[in] sock_fd the fd of the connection
 */
CERVER_HIDDEN void cerver_poll_release_reserved (struct _Cerver *cerver, const i32 sock_fd);

#ifdef __cplusplus
}
#endif

#endif
