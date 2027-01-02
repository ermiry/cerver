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

/** @internal @brief A cerver only relieves its pools when it is told to. */
#define HTTP_PRESSURE_DEFAULT_RELIEF				false

/** @internal @brief The bytes per second that a client confirms, at least, to keep its thread in a pool under pressure. */
#define HTTP_PRESSURE_MIN_RATE						8192

/** @internal @brief The milliseconds that a response waits before its client can be judged. */
#define HTTP_PRESSURE_GRACE							1000

/** @internal @brief The same, in a pool with twice as many jobs waiting as it has threads. */
#define HTTP_PRESSURE_GRACE_HEAVY					250

/**
 * @internal
 * @brief The most milliseconds that the distance of a client puts off when its response is judged.
 *
 * What a client takes is known a round trip later, and in the first one it is only given a few segments: before two
 * of them, a client that reads all the time looks as one that takes nothing. The time is of the first measure of its
 * connection, so a client can not make it longer as it waits. One that closes its window is watched for this long
 * anyway: one that tells a false distance and confirms nothing gains no more than that.
 */
#define HTTP_PRESSURE_FAR_MOST						(HTTP_PRESSURE_SETTLE + HTTP_PRESSURE_OBSERVED)

/**
 * @internal
 * @brief The milliseconds that an idle connection that its thread gave back to the queue of its pool waits, at
 * least, to count as a request that waits for a thread: the time between two looks at a response.
 *
 * With a thread free, each of them waits for the few milliseconds that the thread gives to each one before it,
 * and never that long: only the ones that no thread can take get that old, and then one of them can have a request.
 */
#define HTTP_PRESSURE_RETURNED						HTTP_PRESSURE_PART

/** @internal @brief The milliseconds more for each of them in the queue: what a free thread waits for each one. */
#define HTTP_PRESSURE_RETURNED_EACH					4

/** @internal @brief The most that one of them waits to count, however many they are: more than that is a real wait. */
#define HTTP_PRESSURE_RETURNED_MOST					HTTP_PRESSURE_GRACE

/** @internal @brief The milliseconds after its first wait in which the kernel of a client takes a response by itself. */
#define HTTP_PRESSURE_SETTLE						500

/** @internal @brief The milliseconds that a client that is counted again from there is watched before it is judged. */
#define HTTP_PRESSURE_OBSERVED						HTTP_PRESSURE_WINDOW

/** @internal @brief The milliseconds of each of the two windows where what a client confirmed lately is counted. */
#define HTTP_PRESSURE_WINDOW						2000

/**
 * @internal
 * @brief The bytes that a client takes to pay for one second of silence after them, at least.
 *
 * A client that takes its response faster than this, on the average, is not ended for being silent, however large the
 * steps are in which it says what it took. It is never less than #HTTP_PRESSURE_PAID_TIMES the least speed of its
 * cerver: to be silent is never the cheapest way to keep a thread.
 */
#define HTTP_PRESSURE_PAID_RATE						65536

/** @internal @brief The times that a second of silence costs what the least speed asks for in one. */
#define HTTP_PRESSURE_PAID_TIMES					8

/**
 * @internal
 * @brief The most milliseconds of silence that a client can have paid for: the deadline of its sends ends it before
 * with the send timeout of the default. The largest window of a client that is known, of 10 MiB, takes 80 seconds at
 * 128 KiB per second.
 */
#define HTTP_PRESSURE_PAID_MOST						120000

/** @internal @brief The bytes of the responses of a connection of HTTP/2 whose time is taken at once, as they leave. */
#define HTTP_PRESSURE_SENT_LEAST					16384

/** @internal @brief The places that are kept of a stream, and the bytes of it between two of them, at least. */
#define HTTP_PRESSURE_PLACES						32
#define HTTP_PRESSURE_PLACES_EACH					131072

/** @internal @brief The milliseconds of a part of a wait: a response is looked at once in each one, after the first. */
#define HTTP_PRESSURE_PART							250

/**
 * @internal
 * @brief The most milliseconds between two looks at a response for the second one to follow the first.
 *
 * A response that waits is asked about when a wait of it starts and after each part of one, and it is looked at
 * the first time that a part passed since its last look: two looks in a row are less than two parts apart, and one
 * part more is for the threads that are late.
 */
#define HTTP_PRESSURE_FOLLOWS						(HTTP_PRESSURE_PART * 3)

/** @internal @brief The responses that ended a moment ago that are remembered, of all the pools. */
#define HTTP_PRESSURE_RECENT						64

/** @internal @brief The milliseconds between two lines of the log about the relief of a cerver. */
#define HTTP_PRESSURE_LOG_INTERVAL					5000

/** @internal @brief The HTTP cervers that a line of the log is written for at a time. */
#define HTTP_PRESSURE_LOG_LINES						4

/** @internal @brief The HTTP cervers of a process whose relief is told apart. */
#define HTTP_PRESSURE_CERVERS						32

