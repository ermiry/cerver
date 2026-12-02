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

#include "cerver/http/http2/http2.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;

/** @internal @brief HTTP/2 in the ALPN of a connection with TLS (RFC 9113 section 3.2). */
#define HTTP2_ALPN_PROTOCOL						"h2"

/** @internal @brief What a cerver that serves HTTP/2 keeps: its settings and its stats. */
typedef struct Http2Server {

	/** @internal @brief The settings of its connections. */
	Http2Settings settings;
	/** @internal @brief Its stats, read and written with __atomic. */
	Http2Stats stats;

} Http2Server;

/**
 * @internal
 * @brief Releases what a cerver that serves HTTP/2 keeps.
 *
 * @param[in,out] http_cerver the HttpCerver; it stops serving HTTP/2
 */
CERVER_HIDDEN void http2_server_delete (struct _HttpCerver *http_cerver);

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
 * @brief Sends bytes of the response of HTTP/1.1 of a request through its stream: they are read as a response and
 * leave as the HEADERS and DATA frames of the stream, waiting for the window of its client until a deadline.
 *
 * @param[in,out] stream the stream of the request
 * @param[in] parts the bytes
 * @param[in] n_parts the number of parts
 * @param[in] deadline the deadline of the response
 * @param[out] sent the bytes that were taken, it can be NULL
 * @param[out] error the errno of a failure: EAGAIN when the deadline expired, ECONNRESET for a stream that was
 * reset or a connection that ended, EPROTO for bytes that are not a response; it can be NULL
 * @retval 0 every part was taken
 * @retval 1 on error
 */
CERVER_HIDDEN u8 http2_stream_send (
	Http2Stream *stream, const struct iovec *parts, const int n_parts,
	const struct timespec *deadline, size_t *sent, int *error
);

/**
 * @internal
 * @brief Sends a part of a file as bytes of the body of the response of a stream, like http2_stream_send ().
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
 * @brief Returns whether the client of a stream does not wait for its response anymore: it reset the stream, or
 * its connection ended.
 *
 * @param[in] stream the stream of a request; it can be NULL
 * @return true for a stream that was cancelled
 */
CERVER_HIDDEN bool http2_stream_is_cancelled (const Http2Stream *stream);

#ifdef __cplusplus
}
#endif

#endif
