/**
 * @file cerver/core/end.h
 * @brief How a cerver stops and how it is torn down.
 */

#ifndef _CERVER_CORE_END_H_
#define _CERVER_CORE_END_H_

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup core_end End
 * @ingroup core
 * @brief Stopping a cerver, draining its connections and releasing it.
 * @{
 */

/**
 * @brief Stops accepting new connections and wakes up cerver_start () and the threads of the cerver that sleep.
 *
 * It can be called more than once and from another thread; an accept () interrupted by a signal without SA_RESTART,
 * or a poll () interrupted by any signal, also stops the cerver. The connections in progress are drained by cerver_teardown ().
 *
 * @param[in,out] cerver the cerver, it can be NULL
 * @note It is async-signal-safe: it only uses atomics, shutdown () and a write () in the stop pipe of the cerver.
 * @note For the internal methods of cerver: an application calls cerver_shutdown ().
 */
CERVER_PRIVATE void cerver_stop_request (Cerver *cerver);

/**
 * @brief Stops accepting new connections and wakes up cerver_start ().
 *
 * It can be called after the cerver was stopped by a signal; the connections in progress are drained by
 * cerver_teardown ().
 *
 * @param[in,out] cerver the cerver
 * @retval 0 the cerver was stopped
 * @retval 1 the cerver is NULL
 * @note It is async-signal-safe, like cerver_stop_request (): it does not log, cerver_start () logs the stop with
 * CERVER_DEBUG in its own thread.
 * @note With CERVER_HANDLER_TYPE_POLL the direct handlers run in the thread of cerver_start (), so it returns when
 * the one that is running does: one that sends to a client that does not read ends its send with its own limit
 * (cerver_set_poll_send_timeout_milliseconds (), cerver_set_send_timeout ()), or with the drain timeout after the stop
 * (cerver_set_drain_timeout ()) when it is less.
 */
CERVER_EXPORT u8 cerver_shutdown (Cerver *cerver);

/**
 * @brief Sleeps the seconds or until the cerver is stopped.
 *
 * @param[in] cerver the cerver
 * @param[in] seconds the seconds
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void cerver_sleep (Cerver *cerver, u32 seconds);

/**
 * @brief Sleeps the microseconds or until the cerver is stopped, to limit the ticks per second of an update.
 *
 * @param[in] cerver the cerver
 * @param[in] microseconds the microseconds
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void cerver_sleep_microseconds (Cerver *cerver, i64 microseconds);

/**
 * @brief Tears down a cerver: stops it, drains its connections with the drain policy and timeout, ends its admin
 * cerver and releases it.
 *
 * It triggers CERVER_EVENT_TEARDOWN first, and waits for the threads of the events before the cerver is released.
 *
 * The clients get a CERVER_PACKET_TYPE_TEARDOWN before the drain, and the admins after it. All of the clients have one
 * second to take it, and all of the admins another one: one that does not read, or that has another packet in progress
 * for longer, can end without it.
 *
 * The handlers of the admins end before anything is released: they are waited for up to #CERVER_DRAIN_GRACE_TIMEOUT
 * seconds after the timeout of the poll of the admins. When one of them does not end, or the connections were not
 * drained, the memory of the cerver is not released. It is so when one of those handlers calls it: it stops the cerver
 * with cerver_shutdown () instead, and another thread tears it down.
 *
 * The memory is not released either when a handler of the packets calls it (an app, app error, custom, multiple or
 * request one), because the cerver is used when that handler returns: it also uses cerver_shutdown () instead.
 *
 * A game cerver also waits, without a timeout, for the threads of its lobbies and for the lobbies that are ending in
 * any thread: cerver_set_drain_timeout () does not limit it. So the handler of a lobby returns when
 * lobby_is_running () is false, and its update and the end of its game type always return. Those can not call it, nor
 * the actions that run with the lock of the game cerver (game_cerver_lock ()): they use cerver_shutdown (). When the
 * end of every game starts another one, it does not return.
 *
 * When a handler made that call, the memory is released by another call to cerver_teardown (), from another thread and
 * after the first one: it waits for the handler, up to #CERVER_DRAIN_GRACE_TIMEOUT seconds, and releases nothing when it
 * did not return. When a wait ended before a handler or a connection did, the return does not tell it: the cerver is not
 * torn down again, and its memory and the threads that ended later are kept until the process ends.
 *
 * When two threads call it, only one tears the cerver down. The other one waits for it, and tears it down when the first
 * one did not release it: so the memory is released when a handler and the main thread call it. A thread that the
 * cerver waits for (one of its handlers, connections, events or updates) does not wait: it returns 0 at once, and the
 * cerver is still being torn down.
 *
 * It waits first for cerver_start () to return in its thread, up to the drain timeout and #CERVER_DRAIN_GRACE_TIMEOUT
 * more seconds, or without a limit when the drain timeout is 0. When it did not return, neither the memory nor the port
 * are released. The drain starts after that wait, with its own time: when both use all of theirs, the call takes twice
 * the drain timeout and the grace, and what the admins take. A thread that did not enter cerver_start () yet is not
 * seen: who created it waits until it did. The thread of cerver_start () can call it, from a signal handler or an
 * event: the cerver stops, and another call releases its memory and its port once cerver_start () returned.
 *
 * When a thread that the drain waits for calls it (one of an event loop, of a thpool or of a connection, in one of their
 * handlers), the drain can not finish. That call has a limit also when the drain timeout is 0: then it waits for
 * #CERVER_DRAIN_GRACE_TIMEOUT seconds, and the grace. The port of a cerver with event loops stays open after it, and the
 * next call closes it: nothing else does.
 *
 * A thread of the application is not known by the cerver: one that has a request without its response, taken with
 * cerver_http_pool_take () or deferred, completes it before this call, or sets a drain timeout. With a drain timeout of
 * 0 the drain waits for that response without a limit, also when another thread is already tearing down the cerver.
 *
 * An event with its own thread can not call it in any cerver, because it waits for that thread.
 *
 * @param[in] cerver the cerver, nobody uses it after the call when it returns 0, except the handler that called it, until
 * it returns, and the next call that releases what that handler kept. Who calls it from two threads makes sure that the
 * cerver was not released yet when the second one enters
 * @retval 0 the cerver was torn down, or another thread is doing it
 * @retval 1 the cerver is NULL, or it is a game cerver and the thread has its lock, or runs one of its lobbies or the
 * end of one: nothing changed, and it can be called again by another thread or without the lock
 * @warning If some connections did not finish before the drain timeout, the memory of the cerver is not
 * released, so they never use it after a free.
 */
CERVER_EXPORT u8 cerver_teardown (Cerver *cerver);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
