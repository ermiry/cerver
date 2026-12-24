/**
 * @file cerver/http/clients/internal.h
 * @internal
 * @brief What the files of the client of HTTP requests share: the client, its requests, its responses, its pool and
 * its connections.
 */

#ifndef _CERVER_HTTP_CLIENTS_INTERNAL_H_
#define _CERVER_HTTP_CLIENTS_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/network/socket.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/url.h"

#include "cerver/tls/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @internal @brief The bytes of the authority of a destination: its host, its brackets, ':' and its port. */
#define HTTP_REQUEST_CLIENT_AUTHORITY_SIZE			(HTTP_URL_HOST_SIZE + 8)

/** @internal @brief The bytes that a connection reads at once. */
#define HTTP_REQUEST_CLIENT_BUFFER_SIZE				(1 << 14)

/** @internal @brief The protocols that a client offers with TLS, the preferred first. */
#define HTTP_REQUEST_CLIENT_ALPN					"h2,http/1.1"

/** @internal @brief The protocol of ALPN of HTTP/2. */
#define HTTP_REQUEST_CLIENT_ALPN_HTTP2				"h2"

/** @internal @brief The protocols that a client that never speaks HTTP/2 offers with TLS. */
#define HTTP_REQUEST_CLIENT_ALPN_HTTP1				"http/1.1"

/** @internal @brief A request. */
struct HttpRequestClientRequest {

	/** @internal @brief Its method. */
	HttpRequestMethod method;
	/** @internal @brief Its url, and its parts. */
	char *url;
	/** @internal @brief The parts of its url. */
	HttpUrl parsed;

	/** @internal @brief Its headers. */
	HttpHeaders headers;

	/** @internal @brief Its body, and its bytes. */
	u8 *body;
	/** @internal @brief The bytes of its body. */
	size_t body_length;

};

/** @internal @brief A header of a response, its name and its value ended with '\0'. */
typedef struct HttpRequestClientField {

	/** @internal @brief Its name. */
	char *name;
	/** @internal @brief Its value. */
	char *value;

} HttpRequestClientField;

/** @internal @brief A response. */
struct HttpRequestClientResponse {

	/** @internal @brief Its status. */
	unsigned int status;
	/** @internal @brief Its protocol. */
	HttpRequestClientProtocol protocol;

	/** @internal @brief Its headers. */
	HttpRequestClientField *fields;
	/** @internal @brief The headers that it has. */
	unsigned int n_fields;
	/** @internal @brief The headers that #fields has room for. */
	unsigned int fields_capacity;

	/** @internal @brief Its body, with a '\0' after its bytes. */
	char *body;
	/** @internal @brief The bytes of its body. */
	size_t body_length;
	/** @internal @brief The bytes that #body has. */
	size_t body_capacity;
	/** @internal @brief The largest body. */
	size_t max_body_size;

	/** @internal @brief The url of its request. */
	char *url;

	/** @internal @brief The server keeps the connection after it (HTTP/1.1). */
	bool keep_alive;
	/** @internal @brief Its whole body arrived. */
	bool complete;
	/** @internal @brief Why it is not complete. */
	HttpRequestClientError error;

};

/** @internal @brief The state of HTTP/2 of a connection of a client. */
typedef struct HttpRequestClientHttp2Session {

	/** @internal @brief The frames that the connection reads. */
	Http2FrameParser parser;
	/** @internal @brief The fields of the responses. */
	Http2HpackDecoder *decoder;
	/** @internal @brief The fields of the requests. */
	Http2HpackEncoder *encoder;

	/** @internal @brief The id of the next stream of the client: the odd ones. */
	u32 next_stream_id;

	/** @internal @brief What the server said in its settings. */
	u32 peer_max_frame_size;
	/** @internal @brief The window of each new stream of the server. */
	u32 peer_initial_window_size;
	/** @internal @brief The streams that the server takes at once. */
	u32 peer_max_concurrent_streams;

	/** @internal @brief The bytes that the client can send in the connection. */
	i64 send_window;
	/** @internal @brief The bytes that the client takes before an update of the connection. */
	i64 receive_window;

	/** @internal @brief The header block that is being received, and its stream. */
	u8 *block;
	/** @internal @brief The bytes of #block. */
	size_t block_size;
	/** @internal @brief The bytes that #block has. */
	size_t block_used;
	/** @internal @brief The block ends its stream. */
	bool block_end_stream;

	/** @internal @brief The server sent a GOAWAY: the connection takes no more streams. */
	bool goaway;

	/** @internal @brief The connection has an error and it ends. */
	bool failed;

} HttpRequestClientHttp2Session;

