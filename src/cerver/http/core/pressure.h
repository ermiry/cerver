/**
 * @file cerver/http/core/pressure.h
 * @internal
 * @brief The relief of a pool whose threads wait for clients that do not read, never exported by libcerver.so.
 */

#ifndef _CERVER_HTTP_CORE_PRESSURE_H_
#define _CERVER_HTTP_CORE_PRESSURE_H_

#include <stdbool.h>
#include <time.h>

#include "cerver/config.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @internal @brief A cerver relieves its pools unless it is told not to. */
#define HTTP_PRESSURE_DEFAULT_RELIEF				true

/** @internal @brief The bytes per second that a client confirms, at least, to keep its thread in a pool under pressure. */
#define HTTP_PRESSURE_MIN_RATE						8192

/** @internal @brief The milliseconds that a response waits before its client can be judged. */
#define HTTP_PRESSURE_GRACE							1000

/** @internal @brief The same, in a pool with twice as many jobs waiting as it has threads. */
#define HTTP_PRESSURE_GRACE_HEAVY					250

/** @internal @brief The milliseconds of each of the two windows where what a client confirmed lately is counted. */
#define HTTP_PRESSURE_WINDOW						2000

/** @internal @brief The milliseconds between two lines of the log about the relief of a cerver. */
#define HTTP_PRESSURE_LOG_INTERVAL					5000

/** @internal @brief The HTTP cervers of a process whose relief is told apart. */
#define HTTP_PRESSURE_CERVERS						32

/**
 * @internal
 * @brief Watches the waits of the thread that calls for the sends of a response, that share a deadline.
 *
 * While all the threads of its pool but one wait for clients that do not read and requests wait for a thread, the
 * responses whose clients confirm less than #HTTP_PRESSURE_MIN_RATE end as the ones whose deadline passed; with every
 * thread waiting, the slowest one does. A client address never keeps more than half of the threads waiting.
 *
 * @param[in] http_receive the request of the response
 * @param[in] deadline the deadline of its sends
 * @param[in] fresh the deadline was just created: the response, or the piece of its stream, starts
 */
CERVER_HIDDEN void http_pressure_watch (
	const HttpReceive *http_receive, const struct timespec *deadline, const bool fresh
);

/**
 * @internal
 * @brief Forgets what is kept of an HTTP cerver that is deleted.
 *
 * @param[in] http_cerver the HTTP cerver
 */
CERVER_HIDDEN void http_pressure_forget (const HttpCerver *http_cerver);

#ifdef __cplusplus
}
#endif

#endif
