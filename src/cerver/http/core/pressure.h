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

/** @internal @brief A cerver only relieves its pools when it is told to. */
#define HTTP_PRESSURE_DEFAULT_RELIEF				false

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

/** @internal @brief The most milliseconds of silence that a client can have paid for. */
#define HTTP_PRESSURE_PAID_MOST						120000

/** @internal @brief The bytes of the responses of a connection with streams whose time is taken at once, as they leave. */
#define HTTP_PRESSURE_SENT_LEAST					16384

/** @internal @brief The places that are kept of a stream, and the bytes of it between two of them, at least. */
#define HTTP_PRESSURE_PLACES						32
#define HTTP_PRESSURE_PLACES_EACH					131072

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

/**
 * @internal
 * @brief What is known of all the responses of a connection that carries streams: what its client took of them, and until
 * when it paid for its silence.
 */
typedef struct HttpPressureCarrier {

	/** @internal @brief The bytes of the bodies that left all its streams; atomic, its loop adds to it. */
	u64 left;
	/** @internal @brief The ones of them whose time was taken, and until when they paid, as they left; the second one is atomic. */
	u64 timed;
	u64 left_paid;

	/** @internal @brief In HTTP/3: the bytes that its client confirmed of all its streams, and the ones that it did not yet; both atomic. */
	u64 arrived;
	u64 here;

	/** @internal @brief What already paid of what its client took, until when, and the last look at it; with the mutex. */
	u64 taken;
	u64 paid;
	u64 looked;

} HttpPressureCarrier;

/**
 * @internal
 * @brief The places of the last bytes of a stream between the ones of its connection: how much had left all the streams,
 * and how much of it was of this one, after some of its sends.
 *
 * The bytes leave a connection in the order in which they were sent, so what arrived of a stream is known from what
 * arrived of its connection, whatever the others sent between its bytes or after them. Its loop writes them while the
 * thread that waits reads them: of each one, how much had left all of them is written first and read last, so a place that
 * changes in the middle tells less than what arrived, never more.
 */
typedef struct HttpPressurePlaces {

	u64 all[HTTP_PRESSURE_PLACES];
	u64 own[HTTP_PRESSURE_PLACES];
	unsigned int last;

} HttpPressurePlaces;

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

	/** @internal @brief The bytes of the response that left the cerver, or its stream; atomic. */
	const size_t *sent;
	/** @internal @brief The ones of them that are of the responses before it in its connection. */
	size_t before;
	/** @internal @brief Of a stream, what is known of the connection that carries it; NULL without one. */
	HttpPressureCarrier *carrier;
	/** @internal @brief In HTTP/2, what waits in the output of that connection, atomic, and the places of the stream, atomic and NULL before its first bytes. */
	const size_t *carrier_queued;
	HttpPressurePlaces *const *places;
	/** @internal @brief In HTTP/3, the bytes of the stream that its client confirmed; atomic. */
	const u64 *arrived;

	/** @internal @brief Of a stream: the bytes of it that left, and its #HttpPressureWindow; both atomic. NULL without one. */
	const size_t *stream_taken;
	const unsigned int *stream_window;

} HttpPressureResponse;

/**
 * @internal
 * @brief Some bytes of the body of a response left its stream: they pay for the silence of its client from now on.
 *
 * Only the loop of the connection calls it.
 *
 * @param[in] places the ones of the stream, NULL when its client tells what arrived of each stream
 * @param[in] own the bytes of the body that left the stream so far, with these ones
 */
CERVER_HIDDEN void http_pressure_sent (
	const struct _HttpCerver *http_cerver, HttpPressureCarrier *carrier, HttpPressurePlaces *places,
	const u64 own, const u64 bytes
);

/**
 * @internal
 * @brief The bytes that the peer of a socket confirmed so far.
 *
 * @param[out] full whether it says now that it has no room for a segment more, unchanged when its kernel does not tell
 * @param[out] round_trip the one to the peer, in microseconds
 * @return false when the kernel does not tell them
 */
CERVER_PRIVATE bool http_pressure_acked (const int sock_fd, u64 *acked, bool *full, u64 *round_trip);

/** @internal @brief The bytes that a client has to take in some milliseconds, at the least speed of its cerver. */
CERVER_PRIVATE u64 http_pressure_least (const struct _HttpCerver *http_cerver, const u64 milliseconds);

/** @internal @brief Whether a pool has requests that wait and no thread that is free to take them. */
CERVER_PRIVATE bool http_pressure_needs_thread (Thpool *thpool);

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
