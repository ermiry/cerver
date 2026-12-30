/**
 * @file core/internal.h
 * @internal
 * @brief The methods that the parts of the Cerver share, never exported by libcerver.so.
 */

#ifndef _CERVER_CORE_INTERNAL_H_
#define _CERVER_CORE_INTERNAL_H_

#include <stdbool.h>

#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"
#include "cerver/core/listener.h"
#include "cerver/core/report.h"

/** @internal @brief The inactive clients of one check that are logged by their id, the rest only by their count. */
#define CERVER_INACTIVE_LOG_BATCH		256

/** @internal @brief The first room for the sockets of a check that are shut down after the clients lock, it doubles. */
#define CERVER_INACTIVE_SHUTDOWN_BATCH	256

/** @internal @brief The read end of Cerver::stop_pipe. */
#define CERVER_STOP_PIPE_READ			0
/** @internal @brief The write end of Cerver::stop_pipe. */
#define CERVER_STOP_PIPE_WRITE			1
/** @internal @brief The ends of Cerver::stop_pipe. */
#define CERVER_STOP_PIPE_ENDS			2

/** @internal @brief The seconds that all the clients, or all the admins, have to take the packet of the teardown. */
#define CERVER_TEARDOWN_NOTICE_TIMEOUT	1

/** @internal @brief The index of PACKET_TYPE_APP in the request stats and handlers. */
#define CERVER_REQUEST_APP				0
/** @internal @brief The index of PACKET_TYPE_APP_ERROR in the request stats and handlers. */
#define CERVER_REQUEST_APP_ERROR		1
/** @internal @brief The index of PACKET_TYPE_CUSTOM in the request stats and handlers. */
#define CERVER_REQUEST_CUSTOM			2

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Sets whether the cerver is running, with __atomic.
 *
 * @param[in,out] cerver the cerver
 * @param[in] value the new value
 */
CERVER_HIDDEN void cerver_set_running (Cerver *cerver, bool value);

/**
 * @internal
 * @brief Returns whether a stop of the cerver was requested (cerver_stop_request ()), with __atomic: a web
 * cerver that stops does not keep its connections for another request.
 *
 * A cerver that has not started is not stopping.
 *
 * @param[in] cerver the cerver
 * @return true after a stop was requested, false for a NULL cerver
 */
CERVER_HIDDEN bool cerver_is_stopping (const Cerver *cerver);

/**
 * @internal
 * @brief Works as cerver_teardown (), and also tells if the cerver was drained and released.
 *
 * @param[in] cerver the cerver
 * @param[out] drained true only for the call that released it, false when its threads still use it, or when the
 * return is 1; it does not change for a NULL cerver
 * @retval 0 the cerver was torn down
 * @retval 1 the errors of cerver_teardown ()
 */
CERVER_HIDDEN u8 cerver_teardown_drained (Cerver *cerver, bool *drained);

/**
 * @internal
 * @brief Returns whether the cerver is leaving, with __atomic: a stop was requested and it waits its delay
 * (cerver_set_stop_delay ()), or it is already stopping. A web cerver that leaves answers that it is not ready and
 * does not keep its connections for another request, but it still takes requests.
 *
 * @param[in] cerver the cerver
 * @return true once a stop was requested, with a delay or without one; false for a NULL cerver
 * @since 2.3
 */
CERVER_HIDDEN bool cerver_is_leaving (const Cerver *cerver);

/**
 * @internal
 * @brief Starts the thread that waits the stop delay of a cerver that has one, with its pipe; nothing is done
 * without a delay.
 *
 * @param[in,out] cerver the cerver, in cerver_start ()
 * @retval 0 the thread runs, or the cerver has no delay
 * @retval 1 the pipe or the thread could not be created
 * @since 2.3
 */
CERVER_HIDDEN u8 cerver_stop_delay_start (Cerver *cerver);