/** @internal @brief A connection of a client to a destination. */
typedef struct HttpRequestClientConnection {

	/** @internal @brief The destination: its scheme, its host and its port, as a key of the pool. */
	char destination[HTTP_REQUEST_CLIENT_AUTHORITY_SIZE + HTTP_URL_HOST_SIZE];

	/** @internal @brief Its socket, with its TLS. */
	Socket *socket;

	/** @internal @brief The protocol that it speaks. */
	HttpRequestClientProtocol protocol;

	/** @internal @brief Its state of HTTP/2, NULL for HTTP/1.1. */
	HttpRequestClientHttp2Session *http2;

	/** @internal @brief The bytes that it read after its last response. */
	u8 *buffer;
	/** @internal @brief The bytes of #buffer that wait to be read. */
	size_t buffered;

	/** @internal @brief When it went back to the pool, to close it after its idle time. */
	struct timespec idle_since;

	/** @internal @brief The next connection of the pool. */
	struct HttpRequestClientConnection *next;

} HttpRequestClientConnection;

/** @internal @brief A client. */
struct HttpRequestClient {

	/** @internal @brief The milliseconds of a connect () and of its TLS. */
	unsigned int connect_timeout;
	/** @internal @brief The milliseconds of a whole request. */
	unsigned int request_timeout;
	/** @internal @brief The redirects that it follows. */
	unsigned int redirects;
	/** @internal @brief The largest body of a response. */
	size_t max_body_size;
	/** @internal @brief How it uses HTTP/2. */
	HttpRequestClientHttp2 http2;

	/** @internal @brief The idle connections that its pool keeps for each destination. */
	unsigned int pool_size;
	/** @internal @brief The milliseconds of an idle connection. */
	unsigned int idle_timeout;

	/** @internal @brief Its TLS, created with its first https:// request when it has no settings. */
	ClientTls *tls;

	/** @internal @brief Protects the pool and #tls. */
	pthread_mutex_t mutex;

	/** @internal @brief The idle connections of the pool. */
	HttpRequestClientConnection *idle;

	/** @internal @brief Takes as complete a response that ends with a connection of TLS without a close_notify. */
	bool unclean_close;

};

/**
 * @internal
 * @brief The protocols that a client offers with TLS, by how it uses HTTP/2.
 *
 * @param[in] client the client
 * @return #HTTP_REQUEST_CLIENT_ALPN, or #HTTP_REQUEST_CLIENT_ALPN_HTTP1 for a client that never speaks HTTP/2
 */
CERVER_HIDDEN const char *http_request_client_alpn (const HttpRequestClient *client);

/**
 * @internal
 * @brief Takes an idle connection of the pool to the destination of a url, or opens a new one.
 *
 * @param[in,out] client the client
 * @param[in] url the url
 * @param[in] deadline the deadline of the request
 * @param[out] error why there is no connection
 * @return the connection; NULL on error
 */
CERVER_HIDDEN HttpRequestClientConnection *http_request_client_connection_get (
	HttpRequestClient *client, const HttpUrl *url, const struct timespec *deadline, HttpRequestClientError *error
);

/**
 * @internal
 * @brief Gives a connection back to the pool after a response that left it usable, or closes it.
 *
 * @param[in,out] client the client
 * @param[in] connection the connection
 * @param[in] usable it can take another request
 */
CERVER_HIDDEN void http_request_client_connection_put (
	HttpRequestClient *client, HttpRequestClientConnection *connection, const bool usable
);

/**
 * @internal
 * @brief Closes the idle connections of the pool: all of them, or only the ones over their idle time.
 *
 * @param[in,out] client the client
 * @param[in] all every idle connection
 */
CERVER_HIDDEN void http_request_client_pool_clear (HttpRequestClient *client, const bool all);

/**
 * @internal
 * @brief Sends a request over HTTP/1.1 and reads its response.
 *
 * @param[in] client the client
 * @param[in,out] connection the connection
 * @param[in] request the request
 * @param[in,out] response the response
 * @param[in] deadline the deadline of the request
 * @return true when the connection can take another request
 */
CERVER_HIDDEN bool http_request_client_exchange (
	const HttpRequestClient *client, HttpRequestClientConnection *connection,
	const HttpRequestClientRequest *request, HttpRequestClientResponse *response,
	const struct timespec *deadline
);

/**
 * @internal
 * @brief Starts HTTP/2 in a connection: its preface and its settings.
 *
 * @param[in,out] connection the connection
 * @param[in] deadline the deadline of the request
 * @retval 0 it speaks HTTP/2
 * @retval 1 the preface could not be sent, or without memory
 */
CERVER_HIDDEN u8 http_request_client_http2_start (
	HttpRequestClientConnection *connection, const struct timespec *deadline
);

