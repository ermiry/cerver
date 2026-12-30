/**
 * @file http/http2/internal.h
 * @internal
 * @brief What only cerver knows of HTTP/2: the settings and the stats of a cerver that serves it, how a connection
 * becomes one of HTTP/2, and how the response of a request leaves through its stream.
 *
 * This header is not installed, the ones of include/ only have the types and their API.
 */

#ifndef _CERVER_HTTP_HTTP2_INTERNAL_H_
#define _CERVER_HTTP_HTTP2_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <sys/types.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/handler/handler.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/http2.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Connection;
struct _HttpCerver;
struct EventLoop;
struct Http2Actions;
struct Http2Connection;

/** @internal @brief HTTP/2 in the ALPN of a connection with TLS (RFC 9113 section 3.2). */
#define HTTP2_ALPN_PROTOCOL						"h2"

// the largest payload of the frames of a response, also for a client that takes larger ones: the other streams wait
// for the whole frame of the one that has its turn
#define HTTP2_DATA_MAX_SIZE						(1 << 16)

/** @internal @brief What a cerver that serves HTTP/2 keeps: its settings and its stats. */
typedef struct Http2Server {

	/** @internal @brief The settings of its connections. */
	Http2Settings settings;
	/** @internal @brief Its stats, read and written with __atomic. */
	Http2Stats stats;

	/**
	 * @internal @brief The connections with a thread of their own that still take streams, or that have requests
	 * that the thpool did not get; read and written with __atomic.
	 */
	unsigned int n_busy;

	/**
	 * @internal @brief The cerver does not wait for its connections anymore: they send only their last GOAWAY, and
	 * the requests that wait are refused; read and written with __atomic.
	 */
	bool rejecting;

	/**
	 * @internal @brief The milliseconds that a connection of an event loop waits at most for a client that still
	 * receives the end of its last response.
	 */
	u32 tail_limit;

} Http2Server;

/**
 * @internal
 * @brief Releases what a cerver that serves HTTP/2 keeps.
 *
 * @param[in,out] http_cerver the HttpCerver; it stops serving HTTP/2
 */