/**
 * @internal
 * @brief A signal interrupted a wait of the thread of cerver_start (): with a stop delay it is the first request to
 * stop, unless its handler already asked for it, and that thread goes on with its wait until the delay ends. The
 * second interruption ends the delay.
 *
 * @param[in,out] cerver the cerver
 * @return true when the cerver is leaving with its delay, false when the signal has to stop it now: without a delay,
 * when it is already stopping, and for the second signal
 * @note Only the thread of cerver_start () calls it, once for each EINTR.
 * @since 2.3
 */
CERVER_HIDDEN bool cerver_stop_delay_interrupted (Cerver *cerver);

/**
 * @internal
 * @brief Closes the ends of the pipe of the stop delay of a cerver that is deleted.
 *
 * @param[in,out] cerver the cerver
 * @since 2.3
 */
CERVER_HIDDEN void cerver_stop_delay_pipe_close (Cerver *cerver);

/**
 * @internal
 * @brief The caller ends the listeners by itself when the cerver stops, after it accepted what waits in them
 * (cerver_set_stop_accept_timeout ()): cerver_stop_request () does not shut them down.
 *
 * A stop that was requested before this call could have shut them down already.
 *
 * @param[in,out] cerver the cerver
 * @return false when the cerver closes its port as soon as it stops
 */
CERVER_HIDDEN bool cerver_stop_accept_start (Cerver *cerver);

/**
 * @internal
 * @brief Tells how long what waits in the listeners of a cerver that stops can still be accepted.
 *
 * @param[in] cerver the cerver
 * @return the milliseconds since the stop, 0 when the port is closed at once: the ones of
 * cerver_set_stop_accept_timeout (), but no more than its drain, or none if another request to stop ended them
 */
CERVER_HIDDEN u64 cerver_stop_accept_time (const Cerver *cerver);

/**
 * @internal
 * @brief The times of cerver_stop_accept_time () that a thread that accepts can take: the one of the connections that
 * still arrive, and the one of what is left when they do not stop coming.
 */
#define CERVER_STOP_ACCEPT_TIMES			2

/**
 * @internal
 * @brief Shuts the listeners of the cerver down, and leaves them to cerver_stop_request () again.
 *
 * It is safe in a signal handler.
 *
 * @param[in,out] cerver the cerver
 */
CERVER_HIDDEN void cerver_stop_accept_end (Cerver *cerver);

/**
 * @brief Tells if no connection waits in a listener, without waiting for one.
 *
 * @param[in] sock the socket of the listener
 *
 * @return true if none waits, also when it can not tell
 */
CERVER_HIDDEN bool cerver_stop_listener_is_empty (const i32 sock);

/**
 * @internal
 * @brief The listener takes no more connections: the kernel ignores the new ones, that try again a second later. It
 * waits up to a millisecond for the ones that were connecting.
 *
 * It is safe in a signal handler. When no connection waits after it, a shutdown () of the listener can only reset one
 * whose handshake had started and took longer than that. The wait ends with the first connection: the caller accepts it
 * and calls this again.
 *
 * @param[in] sock the socket of the listener
 * @return true if a connection waits in the listener
 * @since 2.3
 */
CERVER_HIDDEN bool cerver_stop_listener_settle (const i32 sock);

/**
 * @internal
 * @brief A connection that was accepted after its cerver stopped can receive: it takes from its listener what
 * cerver_stop_listener_settle () did to it. It does nothing while the cerver runs.
 *
 * @param[in] cerver the cerver
 * @param[in] sock the socket of the connection
 * @since 2.3
 */
CERVER_HIDDEN void cerver_stop_accepted (const Cerver *cerver, const i32 sock);

/**
 * @brief Ends a wait of thpool_wait_space () like its timeout, or the next one when there is none. A signal handler can
 * call it.
 *
 * @param[in] thpool the thpool that has the wait
 */
CERVER_HIDDEN void thpool_wait_space_end (const struct Thpool *thpool);

/**
 * @internal
 * @brief Works as thpool_init () for a thpool that the teardown of a cerver waits for, see cerver_thread_enter ().
 *
 * @param[in,out] thpool the thpool
 * @param[in] cerver the cerver, NULL for a thpool of the application
 * @retval 0 the threads started
 * @retval 1 the errors of thpool_init ()
 */
CERVER_HIDDEN unsigned int thpool_init_of (struct Thpool *thpool, const Cerver *cerver);