/**
 * @internal
 * @brief Watches the waits of the thread that calls for the sends of a response, that share a deadline.
 *
 * While all the threads of its pool but one wait for their clients and a request keeps waiting for a thread, one
 * response at a time ends as one whose deadline passed: the one whose client takes the least, when that is less than
 * the minimum of its cerver. A client that takes more keeps its thread. What a client takes is what its kernel
 * confirmed since the first wait of the response, also while the thread sent.
 *
 * @param[in] http_receive the request of the response
 * @param[in] deadline the deadline of its sends
 * @param[in] timeout the milliseconds of that deadline when it was set
 * @param[in] starts the response starts: the pieces of a stream are one response
 */
CERVER_HIDDEN void http_pressure_watch (
	const HttpReceive *http_receive, const struct timespec *deadline, const u32 timeout, const bool starts
);

/**
 * @internal
 * @brief The places of the last bytes of a stream between the ones of its connection: how much had left all the
 * streams, and how much of it was of this one, after some of its sends.
 *
 * The bytes leave a connection in the order in which they were sent, so what arrived of a stream is known from what
 * arrived of its connection, whatever the others sent between its bytes or after them.
 */
typedef struct HttpPressurePlaces {

	u64 all[HTTP_PRESSURE_PLACES];
	u64 own[HTTP_PRESSURE_PLACES];
	unsigned int last;

} HttpPressurePlaces;

/**
 * @internal
 * @brief Before each part of a wait of the thread of a stream for something that is not its socket: the window of
 * its client, its turn, or room in what its event loop sends.
 *
 * The wait is counted with the ones of the pool of the thread, and it ends as any of them. What its client takes is
 * what its kernel confirmed of its whole connection: a stream that waits behind the other ones of a client that reads
 * them is not one of a client that does not read. A stream whose own window was closed by its client is counted by
 * itself, with the bytes of its response that left: the other streams of its connection do not speak for it.
 *
 * @param[in] http_receive the request of the stream
 * @param[in] own the window of the stream has no room: its client is what it waits for
 * @param[in] closed the window of the stream or the one of its connection has no room
 * @param[in] sent the bytes of the response that left the stream so far
 * @param[in] kept the bytes that left the streams of its connection and that its socket did not take yet
 * @param[in] places the ones of the stream, as #http_pressure_sent left them
 * @return true to end the wait as one whose deadline passed
 */
CERVER_HIDDEN bool http_pressure_stream_wait (
	const HttpReceive *http_receive, const bool own, const bool closed, const u64 sent, const u64 kept,
	const HttpPressurePlaces *places
);

struct Http2Connection;

/**
 * @internal
 * @brief Some bytes of the body of a response of a connection of HTTP/2 left its stream.
 *
 * @param[in] places the ones of the stream, only used by what sends it
 * @param[in] own the bytes of the response that left the stream so far, with these ones
 */
CERVER_HIDDEN void http_pressure_sent (
	const HttpCerver *http_cerver, struct Http2Connection *connection, HttpPressurePlaces *places,
	const u64 own, const u64 bytes
);

/** @internal @brief After the wait that #http_pressure_stream_wait was asked about, however it ended. */
CERVER_HIDDEN void http_pressure_stream_leave (void);

/**
 * @internal
 * @brief A thread of a pool waits for the socket that another thread writes, or stopped waiting for it: its wait is
 * counted with the ones of its pool, and it never ends by it.
 *
 * @param[in] http_receive the request whose response waits
 * @param[in] blocked the wait starts
 */
CERVER_HIDDEN void http_pressure_blocked (const HttpReceive *http_receive, const bool blocked);

/**
 * @internal
 * @brief Asks the kernel what the peer of a socket confirmed since it was connected.
 *
 * @param[in] sock_fd the socket
 * @param[out] acked the bytes that its peer confirmed, of everything that the connection sent; only set when known
 * @param[out] closed its peer says now that it has no room for a segment more; false in a kernel that does not tell it
 * @return false when the kernel does not tell the bytes that were confirmed
 */
CERVER_HIDDEN bool http_pressure_acked (const int sock_fd, u64 *acked, bool *closed);

/**
 * @internal
 * @brief Whether the response of a request is the one that its thread ended to relieve its pool.
 *
 * @param[in] http_receive the request
 * @return true when its response ended for it
 */
CERVER_HIDDEN bool http_pressure_was_cut (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Whether the thread that calls is one of the pool of a request, and another request waits for a thread of
 * that pool: ending the response that this thread sends gives it one.
 *
 * The pool is the one that the relief counts for the request, that can be the one of its endpoint, and the requests
 * that wait are counted as the relief does. It takes the mutex of the pool, and never the one of the relief.
 *
 * @param[in] http_receive the request
 * @return false in a thread that is not of that pool, and when no request waits there
 */
CERVER_HIDDEN bool http_pressure_needs_thread (const HttpReceive *http_receive);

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
