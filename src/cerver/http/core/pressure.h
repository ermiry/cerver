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

/** @internal @brief The milliseconds of a part of a wait: a response is looked at once after each one. */
#define HTTP_PRESSURE_PART							250

/**
 * @internal
 * @brief The most milliseconds between two looks at a response for the second one to follow the first.
 *
 * It is looked at when a wait of it starts and after each part of one, once a part passed since its last look: two
 * looks in a row are less than two parts apart, and one part more is for the threads that are late.
 */
#define HTTP_PRESSURE_FOLLOWS						(HTTP_PRESSURE_PART * 3)

/** @internal @brief The milliseconds after its first wait in which the buffers of a client take a response by themselves. */
#define HTTP_PRESSURE_SETTLE						500

/** @internal @brief The milliseconds that a client that is counted again from there is watched before it is judged. */
#define HTTP_PRESSURE_OBSERVED						HTTP_PRESSURE_WINDOW

/** @internal @brief The responses that ended, or that were told to look at themselves, a moment ago that are remembered. */
#define HTTP_PRESSURE_RECENT						64

/**
 * @internal
 * @brief The most milliseconds that the distance of a client puts off when its response is judged.
 *
 * What a client takes is known a round trip later, and in the first one it is only given a few segments: before two of
 * them, a client that reads all the time looks as one that takes nothing. The time is of the first measure that the
 * response had of its connection, so a client can not make it longer as it waits.
 */
#define HTTP_PRESSURE_FAR_MOST						(HTTP_PRESSURE_SETTLE + HTTP_PRESSURE_OBSERVED)

/** @internal @brief The milliseconds between two lines of the log about the relief of a cerver. */
#define HTTP_PRESSURE_LOG_INTERVAL					5000

/** @internal @brief The relief of a cerver. */
typedef struct HttpPressure {

	/** @internal @brief The responses of the clients that do not read end when their pool has no threads; atomic. */
	bool relief;
	/** @internal @brief The bytes per second that a client takes, at least, to keep its thread; atomic. */
	u64 min_rate;
	/** @internal @brief The responses that ended; atomic, to be read without the mutex. */
	u64 cuts;
	/** @internal @brief The cuts since the last line of the log; atomic, only written with the mutex. */
	u64 unlogged;
	/** @internal @brief When that line was written, 0 without one, and the pool of the last cut; with the mutex. */
	u64 logged;
	char pool[THPOOL_NAME_SIZE];

} HttpPressure;

/** @internal @brief What a stream waits for, that its loop tells to its thread. */
typedef enum HttpPressureWindow {

	/** @internal @brief Its client has room, or it is not known yet. */
	HTTP_PRESSURE_WINDOW_OPEN				= 0,
	/** @internal @brief The window of its whole connection. */
	HTTP_PRESSURE_WINDOW_CONNECTION			= 1,
	/** @internal @brief Its own window: the other streams of its connection do not speak for it. */
	HTTP_PRESSURE_WINDOW_STREAM				= 2

} HttpPressureWindow;

/** @internal @brief Whose response a thread of a pool waits for: it does not change while the response is sent. */
typedef struct HttpPressureResponse {

	/** @internal @brief The connection of its request, only to tell it from the next one of its thread. */
	const void *owner;
	/** @internal @brief When it started, in milliseconds, see http_pressure_now (). */
	u64 began;

	/** @internal @brief Its cerver, and the pool of its thread. */
	struct _HttpCerver *http_cerver;
	Thpool *thpool;

	/** @internal @brief The socket of its client, -1 without one: it stays open while the thread waits. */
	int sock_fd;
	/** @internal @brief What its client took of its connection, for the ones without a socket; atomic, its loop adds to it. */
	const size_t *taken;
	/** @internal @brief The round trip to that client in microseconds, 0 until it is measured; atomic, its loop writes it. */
	const u64 *round_trip;

	/** @internal @brief Of a stream: the bytes of it that left, and its #HttpPressureWindow; both atomic. NULL without one. */
	const size_t *stream_taken;
	const unsigned int *stream_window;

} HttpPressureResponse;

/** @internal @brief The milliseconds of the clock of the pressure. */
CERVER_PRIVATE u64 http_pressure_now (void);

/**
 * @internal
 * @brief Starts a wait of the thread that calls for the client of its response.
 *
 * The waits of the same response are one for its client: what it took since the first one counts, also while the
 * thread wrote, but not the time that the handler took between two of them when nothing of it was left to send.
 * What it takes is what its kernel confirmed of its whole connection, with all its streams; in HTTP/3, what all of
 * them gave to theirs, that has room again when the client confirms. A stream whose own window was closed by its
 * client is counted by itself.
 *
 * @param[in] response the response
 * @return true when it ends already, as in http_pressure_ends ()
 */
CERVER_PRIVATE bool http_pressure_enter (const HttpPressureResponse *response);

/**
 * @internal
 * @brief The thread that calls wrote more of its response when nothing of it was left in the cerver: the time since its
 * last wait is of its handler, and not of its client. What its kernel or its stream still had can be more than what its
 * client read, never more than what they hold.
 */
CERVER_PRIVATE void http_pressure_drained (void);

/**
 * @internal
 * @brief Tells whether the response of the thread that calls has to end now, so its pool has a thread. It is called after
 * each #HTTP_PRESSURE_PART of its wait.
 *
 * While all the threads of a pool but one wait for their clients and a request keeps waiting for a thread, one
 * response at a time ends: the one whose client takes the least, when that is less than the minimum of its cerver. A
 * client that takes more keeps its thread. A thread that finds another response worse than its own tells it, and it
 * looks at itself.
 *
 * @return true when it ends, and then it was counted
 */
CERVER_PRIVATE bool http_pressure_ends (void);

/** @internal @brief Ends the wait of the thread that calls, before it goes on. */
CERVER_PRIVATE void http_pressure_leave (void);

/**
 * @internal
 * @brief Writes the line of the log about the responses of a cerver that ended, once in a while. The threads that wait do
 * not: one that starts a response does, with nothing that the other ones need.
 */
CERVER_PRIVATE void http_pressure_log (struct _HttpCerver *http_cerver);

#ifdef __cplusplus
}
#endif

#endif