/**
 * @internal
 * @brief The current thread is one that the teardown of a cerver waits for, so it can not wait for that teardown.
 *
 * @param[in] cerver the cerver, it is only compared; NULL for none
 * @return the cerver that the thread had before, NULL when it had none
 */
CERVER_HIDDEN const Cerver *cerver_thread_enter (const Cerver *cerver);

/**
 * @internal
 * @brief Whether the current thread is one of a group.
 *
 * @param[in] group the group, it is only compared
 * @return true while the work of the group did not return in this thread
 */
CERVER_HIDDEN bool thread_group_is_current (const struct ThreadGroup *group);

/**
 * @internal
 * @brief Creates the stop pipe of a new cerver, both ends close on exec and do not block.
 *
 * @param[out] cerver the cerver
 */
CERVER_HIDDEN void cerver_stop_pipe_create (Cerver *cerver);

/**
 * @internal
 * @brief Closes the ends of the stop pipe of a cerver that is deleted.
 *
 * @param[in,out] cerver the cerver
 */
CERVER_HIDDEN void cerver_stop_pipe_close (Cerver *cerver);

/**
 * @internal
 * @brief Sleeps the microseconds or until the cerver is stopped, waiting on its stop pipe.
 *
 * @param[in] cerver the cerver
 * @param[in] microseconds the microseconds
 */
CERVER_HIDDEN void cerver_stop_wait (Cerver *cerver, i64 microseconds);

/**
 * @internal
 * @brief Resets the counters of the stats of a cerver that grow when its threshold time passed.
 *
 * @param[in,out] cerver the cerver
 */
CERVER_HIDDEN void cerver_stats_threshold_check (Cerver *cerver);

/**
 * @internal
 * @brief Counts a client that was registered: the total, the unique ones of the threshold time and the connected
 * ones, after cerver_stats_threshold_check ().
 *
 * @param[in,out] cerver the cerver
 */
CERVER_HIDDEN void cerver_stats_count_client (Cerver *cerver);

/**
 * @internal
 * @brief Ignores SIGPIPE when the cerver is configured to and the process has the default handler for it.
 *
 * @param[in] cerver the cerver
 */
CERVER_HIDDEN void cerver_start_ignore_sigpipe (const Cerver *cerver);

/**
 * @internal
 * @brief Allocates the info of a cerver, with the default alias.
 *
 * @return the new info, NULL if it could not be allocated
 */
CERVER_HIDDEN CerverInfo *cerver_info_new (void);

/**
 * @internal
 * @brief Releases the info of a cerver.
 *
 * @param[in] cerver_info the info, it can be NULL
 */
CERVER_HIDDEN void cerver_info_delete (CerverInfo *cerver_info);

/**
 * @internal
 * @brief Copies the name of the cerver into its info, truncated to CERVER_INFO_NAME_SIZE - 1 characters.
 *
 * @param[in,out] cerver the cerver, with its info
 * @param[in] name the name
 */
CERVER_HIDDEN void cerver_set_name (Cerver *cerver, const char *name);

/**
 * @internal
 * @brief Allocates the stats of a cerver, all in zero.
 *
 * @return the new stats, NULL if they could not be allocated
 */
CERVER_HIDDEN CerverStats *cerver_stats_new (void);

/**
 * @internal
 * @brief Releases the stats of a cerver.
 *
 * @param[in] cerver_stats the stats, they can be NULL
 */
CERVER_HIDDEN void cerver_stats_delete (CerverStats *cerver_stats);

/**
 * @internal
 * @brief Allocates the request stats of a cerver: one array of #CERVER_REQUEST_STATS_ENTRIES for each of the
 * #CERVER_REQUEST_PACKET_TYPES.
 *
 * @return the new stats, NULL if they could not be allocated
 */
CERVER_HIDDEN RequestStats (*cerver_request_stats_new (void))[CERVER_REQUEST_STATS_ENTRIES];

/**
 * @internal
 * @brief Starts the request handlers that are not direct.
 *
 * @param[in,out] cerver the cerver
 * @retval 0 every handler started
 * @retval 1 a handler failed to start
 */