CERVER_HIDDEN void http2_server_delete (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Waits, in a cerver that is stopping, until its connections of HTTP/2 take no more streams and the thpool
 * has every request that they took: a thpool that is being drained does not take them anymore.
 *
 * @param[in,out] http_cerver the HttpCerver; it can be NULL or not serve HTTP/2
 * @param[in] reject true refuses the requests that wait, and sends only the last GOAWAY
 * @param[in] deadline the milliseconds of event_clock_milliseconds () when the drain ends,
 * #EVENT_LOOP_GROUP_NO_DEADLINE waits until the connections are done
 * @return true when no connection takes streams anymore
 */
CERVER_HIDDEN bool http2_server_quiesce (
	struct _HttpCerver *http_cerver, const bool reject, const u64 deadline
);

/** @internal @brief A stream of a connection of HTTP/2, with the request that it carries. */
typedef struct Http2Stream Http2Stream;

/** @internal @brief What the first bytes of a connection without TLS say of its protocol. */
typedef enum Http2PrefaceResult {

	/** @internal @brief The bytes are not the ones of the preface: the connection is of HTTP/1.x. */
	HTTP2_PREFACE_OTHER		= 0,
	/** @internal @brief The whole preface is there. */
	HTTP2_PREFACE_FOUND		= 1,
	/** @internal @brief The bytes are the start of the preface: more are needed. */
	HTTP2_PREFACE_PARTIAL	= 2

} Http2PrefaceResult;

/**
 * @internal
 * @brief Compares the first bytes of a connection with the preface of a client of HTTP/2.
 *
 * @param[in] bytes the first bytes that the connection received
 * @param[in] length the number of bytes
 * @return whether they are the preface, its start, or something else
 */
CERVER_HIDDEN Http2PrefaceResult http2_preface_check (const char *bytes, const size_t length);

/**
 * @internal
 * @brief Looks at the first bytes of a connection without reading them, and waits for the rest of a preface that
 * came in pieces.
 *
 * @param[in] sock_fd the fd of a connection without TLS
 * @param[in] timeout the milliseconds that the first bytes, or the rest of the preface, are waited for
 * @return true when the connection starts with the preface of HTTP/2; false for anything else, also a connection
 * that sent nothing yet or that ended
 */
CERVER_HIDDEN bool http2_preface_peek (const int sock_fd, const unsigned int timeout);

/**
 * @internal
 * @brief Gives a connection to a thread of its own that speaks HTTP/2 in it until it ends: the thread reads its
 * frames, and the request of each stream runs in the thpool of the cerver.
 *
 * @param[in,out] cr the receive of the connection, after its handshake of TLS and before anything of it was read
 * (the preface of its client comes first); the thread owns it from now on and deletes it, with its connection,
 * when it ends
 * @return true when the thread started; false leaves the receive and its connection to the caller
 */
CERVER_HIDDEN bool http2_connection_start (CerverReceive *cr);

/**
 * @internal
 * @brief An event loop takes a connection that speaks HTTP/2: its frames are read and written by the loop, and the
 * request of each stream runs in the pool of its cerver.
 *
 * @param[in,out] loop the loop, the caller is its thread; the socket is not in its poller
 * @param[in,out] peer the connection, that the loop drops when it ends
 * @param[in] bytes what was read of it, from the preface of its client; NULL without them
 * @param[in] length the number of bytes
 * @return true when the loop took it, it can have ended already; false without memory, the caller still has it
 * @since 2.1b-32
 */
CERVER_HIDDEN bool http2_loop_adopt (
	struct EventLoop *loop, struct _Connection *peer, const char *bytes, const size_t length
);

/**
 * @internal
 * @brief Handles what the poller of the loop reported of a connection of HTTP/2.
 *
 * @param[in,out] connection the connection, that can end
 * @param[in] ready EVENT_READY_* flags
 * @since 2.1b-32
 */
CERVER_HIDDEN void http2_loop_ready (struct Http2Connection *connection, const unsigned int ready);

/**
 * @internal
 * @brief Handles the soonest of the times of a connection of HTTP/2.
 *
 * @param[in,out] connection the connection, that can end
 * @since 2.1b-32
 */
CERVER_HIDDEN void http2_loop_timeout (struct Http2Connection *connection);

/**
 * @internal
 * @brief Tells the connections of HTTP/2 of a loop that stops to end after the requests that they have; the ones
 * that no thread has are refused when the loop rejects them. It can be called in each step.
 *
 * @param[in,out] loop the loop
 * @since 2.1b-32
 */
CERVER_HIDDEN void http2_loop_stop (struct EventLoop *loop);

/**
 * @internal
 * @brief Tells the connections of HTTP/2 of a loop whose cerver is leaving (cerver_set_stop_delay ()) to end after
 * the requests that they have, with their GOAWAY; the loop still accepts connections.
 *
 * @param[in,out] loop the loop
 * @since 2.3
 */
CERVER_HIDDEN void http2_loop_leave (struct EventLoop *loop);

/**
 * @internal
 * @brief Ends the connection of HTTP/2 that has been idle the longest, to give its place to a new one.
 *
 * @param[in,out] loop the loop
 * @return true when there was one
 * @since 2.1b-32
 */
CERVER_HIDDEN bool http2_loop_evict (struct EventLoop *loop);

/**
 * @internal
 * @brief Releases the connections of HTTP/2 of a loop that is released, no thread uses them.
 *
 * @param[in,out] loop the loop
 * @since 2.1b-32
 */
CERVER_HIDDEN void http2_loop_delete (struct EventLoop *loop);

/**
 * @internal
 * @brief The head of a response as a stream sends it: its status and its fields, the ones that the response
 * sends and no others (the ones of a connection of HTTP/1.1 are left out when they are encoded).
 *
 * @since 2.1b-31
 */
typedef struct Http2ResponseHead {

	/** @internal @brief The status of the response; one below 200 is an interim response. */
	unsigned int status;
	/** @internal @brief The fields of the head, it can be NULL for a head that only has its status. */
	const HttpHeaders *fields;

} Http2ResponseHead;

/**
 * @internal
 * @brief How the response of a stream reaches its client and how its request is read: everything of a stream
 * that touches the socket of its connection is behind these methods, one table for each model of a cerver.
 *
 * The methods that send are called by the thread that handles the request, between begin and end; they return 0
 * or the errno of what stopped the response (ECONNRESET for a stream that was reset or a connection that ended,
 * EAGAIN when the deadline of the response expired, ENOMEM), and what they are given is only theirs during the
 * call.
 *
 * @since 2.1b-31
 */
typedef struct Http2Transport {

	/**
	 * @internal
	 * @brief Sends the head of a response; an interim one can be sent several times before the final one.
	 */
	int (*send_head) (Http2Stream *stream, const Http2ResponseHead *head, const bool end_stream);
	/** @internal @brief Sends bytes of the body of the response, waiting for the window of its client. */
	int (*send_data) (Http2Stream *stream, const void *data, const size_t length, const bool end_stream);
	/** @internal @brief Sends the trailers of the response, that end its stream. */
	int (*send_trailers) (Http2Stream *stream, const HttpHeaders *trailers);
	/**
	 * @internal
	 * @brief Sends a part of a file as bytes of the body: from an offset that it moves, or from where the file
	 * is with a NULL one. It sets the bytes that left, and returns 0 with less of them for a file that ended.
	 */
	int (*send_file) (Http2Stream *stream, const int file, off_t *offset, const size_t length, size_t *sent);
	/**
	 * @internal
	 * @brief The handler of the request read bytes of its body: their window goes back to the client. Called
	 * without the mutex of the connection.
	 */
	void (*consumed) (Http2Stream *stream, const size_t bytes);
	/** @internal @brief Resets the stream with an error of HTTP/2. */
	void (*reset) (Http2Stream *stream, const u32 error);
	/** @internal @brief Starts the sends of a response that leave together, until a deadline. */
	void (*begin) (Http2Stream *stream, const struct timespec *deadline);
	/** @internal @brief Ends the sends that begin started: what waited leaves. Returns 0 or an errno. */
	int (*end) (Http2Stream *stream);

	/** @internal @brief Sends a frame of the connection; returns 0 on success, like status and acknowledge. */
	u8 (*frame) (struct Http2Connection *connection, const Http2Frame *frame, const u8 *payload);
	/** @internal @brief Gives back to its client the windows of the streams that are due. */
	void (*windows) (struct Http2Connection *connection);
	/** @internal @brief Sends a response without fields nor data, that ends its stream. */
	u8 (*status) (struct Http2Connection *connection, const u32 stream_id, const unsigned int status);
	/**
	 * @internal
	 * @brief Sets the size of the table of the encoder that the client asked for, and acknowledges its settings.
	 */
	u8 (*acknowledge) (struct Http2Connection *connection, const struct Http2Actions *actions);
	/** @internal @brief The request of a stream is complete: a thread has to handle it. */
	void (*dispatch) (struct Http2Connection *connection, Http2Stream *stream);
	/** @internal @brief The handler of a request ended; its response can be incomplete, then its stream is reset. */
	void (*finished) (Http2Stream *stream, const bool complete);

} Http2Transport;

/**
 * @internal
 * @brief Sends the head of the response of a request through its stream, and the bytes of its body that are
 * already there with it.
 *
 * @param[in,out] stream the stream of the request
 * @param[in] head the head of the response
 * @param[in] parts the bytes of the body, it can be NULL
 * @param[in] n_parts the number of parts
 * @param[in] end_stream the response is complete with this: nothing of it follows
 * @param[in] deadline the deadline of the response
 * @param[out] sent the bytes of the body that were taken, it can be NULL
 * @param[out] error the errno of a failure: EAGAIN when the deadline expired, ECONNRESET for a stream that was
 * reset or a connection that ended, EPROTO for a body longer than the length that its head said; it can be NULL
 * @retval 0 the head and every part were taken
 * @retval 1 on error
 * @since 2.1b-31
 */
CERVER_HIDDEN u8 http2_stream_send_head (
	Http2Stream *stream, const Http2ResponseHead *head,
	const struct iovec *parts, const int n_parts, const bool end_stream,
	const struct timespec *deadline, size_t *sent, int *error
);

/**
 * @internal
 * @brief Sends bytes of the body of the response of a request through its stream, as its DATA frames, waiting
 * for the window of its client until a deadline. The bytes that complete the length that the head of the
 * response said end the stream.
 *
 * @param[in,out] stream the stream of the request
 * @param[in] parts the bytes
 * @param[in] n_parts the number of parts
 * @param[in] deadline the deadline of the response
 * @param[out] sent the bytes that were taken, it can be NULL
 * @param[out] error the errno of a failure, like in http2_stream_send_head (); it can be NULL
 * @retval 0 every part was taken
 * @retval 1 on error
 * @since 2.1b-31
 */
CERVER_HIDDEN u8 http2_stream_send_data (
	Http2Stream *stream, const struct iovec *parts, const int n_parts,
	const struct timespec *deadline, size_t *sent, int *error
);

/**
 * @internal
 * @brief Sends the trailers of the response of a request through its stream: a header block that ends it.
 *
 * @param[in,out] stream the stream of the request
 * @param[in] trailers the trailers
 * @param[in] deadline the deadline of the response
 * @param[out] error the errno of a failure, like in http2_stream_send_head (); it can be NULL
 * @retval 0 the trailers were taken
 * @retval 1 on error
 * @since 2.1b-31
 */
CERVER_HIDDEN u8 http2_stream_send_trailers (
	Http2Stream *stream, const HttpHeaders *trailers,
	const struct timespec *deadline, int *error
);

/**
 * @internal
 * @brief Sends a part of a file as bytes of the body of the response of a stream, like http2_stream_send_data ().
 *
 * @param[in,out] stream the stream of the request
 * @param[in] file_fd the fd of the file
 * @param[in,out] offset where the part starts, moved past what was sent; NULL reads the file from where it is
 * @param[in] count the bytes of the part
 * @param[in] deadline the deadline of the response
 * @param[out] sent the bytes that were sent, it can be NULL
 * @param[out] error the errno of a failure, 0 for a file that ended before its part; it can be NULL
 * @retval 0 the whole part was sent
 * @retval 1 on error, or the file ended before
 */
CERVER_HIDDEN u8 http2_stream_send_file (
	Http2Stream *stream, const int file_fd, off_t *offset, const size_t count,
	const struct timespec *deadline, size_t *sent, int *error
);

/**
 * @internal
 * @brief Reads bytes of the body of the request of a stream whose handler reads it by pieces, waiting for them.
 * What is read goes back to the window of the stream, so its client can send more.
 *
 * @param[in,out] stream the stream of the request
 * @param[out] buffer where the bytes are copied
 * @param[in] size the bytes that the buffer takes
 * @param[in] deadline until when the bytes are waited for, NULL waits without a limit
 * @param[out] trailers set when the body ended (the result is 0) to the trailers of the request, that live as
 * long as the stream, or to NULL without them; it can be NULL
 * @return the bytes that were read, 0 when the body ended, -1 on error with errno: ETIMEDOUT, ECONNRESET for a
 * stream that was reset or a connection that ended, EFBIG for a body over the limit of its endpoint, EBADMSG for
 * one that does not match its content-length
 * @since 2.1b-31
 */
CERVER_HIDDEN ssize_t http2_stream_body_read (
	Http2Stream *stream, void *buffer, const size_t size,
	const struct timespec *deadline, const HttpHeaders **trailers
);

/**
 * @internal
 * @brief Returns whether the client of a stream does not wait for its response anymore: it reset the stream, or
 * its connection ended.
 *
 * @param[in] stream the stream of a request; it can be NULL
 * @return true for a stream that was cancelled
 */
CERVER_HIDDEN bool http2_stream_is_cancelled (const Http2Stream *stream);

/**
 * @internal
 * @brief Ends the stream of a deferred request that nobody completed in time, in the thread that waits for it: with a
 * 503, or with a reset when another thread already writes its response.
 *
 * @param[in,out] stream the stream
 * @param[in] answers its response was not started
 * @return true when its client was answered
 * @since 2.2
 */
CERVER_HIDDEN bool http2_stream_abandoned (Http2Stream *stream, const bool answers);

#ifdef __cplusplus
}
#endif

#endif
