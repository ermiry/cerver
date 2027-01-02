/**
 * @file http/core/pressure.h
 * @internal
 * @brief The relief of a pool whose threads wait for clients that do not read, never exported by libcerver.so.
 */

#ifndef _CERVER_HTTP_CORE_PRESSURE_H_
#define _CERVER_HTTP_CORE_PRESSURE_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/threads/thpool.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;

/** @internal @brief A cerver relieves its pools unless it is told not to. */
#define HTTP_PRESSURE_DEFAULT_RELIEF				true

/** @internal @brief The bytes per second that a client takes, at least, to keep its thread in a pool under pressure. */
#define HTTP_PRESSURE_MIN_RATE						8192

/** @internal @brief The milliseconds that a response waits before its client can be judged. */
#define HTTP_PRESSURE_GRACE							1000

/** @internal @brief The same, in a pool with twice as many jobs waiting as it has threads. */
#define HTTP_PRESSURE_GRACE_HEAVY					250

/** @internal @brief The milliseconds of each of the two windows where what a client took lately is counted. */
#define HTTP_PRESSURE_WINDOW						2000

/** @internal @brief The milliseconds between two looks of a thread that waits at its pool. */
#define HTTP_PRESSURE_INTERVAL						125

/** @internal @brief The milliseconds between two lines of the log about the relief of a cerver. */
#define HTTP_PRESSURE_LOG_INTERVAL					5000

/** @internal @brief The relief of a cerver; all of it but its setting is used with the mutex of the ones that wait. */
typedef struct HttpPressure {

	/** @internal @brief The responses of the clients that do not read end when their pool has no threads; atomic. */
	bool relief;
	/** @internal @brief The responses that ended; atomic, to be read without the mutex. */
	u64 cuts;
	/** @internal @brief When the last line of the log was written, 0 without one, and the cuts since it. */
	u64 logged;
	u64 unlogged;

} HttpPressure;

/**
 * @internal
 * @brief A thread of a pool that waits for the client of its response, while it waits.
 *
 * It is of the thread that waits. The other ones of its pool read it to compare their clients, with a mutex; the thread
 * that waits is the only one that ends its response.
 */
typedef struct HttpPressureWait {

	/** @internal @brief The next one of the ones that wait, of every pool. */
	struct HttpPressureWait *next;

	/** @internal @brief The cerver of its response, and the pool of its thread. */
	struct _HttpCerver *http_cerver;
	Thpool *thpool;

	/** @internal @brief The ip of its client, NULL without one: it is of the connection, that stays while it waits. */
	const char *ip;

	/** @internal @brief What its client took of its connection so far; atomic, its loop adds to it. */
	const size_t *taken;
	size_t last;

	/** @internal @brief When it started, in milliseconds, and the bytes that its client took since then. */
	u64 started;
	u64 confirmed;

	/** @internal @brief The same in the last window of time, and the bytes of the one before it. */
	u64 window_started;
	u64 window_confirmed;
	u64 previous_confirmed;
	bool has_previous;

} HttpPressureWait;

/**
 * @internal
 * @brief Counts a thread of a pool among the ones that wait, before it does.
 *
 * @param[out] wait the wait, that stays until http_pressure_leave ()
 * @param[in,out] http_cerver the cerver of the response
 * @param[in,out] thpool the pool of the thread
 * @param[in] ip the ip of the client, NULL without one
 * @param[in] taken the bytes that the client took of its connection, that only grow
 */
CERVER_PRIVATE void http_pressure_enter (
	HttpPressureWait *wait, struct _HttpCerver *http_cerver, Thpool *thpool, const char *ip, const size_t *taken
);

/**
 * @internal
 * @brief Tells whether the response of a thread that waits has to end now, so its pool has a thread.
 *
 * While all the threads of a pool but one wait for their clients and requests wait for a thread, the responses whose
 * clients take less than #HTTP_PRESSURE_MIN_RATE end; with every thread waiting one more does: the slowest of an address
 * whose clients keep more than half of the ones that wait, or the slowest of all.
 *
 * @param[in,out] wait the wait of the thread that calls
 * @return true when it ends, and then it was counted
 */
CERVER_PRIVATE bool http_pressure_ends (HttpPressureWait *wait);

/** @internal @brief The thread does not wait anymore. */
CERVER_PRIVATE void http_pressure_leave (HttpPressureWait *wait);

#ifdef __cplusplus
}
#endif

#endif