CERVER_HIDDEN u8 cerver_request_handlers_start (Cerver *cerver);

/**
 * @internal
 * @brief Whether the current thread runs a request handler, see cerver_handlers_is_current ().
 *
 * @param[in] cerver the cerver
 * @return true when the thread runs one of them
 */
CERVER_HIDDEN bool cerver_request_handlers_is_current (const Cerver *cerver);

/**
 * @internal
 * @brief Waits for the threads of the request handlers, see cerver_handlers_wait ().
 *
 * @param[in,out] cerver the cerver
 * @param[in] limit the absolute time of the wait, in CLOCK_REALTIME
 * @return false when one of them did not end
 */
CERVER_HIDDEN bool cerver_request_handlers_wait (Cerver *cerver, const struct timespec *limit);

/**
 * @internal
 * @brief Stops every request handler.
 *
 * @param[in,out] cerver the cerver
 */
CERVER_HIDDEN void cerver_request_handlers_stop (Cerver *cerver);

/**
 * @internal
 * @brief Deletes every request handler and their arrays.
 *
 * @param[in,out] cerver the cerver
 */
CERVER_HIDDEN void cerver_request_handlers_delete (Cerver *cerver);

/**
 * @internal
 * @brief Whether the current thread runs an app, app error, custom, multiple or request handler, also a direct one.
 *
 * The thread of one with a queue is still joined by the next teardown, that can release the cerver.
 *
 * @param[in] cerver the cerver
 * @return true when the thread runs one of them
 */
CERVER_HIDDEN bool cerver_handlers_is_current (const Cerver *cerver);

/**
 * @internal
 * @brief Waits for the threads of the handlers of the packets, for #CERVER_DRAIN_GRACE_TIMEOUT seconds in total.
 *
 * @param[in,out] cerver the cerver, that stopped
 * @return false when one of them did not end: nothing that it can use can be released
 */
CERVER_HIDDEN bool cerver_handlers_wait (Cerver *cerver);

/**
 * @internal
 * @brief Stops the app, the app error, the custom, the multiple and the request handlers.
 *
 * @param[in,out] cerver the cerver
 * @return always 0
 */
CERVER_HIDDEN u8 cerver_handlers_destroy (Cerver *cerver);

/**
 * @internal
 * @brief Closes the sockets of all the listeners of the cerver that are open, and sets them to -1.
 *
 * @param[in,out] cerver the cerver
 */
CERVER_HIDDEN void cerver_close_socket (Cerver *cerver);

/**
 * @internal
 * @brief Finds a listener that was added; the main one is in the fields of the cerver.
 *
 * @param[in] cerver the cerver
 * @param[in] listener_id the id
 * @return the listener, NULL for #CERVER_LISTENER_MAIN or an unknown id
 */
CERVER_HIDDEN CerverListener *cerver_listener_with_id (
	const Cerver *cerver, const u32 listener_id
);

/**
 * @internal
 * @brief Finds the listener that was added that has a socket.
 *
 * @param[in] cerver the cerver
 * @param[in] sock_fd the socket
 * @return the listener, NULL if the socket is the one of the main listener or of a connection
 */
CERVER_HIDDEN CerverListener *cerver_listener_with_sock (
	const Cerver *cerver, const i32 sock_fd
);

/**
 * @internal
 * @brief Returns the socket of a listener, also of the main one.
 *
 * @param[in] cerver the cerver
 * @param[in] listener_id the id
 * @return the socket, -1 if it is not open or the id is unknown
 */
CERVER_HIDDEN i32 cerver_listener_get_sock (
	const Cerver *cerver, const u32 listener_id
);

/**
 * @internal
 * @brief Returns the address of a listener, also of the main one, with its real port after its bind.
 *
 * @param[in] cerver the cerver
 * @param[in] listener_id the id
 * @return the address, NULL for an unknown id
 */
CERVER_HIDDEN const struct sockaddr_storage *cerver_listener_get_address (
	const Cerver *cerver, const u32 listener_id
);