/**
 * @internal
 * @brief Ends the state of HTTP/2 of a connection.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http_request_client_http2_end (HttpRequestClientConnection *connection);

/**
 * @internal
 * @brief Reads the frames that came to an idle connection of HTTP/2 without waiting: its settings and its pings
 * are answered, its GOAWAY or its end close it.
 *
 * @param[in,out] connection the connection
 * @param[in] deadline the deadline of the answers
 * @return true when the connection can take another request
 */
CERVER_HIDDEN bool http_request_client_http2_idle_read (
	HttpRequestClientConnection *connection, const struct timespec *deadline
);

/**
 * @internal
 * @brief Sends a request in a new stream of HTTP/2 and reads its response.
 *
 * @param[in] client the client
 * @param[in,out] connection the connection
 * @param[in] request the request
 * @param[in,out] response the response
 * @param[in] deadline the deadline of the request
 * @return true when the connection can take another request
 */
CERVER_HIDDEN bool http_request_client_http2_exchange (
	const HttpRequestClient *client, HttpRequestClientConnection *connection,
	const HttpRequestClientRequest *request, HttpRequestClientResponse *response,
	const struct timespec *deadline
);

/**
 * @internal
 * @brief Adds bytes to the body of a response, up to its limit.
 *
 * @param[in,out] response the response
 * @param[in] bytes the bytes
 * @param[in] length the number of bytes
 * @retval 0 they were added
 * @retval 1 the body is over its limit, or without memory: the error of the response says which
 */
CERVER_HIDDEN u8 http_request_client_response_append (
	HttpRequestClientResponse *response, const u8 *bytes, const size_t length
);

/**
 * @internal
 * @brief Adds a header to a response; the ones of an interim response are not kept.
 *
 * @param[in,out] response the response
 * @param[in] name its name
 * @param[in] name_length the bytes of its name
 * @param[in] value its value
 * @param[in] value_length the bytes of its value
 * @retval 0 it was added
 * @retval 1 without memory
 */
CERVER_HIDDEN u8 http_request_client_response_add_field (
	HttpRequestClientResponse *response,
	const char *name, const size_t name_length, const char *value, const size_t value_length
);

/**
 * @internal
 * @brief Removes the headers of a response, for the ones of the final one after an interim one.
 *
 * @param[in,out] response the response
 */
CERVER_HIDDEN void http_request_client_response_clear_fields (HttpRequestClientResponse *response);

/**
 * @internal
 * @brief Checks that the socket of a connection has nothing to read: a read of TLS that does not wait can return
 * before the end of what came.
 *
 * @param[in] connection the connection
 * @return true when the socket has no bytes and the server did not close it
 */
CERVER_HIDDEN bool http_request_client_connection_is_quiet (const HttpRequestClientConnection *connection);

/**
 * @internal
 * @brief Waits for the socket of a connection until a deadline.
 *
 * @param[in] connection the connection
 * @param[in] events POLLIN or POLLOUT
 * @param[in] deadline the deadline
 * @return true when the socket is ready (or its TLS has bytes), false at the deadline
 */
CERVER_HIDDEN bool http_request_client_connection_wait (
	const HttpRequestClientConnection *connection, const short events, const struct timespec *deadline
);

/**
 * @internal
 * @brief Sends all the bytes to a connection before a deadline.
 *
 * @param[in] connection the connection
 * @param[in] bytes the bytes
 * @param[in] length the number of bytes
 * @param[in] deadline the deadline
 * @retval 0 they were sent
 * @retval 1 the connection failed, or the deadline passed
 */
CERVER_HIDDEN u8 http_request_client_connection_send (
	const HttpRequestClientConnection *connection, const void *bytes, const size_t length,
	const struct timespec *deadline
);

/**
 * @internal
 * @brief Reads the bytes of a connection, waiting until a deadline.
 *
 * @param[in] connection the connection
 * @param[out] buffer the bytes
 * @param[in] size the bytes of the buffer
 * @param[in] deadline the deadline
 * @param[out] error why nothing was read: HTTP_REQUEST_CLIENT_ERROR_RECEIVE or HTTP_REQUEST_CLIENT_ERROR_TIMEOUT
 * @param[out] ended whether nothing was read because the server ended the connection, and not because it failed;
 * it can be NULL
 * @return the bytes that were read, 0 on error
 */
CERVER_HIDDEN size_t http_request_client_connection_read (
	const HttpRequestClientConnection *connection, void *buffer, const size_t size,
	const struct timespec *deadline, HttpRequestClientError *error, bool *ended
);

/**
 * @internal
 * @brief Returns whether a connection with TLS was ended by its server without a close_notify.
 *
 * @param[in] connection the connection
 * @return true when what the server sent can have been cut, always false without TLS
 */
CERVER_HIDDEN bool http_request_client_connection_is_truncated (const HttpRequestClientConnection *connection);

#ifdef __cplusplus
}
#endif

#endif