/**
 * @internal
 * @brief Counts a connection that a listener accepted, also the main one.
 *
 * @param[in,out] cerver the cerver
 * @param[in] listener_id the id
 */
CERVER_HIDDEN void cerver_listener_accepted_add (
	Cerver *cerver, const u32 listener_id
);

/**
 * @internal
 * @brief Reads the address that a socket is bound to, with the port that the kernel gave it.
 *
 * @param[in] sock the socket
 * @param[out] address the address, it does not change on error
 * @param[out] listening_port the port in the order of the host, set with __atomic
 * @retval 0 the address was read
 * @retval 1 getsockname () failed
 */
CERVER_HIDDEN unsigned int cerver_listener_read_address (
	const i32 sock, struct sockaddr_storage *address, u16 *listening_port
);

/**
 * @internal
 * @brief Creates and binds the socket of each listener that was added.
 *
 * @param[in,out] cerver the cerver, with its main socket already bound
 * @retval 0 every listener is bound
 * @retval 1 one failed, the ones that were open are not closed
 */
CERVER_HIDDEN unsigned int cerver_listeners_open (Cerver *cerver);

/**
 * @internal
 * @brief Listens in every listener, also the main one.
 *
 * @param[in,out] cerver the cerver, with its sockets already bound
 * @retval 0 every listener is listening
 * @retval 1 one failed, and all of them were closed
 */
CERVER_HIDDEN unsigned int cerver_listeners_listen (Cerver *cerver);

/**
 * @internal
 * @brief Listens in a socket of a cerver; the connections of a web one send each response at once, without waiting
 * for the ACK of the one before it.
 *
 * @param[in] cerver the cerver
 * @param[in] sock the socket, already bound
 * @retval 0 it listens
 * @retval -1 on error, with errno
 */
CERVER_HIDDEN int cerver_socket_listen (const Cerver *cerver, const i32 sock);

/**
 * @internal
 * @brief Shuts down the listeners that were added, to wake up the thread that waits for them.
 *
 * @param[in] cerver the cerver
 * @note It is async-signal-safe.
 */
CERVER_HIDDEN void cerver_listeners_shutdown (const Cerver *cerver);

/**
 * @internal
 * @brief Closes the sockets of the listeners that were added.
 *
 * @param[in,out] cerver the cerver
 */
CERVER_HIDDEN void cerver_listeners_close (Cerver *cerver);

/**
 * @internal
 * @brief Releases the listeners that were added, when the cerver is deleted.
 *
 * @param[in,out] cerver the cerver
 */
CERVER_HIDDEN void cerver_listeners_delete (Cerver *cerver);

/**
 * @internal
 * @brief Returns whether the listeners of the cerver use SO_REUSEPORT: it was asked for, or more than one event loop
 * listens in the same address.
 *
 * @param[in] cerver the cerver
 * @return true with SO_REUSEPORT
 */
CERVER_HIDDEN bool cerver_network_shares_port (const Cerver *cerver);

/**
 * @internal
 * @brief Creates another socket that listens in the address of a listener, for an event loop that is not the
 * first one: non blocking and with SO_REUSEPORT, like the socket of a cerver with more than one I/O thread.
 *
 * @param[in] cerver the cerver
 * @param[in] address the address of the listener, with the port that its own socket got
 * @return the socket, -1 on error
 */
CERVER_HIDDEN i32 cerver_network_listen_socket_create (
	const Cerver *cerver, const struct sockaddr_storage *address
);

/**
 * @internal
 * @brief The thread of the update method: calls it every tick until the cerver stops.
 *
 * @param[in] args the cerver
 * @return NULL
 */
CERVER_HIDDEN void *cerver_update (void *args);

/**
 * @internal
 * @brief The thread of the update interval method: calls it every interval until the cerver stops.
 *
 * @param[in] args the cerver
 * @return NULL
 */
CERVER_HIDDEN void *cerver_update_interval (void *args);

/**
 * @internal
 * @brief Allocates an empty report.
 *
 * @return the new report, NULL if it could not be allocated
 */
CERVER_HIDDEN CerverReport *cerver_report_new (void);

#ifdef __cplusplus
}
#endif

#endif
