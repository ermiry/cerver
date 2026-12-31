/**
 * @file cerver/http/clients/client.h
 * @brief The HTTP client of cerver: requests of HTTP/1.1 and of HTTP/2 that the event loops send, inside and outside a cerver.
 */

#ifndef _CERVER_HTTP_CLIENTS_CLIENT_H_
#define _CERVER_HTTP_CLIENTS_CLIENT_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/events.h"

#include "cerver/http/core/context.h"
#include "cerver/http/core/http.h"
#include "cerver/http/requests/method.h"

#include "cerver/tls/tls.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_clients Client
 * @ingroup http
 * @brief A client of HTTP/1.1 and HTTP/2 that the event loops drive: its requests wait in no thread.
 *
 * A client of a cerver (cerver_http_client_create ()) sends its requests through the event loops of that cerver:
 * a request that a handler of a loop sends is sent by that same loop, and its handler runs there. A client alone
 * (with a NULL cerver) has its own event loop and its own thread, for the programs that are not a cerver.
 *
 * A request is created, gets its headers and its body, and is sent once: with a handler that takes its response
 * (cerver_http_client_request_send ()), or by a thread that waits for it (cerver_http_client_request_perform ()).
 * The connections are kept for the next requests of the same destination, in each loop.
 *
 * It speaks HTTP/1.1 and HTTP/2, many requests at once in each connection: the one that each server chooses in
 * `https://`, and in `http://` HTTP/2 only when it was told that its servers take it (cerver_http_client_set_http2 ()).
 *
 * A response can be taken as it arrives (cerver_http_client_request_set_body_handler ()) and a body can be sent as it
 * is made (cerver_http_client_request_set_body_stream ()): the memory of a request does not grow with them. A request
 * that is being sent is paused and cancelled from any thread that has a reference to it
 * (cerver_http_client_request_reference ()).
 *
 * The requests of `https://` go over TLS (cerver_http_client_set_tls ()): the certificate of each server is always
 * verified, its chain and the name or the address of the host of the url, and nothing turns that off.
 * @{
 */

/** @brief The milliseconds that a connection has to connect, by default. */
#define CERVER_HTTP_CLIENT_DEFAULT_CONNECT_TIMEOUT			5000

/** @brief The milliseconds that a request has until its response is complete, by default. */
#define CERVER_HTTP_CLIENT_DEFAULT_REQUEST_TIMEOUT			30000

/** @brief The milliseconds that a connection is kept without a request, by default. */
#define CERVER_HTTP_CLIENT_DEFAULT_IDLE_TIMEOUT				30000

/** @brief The connections that each event loop keeps for each destination, by default. */
#define CERVER_HTTP_CLIENT_DEFAULT_MAX_IDLE_CONNECTIONS		8

/** @brief The bytes that the body of a response has at most, by default. */
#define CERVER_HTTP_CLIENT_DEFAULT_MAX_RESPONSE_SIZE		(1 << 24)

/** @brief The port of a url without one. */
#define CERVER_HTTP_CLIENT_DEFAULT_PORT						80

/** @brief The scheme of the urls that the client takes in clear text. */
#define CERVER_HTTP_CLIENT_SCHEME							"http://"

/** @brief The port of a url of #CERVER_HTTP_CLIENT_SECURE_SCHEME without one. */
#define CERVER_HTTP_CLIENT_DEFAULT_SECURE_PORT				443

/** @brief The scheme of the urls that the client takes over TLS. */
#define CERVER_HTTP_CLIENT_SECURE_SCHEME					"https://"

/**
 * @brief The X-macro table of the errors of a request of a client: the number, the name, the string and the
 * description of each one.
 */
#define CERVER_HTTP_CLIENT_ERROR_MAP(XX)																			\
	XX(0,	NONE,			None,			The response is complete)												\
	XX(1,	RESOLVE,		Resolve,		The address of the host was not found)									\
	XX(2,	CONNECT,		Connect,		The connection to the host failed)										\
	XX(3,	SEND,			Send,			The request could not be sent)											\
	XX(4,	RECEIVE,		Receive,		The connection ended or failed before the response was complete)		\
	XX(5,	RESPONSE,		Response,		The response is not valid HTTP)											\
	XX(6,	SIZE,			Size,			The response is bigger than the limit of the client)					\
	XX(7,	TIMEOUT,		Timeout,		The response was not complete in time)									\
	XX(8,	STOPPED,		Stopped,		The event loop of the request ended before its response)				\
	XX(9,	MEMORY,			Memory,			The memory for the response could not be allocated)						\
	XX(10,	LIMIT,			Limit,			The destination has no connection nor place to wait for one)			\
	XX(11,	REFUSED,		Refused,		The server did not process the request)									\
	XX(12,	TLS,			TLS,			The handshake or the session of TLS failed)								\
	XX(13,	CERTIFICATE,	Certificate,	The certificate of the server did not verify)							\
	XX(14,	CANCELLED,		Cancelled,		The request was cancelled)												\
	XX(15,	REDIRECTS,		Redirects,		The request was redirected more times than the limit of the client)		\
	XX(16,	ENCODING,		Encoding,		The compressed body of the response is not valid)

/**
 * @brief The error of a request of a client, one `CERVER_HTTP_CLIENT_ERROR_<name>` for each row of
 * #CERVER_HTTP_CLIENT_ERROR_MAP.
 *
 * @since 3.0b-13
 */
typedef enum CerverHttpClientError {

	#define XX(num, name, string, description) CERVER_HTTP_CLIENT_ERROR_##name = num,
	CERVER_HTTP_CLIENT_ERROR_MAP (XX)
	#undef XX

	/** @brief The number of errors, the first value that is not valid. */
	CERVER_HTTP_CLIENT_ERROR_MAX

} CerverHttpClientError;

/**
 * @brief Returns the string of an error.
 *
 * @param[in] error the error
 * @return the string of its row in #CERVER_HTTP_CLIENT_ERROR_MAP, or the one of CERVER_HTTP_CLIENT_ERROR_NONE for
 * a value out of the table; a static string that must not be freed
 * @since 3.0b-13
 */
CERVER_EXPORT const char *cerver_http_client_error_to_string (
	const CerverHttpClientError error
);

/**
 * @brief Returns the description of an error.
 *
 * @param[in] error the error
 * @return the description of its row in #CERVER_HTTP_CLIENT_ERROR_MAP, or the one of
 * CERVER_HTTP_CLIENT_ERROR_NONE for a value out of the table; a static string that must not be freed
 * @since 3.0b-13
 */
CERVER_EXPORT const char *cerver_http_client_error_description (
	const CerverHttpClientError error
);

/**
 * @brief The X-macro table of how a client uses HTTP/2: the number, the name, the string and the description of
 * each way.
 *
 * @since 3.0b-26
 */
#define CERVER_HTTP_CLIENT_HTTP2_MAP(XX)																			\
	XX(0,	NEVER,				Never,				HTTP/1.1 only)													\
	XX(1,	PRIOR_KNOWLEDGE,	Prior Knowledge,	HTTP/2 without asking because its servers take it)				\
	XX(2,	NEGOTIATE,			Negotiate,			HTTP/2 when a server of https chooses it and HTTP/1.1 otherwise)

/**
 * @brief How a client uses HTTP/2, one `CERVER_HTTP_CLIENT_HTTP2_<name>` for each row of
 * #CERVER_HTTP_CLIENT_HTTP2_MAP.
 *
 * @since 3.0b-26
 */
typedef enum CerverHttpClientHttp2 {

	#define XX(num, name, string, description) CERVER_HTTP_CLIENT_HTTP2_##name = num,
	CERVER_HTTP_CLIENT_HTTP2_MAP (XX)
	#undef XX

	/** @brief The number of ways, the first value that is not valid. */
	CERVER_HTTP_CLIENT_HTTP2_MAX

} CerverHttpClientHttp2;

/**
 * @brief The X-macro table of the protocols of a response: the number, the name and the string of each one.
 *
 * @since 3.0b-26
 */
#define CERVER_HTTP_CLIENT_PROTOCOL_MAP(XX)			\
	XX(0,	HTTP1,	HTTP/1.1)						\
	XX(1,	HTTP2,	HTTP/2)

/**
 * @brief The protocol of a response, one `CERVER_HTTP_CLIENT_PROTOCOL_<name>` for each row of
 * #CERVER_HTTP_CLIENT_PROTOCOL_MAP.
 *
 * @since 3.0b-26
 */
typedef enum CerverHttpClientProtocol {

	#define XX(num, name, string) CERVER_HTTP_CLIENT_PROTOCOL_##name = num,
	CERVER_HTTP_CLIENT_PROTOCOL_MAP (XX)
	#undef XX

} CerverHttpClientProtocol;

/**
 * @brief Returns the string of a protocol.
 *
 * @param[in] protocol the protocol
 * @return the string of its row in #CERVER_HTTP_CLIENT_PROTOCOL_MAP, or the one of
 * CERVER_HTTP_CLIENT_PROTOCOL_HTTP1 for a value out of the table; a static string that must not be freed
 * @since 3.0b-26
 */
CERVER_EXPORT const char *cerver_http_client_protocol_to_string (
	const CerverHttpClientProtocol protocol
);

/**
 * @brief The X-macro table of what a write in the body of a request did: the number, the name, the string and the
 * description of each result.
 *
 * @since 3.0b-41
 */
#define CERVER_HTTP_CLIENT_WRITE_MAP(XX)																			\
	XX(0,	DONE,	Done,	The bytes were taken)																	\
	XX(1,	FULL,	Full,	Too many bytes wait and none was taken: write them again when they were sent)			\
	XX(2,	FAILED,	Failed,	The request takes no more bytes)

/**
 * @brief What a write in the body of a request did, one `CERVER_HTTP_CLIENT_WRITE_<name>` for each row of
 * #CERVER_HTTP_CLIENT_WRITE_MAP.
 *
 * @since 3.0b-41
 */
typedef enum CerverHttpClientWrite {

	#define XX(num, name, string, description) CERVER_HTTP_CLIENT_WRITE_##name = num,
	CERVER_HTTP_CLIENT_WRITE_MAP (XX)
	#undef XX

} CerverHttpClientWrite;

/**
 * @brief Returns the string of the result of a write.
 *
 * @param[in] result the result
 * @return the string of its row in #CERVER_HTTP_CLIENT_WRITE_MAP, or the one of CERVER_HTTP_CLIENT_WRITE_FAILED for a
 * value out of the table; a static string that must not be freed
 * @since 3.0b-41
 */
CERVER_EXPORT const char *cerver_http_client_write_to_string (
	const CerverHttpClientWrite result
);

/** @brief An HTTP client; its fields are internal. */
typedef struct _CerverHttpClient CerverHttpClient;

/** @brief A request of an HTTP client; its fields are internal. */
typedef struct _CerverHttpClientRequest CerverHttpClientRequest;

/** @brief The response of a request of an HTTP client; its fields are internal. */
typedef struct _CerverHttpClientResponse CerverHttpClientResponse;

/**
 * @brief Takes the response of a request that was sent with cerver_http_client_request_send ().
 *
 * It is called once for each request, also for one that failed (cerver_http_client_response_error ()). The
 * response is valid only during the call.
 *
 * @param[in] response the response
 * @param[in] data what was passed with the request
 * @warning It runs in the thread of an event loop: it must not wait. It can send other requests.
 */
typedef void (*CerverHttpClientHandler) (
	const CerverHttpClientResponse *response, void *data
);

/**
 * @brief Takes the head of the response of a request, before its body: its status and its headers can be read.
 *
 * It is called once, also for a response without a body, and never for an informational one (1xx); not at all when
 * the request ends before its head arrives.
 *
 * @param[in] response the response, valid only during the call; it has no body yet
 * @param[in] data what was passed with the request
 * @return true to go on; false cancels the request, whose handler is called with CERVER_HTTP_CLIENT_ERROR_CANCELLED
 * @warning It runs in the thread of an event loop: it must not wait.
 * @since 3.0b-41
 */
typedef bool (*CerverHttpClientHead) (
	const CerverHttpClientResponse *response, void *data
);

/**
 * @brief Takes a piece of the body of the response of a request, without its transfer coding, as it arrives.
 *
 * @param[in] response the response: its status and its headers can be read, and it has no body
 * @param[in] piece the bytes, valid only during the call; they do not end with a null byte
 * @param[in] length how many, never 0
 * @param[in] data what was passed with the request
 * @return true to go on; false cancels the request, whose handler is called with CERVER_HTTP_CLIENT_ERROR_CANCELLED
 * @note The pieces of a response that fails later were already given: only its handler says that it is complete.
 * @warning It runs in the thread of an event loop: it must not wait. When its bytes can not be used that fast, it
 * pauses the request (cerver_http_client_request_pause ()).
 * @since 3.0b-41
 */
typedef bool (*CerverHttpClientBody) (
	const CerverHttpClientResponse *response, const void *piece, const size_t length, void *data
);

/**
 * @defgroup http_clients_client Clients
 * @ingroup http_clients
 * @brief A client, its event loops and its settings.
 * @{
 */

/**
 * @brief Creates a client.
 *
 * @param[in] http_cerver the HTTP cerver whose event loops send its requests; NULL for a client alone, that
 * creates its own event loop and its thread (with the backend of io_uring where it is available)
 * @return the client, NULL on error
 * @note The client of a cerver sends requests only while its cerver runs: from its handlers, or from any other
 * thread between the start and the end of the cerver.
 * @since 3.0b-13
 */
CERVER_EXPORT CerverHttpClient *cerver_http_client_create (
	CerverHttp *http_cerver
);

/**
 * @brief Creates a client alone whose event loop uses a backend.
 *
 * @param[in] backend the backend of its event loop
 * @return the client, NULL on error: also when the backend is not available
 * @since 3.0b-13
 */
CERVER_EXPORT CerverHttpClient *cerver_http_client_create_with_backend (
	const CerverEventsBackend backend
);

/**
 * @brief Deletes a client: it takes no more requests, the ones that were sent end, and its connections are
 * closed.
 *
 * The requests of a client alone that have not ended fail with CERVER_HTTP_CLIENT_ERROR_STOPPED, and their
 * handlers are called before this returns. The ones of the client of a cerver are waited for: each one ends with
 * its response, its error or its timeout.
 *
 * @param[in] client the client, it can be NULL
 * @warning It waits: it must not be called from a handler of the client, nor from a thread of an event loop.
 * @warning The client of a cerver is deleted before its cerver, or after its cerver ended.
 * @warning A request that goes in pieces has no time in total, and one that is paused does not end by itself: cancel
 * the ones of the client of a cerver first (cerver_http_client_request_cancel ()).
 * @warning The client of a cerver whose requests do not end in the time of the client (its request timeout and
 * its connect timeout, and a few seconds more) is not released: its memory stays, with a warning in the log. A
 * request with a longer time of its own (cerver_http_client_request_set_timeout ()) is not waited for longer.
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_client_delete (
	CerverHttpClient *client
);

/**
 * @brief Sets the time that a connection of a client has to connect.
 *
 * @param[in,out] client the client, before its first request
 * @param[in] milliseconds the time; the default is #CERVER_HTTP_CLIENT_DEFAULT_CONNECT_TIMEOUT
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_client_set_connect_timeout (
	CerverHttpClient *client, const u32 milliseconds
);

/**
 * @brief Sets the time that a request of a client has, from the moment it is sent until its response is complete.
 *
 * @param[in,out] client the client, before its first request
 * @param[in] milliseconds the time, 0 for no limit; the default is #CERVER_HTTP_CLIENT_DEFAULT_REQUEST_TIMEOUT
 * @note For a request that takes its response or writes its body in pieces it is the time without any of them, see
 * cerver_http_client_request_set_body_handler ().
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_client_set_request_timeout (
	CerverHttpClient *client, const u32 milliseconds
);

/**
 * @brief Sets the time that a connection of a client is kept without a request.
 *
 * @param[in,out] client the client, before its first request
 * @param[in] milliseconds the time; the default is #CERVER_HTTP_CLIENT_DEFAULT_IDLE_TIMEOUT
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_client_set_idle_timeout (
	CerverHttpClient *client, const u32 milliseconds
);

/**
 * @brief Sets the connections that each event loop of a client keeps for each destination (a host and a port).
 *
 * @param[in,out] client the client, before its first request
 * @param[in] connections the connections, 0 to close each one after its response; the default is
 * #CERVER_HTTP_CLIENT_DEFAULT_MAX_IDLE_CONNECTIONS
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_client_set_max_idle_connections (
	CerverHttpClient *client, const unsigned int connections
);

/**
 * @brief Sets the bytes that the body of a response of a client has at most: a request with a bigger one fails
 * with CERVER_HTTP_CLIENT_ERROR_SIZE.
 *
 * @param[in,out] client the client, before its first request
 * @param[in] size the bytes; the default is #CERVER_HTTP_CLIENT_DEFAULT_MAX_RESPONSE_SIZE
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_client_set_max_response_size (
	CerverHttpClient *client, const size_t size
);

/**
 * @brief Sets whether a client asks its servers for bodies that are compressed with gzip and decompresses them; by
 * default it does not.
 *
 * Its requests go with an `Accept-Encoding: gzip`, but the ones that were given a header of that name or a `Range`.
 * The body of a response whose `Content-Encoding` is gzip is then decompressed as it arrives, and the memory of the
 * response, its limit (cerver_http_client_set_max_response_size ()) and the handler of its pieces only see its
 * content. One that is not valid, or that is cut, fails with CERVER_HTTP_CLIENT_ERROR_ENCODING.
 *
 * @param[in,out] client the client, before its first request
 * @param[in] gzip true to ask for them
 * @note The headers of the response are the ones that its server sent: a `Content-Encoding` and a `Content-Length` of
 * a body that was decompressed are the ones of its compressed bytes.
 * @warning A few compressed bytes can have a content that is a thousand times bigger. A response in pieces has no
 * limit: its handler counts what it takes and returns false when it is too much, and what arrives in a pause is
 * bounded by its compressed bytes.
 * @since 3.0b-42
 */
CERVER_EXPORT void cerver_http_client_set_gzip (
	CerverHttpClient *client, const bool gzip
);

/**
 * @brief Sets the redirections that a request of a client follows at most: the responses 301, 302, 303, 307 and 308
 * with a `Location`. By default it follows none, and its caller gets each one as any other response.
 *
 * Only the last response is given: the body of the ones that were followed is thrown away, and their heads are not
 * given to the handler of the head. A request that is redirected more times fails with
 * CERVER_HTTP_CLIENT_ERROR_REDIRECTS. The time of a request is the one of all of them together.
 *
 * - A 303, and a 301 or a 302 of a POST, are followed with a GET without the body and the headers that describe it; a
 *   HEAD stays one. Any other request keeps its method and its body.
 * - A request that goes to other server, other port or other scheme does not take its `Authorization`,
 *   `Proxy-Authorization` and `Cookie` headers there. **It takes any other header, also one of the application that
 *   has a key** (as `X-API-Key`), and its body with a 307, a 308 or any redirection that keeps it.
 * - **What is not followed is given as a response:** one of `https://` that would go on in clear text, a place that is
 *   not a valid url of http or https or that has a user in it, and one that needs a body that was written in pieces
 *   again. When a body in pieces is not needed anymore, what is written of it fails and its handler is not called.
 *
 * @param[in,out] client the client, before its first request
 * @param[in] redirects the redirections of each request, 0 to follow none
 * @warning A server chooses where the request goes next, also inside of the network of the application: a client that
 * takes urls from its users should not follow them without looking at each one. The same goes for a request with a
 * secret in a header of its own or in its body.
 * @since 3.0b-42
 */
CERVER_EXPORT void cerver_http_client_set_max_redirects (
	CerverHttpClient *client, const unsigned int redirects
);

/**
 * @brief Sets the connections that each event loop of a client has at most to each destination (a host and a
 * port): the ones that serve a request, the ones that are kept and the ones that are being opened, from the moment
 * that the address of their host is looked for.
 *
 * A request that finds no connection that was kept and no place to open one waits for it, behind the requests that
 * already wait for its destination (cerver_http_client_set_max_waiting ()), and goes out when a connection of its
 * destination is kept or closed. The time of a request counts while it waits: one whose time ends there fails with
 * CERVER_HTTP_CLIENT_ERROR_TIMEOUT and is counted (cerver_http_client_get_waited ()).
 *
 * @param[in,out] client the client, before its first request
 * @param[in] max_connections the connections, 0 for no limit; the default is no limit
 * @note A destination is the scheme, the host as its url writes it, and its port: two spellings of a host have each their
 * own connections.
 * @note A request that is sent again in another connection (the one that it took had been closed by its server,
 * or an address of its host did not connect) keeps its place: its new socket can be opened before the system
 * closed the one that it replaces.
 * @warning The limit is the one of each event loop: the client of a cerver with N event loops has up to
 * N times the connections to a destination.
 * @warning Set it before the first request, as the other settings: the event loops read it without a lock. A
 * connection that was opened before the limit was set is not counted, and neither is the one that replaces it
 * when a request is sent again; a higher limit serves the requests that wait when the next connection of their
 * destination is kept or closed, not at once; and without a limit again, the new requests do not wait behind the
 * ones that still do.
 * @since 3.0b-19
 */
CERVER_EXPORT void cerver_http_client_set_max_connections (
	CerverHttpClient *client, const unsigned int max_connections
);

/**
 * @brief Sets the requests that wait at most for a connection to a destination in each event loop of a client with
 * a limit of connections (cerver_http_client_set_max_connections ()): a request that finds that many fails at once
 * with CERVER_HTTP_CLIENT_ERROR_LIMIT.
 *
 * @param[in,out] client the client, before its first request
 * @param[in] max_waiting the requests, 0 for no limit; the default is no limit
 * @warning The limit is the one of each event loop, as the one of the connections.
 * @since 3.0b-19
 */
CERVER_EXPORT void cerver_http_client_set_max_waiting (
	CerverHttpClient *client, const unsigned int max_waiting
);

/**
 * @brief Sets how a client uses HTTP/2; by default it is CERVER_HTTP_CLIENT_HTTP2_NEGOTIATE.
 *
 * With CERVER_HTTP_CLIENT_HTTP2_NEGOTIATE the connections of `https://` offer HTTP/2 and HTTP/1.1 in their handshake
 * (ALPN) and their server chooses; the ones of `http://` speak HTTP/1.1. The first request to a destination opens one
 * connection, and the ones that are sent meanwhile wait for what its server chooses: with HTTP/2 they go in that
 * connection, with HTTP/1.1 each one opens its own, up to the limit of cerver_http_client_set_max_connections ().
 * When that connection can not be opened, the requests that waited for it fail with its error.
 *
 * With CERVER_HTTP_CLIENT_HTTP2_NEVER the connections of `https://` offer HTTP/1.1 only.
 *
 * With CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE its connections speak HTTP/2 from their first byte (RFC 9113
 * section 3.3) in `http://`, and offer HTTP/2 only in `https://`: a server that does not choose it fails the request
 * with CERVER_HTTP_CLIENT_ERROR_TLS. Each one carries many requests at once: up to what its server takes, and never
 * more than 128.
 * A request goes in a connection that has room for it. When none has, it opens another one, up to the limit of
 * cerver_http_client_set_max_connections (), and after it the request waits.
 *
 * A request that its server says that it did not process (a GOAWAY frame, or a stream that was refused) is sent
 * again in the time that it has: up to 3 times when it was refused or its connection processed nothing, and up to
 * 128 in total, for the servers that end each connection after a number of requests. After them it fails with
 * CERVER_HTTP_CLIENT_ERROR_REFUSED, and it is safe to send it again.
 *
 * After a connection that its server ended with requests that it did not process, the next ones start with a few
 * requests and take more with each response, up to what the server takes.
 *
 * @param[in,out] client the client, before its first request: after it nothing changes, also when that request could
 * not be sent
 * @param[in] http2 one of #CERVER_HTTP_CLIENT_HTTP2_MAP; any other value changes nothing
 * @warning With CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE, a server that does not speak HTTP/2 fails every request:
 * the client does not go back to HTTP/1.1.
 * @warning A request whose connection ends without a GOAWAY frame, after it was sent, fails with
 * CERVER_HTTP_CLIENT_ERROR_RECEIVE and is never sent again, whatever its method: the server could have processed
 * it. HTTP/1.1 sends once more a request that found closed a connection that was kept, when its method is idempotent
 * (GET, HEAD, OPTIONS, TRACE, PUT and DELETE) or when no byte of it was sent.
 * @note A request whose headers are more than what its server takes (SETTINGS_MAX_HEADER_LIST_SIZE) is not sent: it
 * fails with CERVER_HTTP_CLIENT_ERROR_SEND, and it is safe to send it again with less. The ones that HTTP/2 does not
 * send (Connection, Keep-Alive, Proxy-Connection, Upgrade and a TE without trailers) are also counted.
 * @warning With a limit of connections, one whose server stopped answering keeps its place until it is found out
 * (up to the time that the client has to connect) and the requests behind it wait: with a limit of 1, all of them.
 * @warning Without a limit of connections, a server that takes one request at a time in each connection gets as
 * many connections as requests are sent at once.
 * @since 3.0b-26
 */
CERVER_EXPORT void cerver_http_client_set_http2 (
	CerverHttpClient *client, const CerverHttpClientHttp2 http2
);

/**
 * @brief Sets the TLS of the requests of `https://` of a client: the authorities that it trusts and the certificate
 * that it presents. Without it, or with NULL settings, the client trusts the store of the system.
 *
 * The certificate of each server is always verified: its chain, with the authorities of the settings
 * (tls_settings_set_ca ()) or the ones of the system, and the name of the host of the url, or its address when the
 * url has one. A server with a certificate of an authority of its own is reached with that authority in the settings;
 * nothing turns the verification off.
 *
 * The settings are copied: they are still of the caller, that deletes them. The client uses their authorities,
 * their certificate of a client (tls_settings_set_client_certificate ()), their minimum version, their ciphers and
 * their groups. It does not use their application protocols, that cerver_http_client_set_http2 () chooses, nor their
 * server name (tls_settings_set_server_name ()): the name that is asked for and verified is always the host of each
 * url. It sends no early data.
 *
 * @param[in,out] client the client, before its first request
 * @param[in] settings the settings, NULL for the store of the system
 * @retval 0 the TLS of the client is ready
 * @retval 1 a NULL client, a client that already had a request, no memory, or settings that are not valid (a file
 * that can not be read, a certificate without its key): the reason is logged, and the client keeps the TLS that it
 * had
 * @note A client that never calls it makes its TLS, with the store of the system, when its first request of
 * `https://` is created: in the thread that creates it.
 * @since 3.0b-41
 */
CERVER_EXPORT u8 cerver_http_client_set_tls (
	CerverHttpClient *client, const TlsSettings *settings
);

/**
 * @brief Sets whether a client takes as complete the body of a response of `https://` that ends with its connection
 * (one without a `Content-Length` and without a transfer coding) when its server closed without the close_notify of
 * TLS; by default it does not, and the request fails with CERVER_HTTP_CLIENT_ERROR_RECEIVE: without it, the end of
 * the body can not be told apart from a connection that somebody cut (RFC 8446 section 6.1).
 *
 * @param[in,out] client the client, before its first request
 * @param[in] tolerated true to take those bodies as complete, for the servers that close without it
 * @note A connection that is reset and a record that can not be decrypted always fail the request. A body with its
 * length or in chunks is complete by itself, and so is every response of HTTP/2.
 * @since 3.0b-41
 */
CERVER_EXPORT void cerver_http_client_set_unclean_close (
	CerverHttpClient *client, const bool tolerated
);

/**
 * @brief Returns every connection that a client has created.
 *
 * @param[in] client the client
 * @return the count, 0 for a NULL client
 * @threadsafety Any thread.
 * @since 3.0b-13
 */
CERVER_EXPORT u64 cerver_http_client_get_connections (
	const CerverHttpClient *client
);

/**
 * @brief Returns every request of a client that took a connection that was kept, instead of a new one; in HTTP/2,
 * also one that already served other requests.
 *
 * @param[in] client the client
 * @return the count, 0 for a NULL client
 * @threadsafety Any thread.
 * @since 3.0b-13
 */
CERVER_EXPORT u64 cerver_http_client_get_reused (
	const CerverHttpClient *client
);

/**
 * @brief Returns every request of a client whose time ended while it waited for a connection to its destination
 * (cerver_http_client_set_max_connections ()): the ones that failed with CERVER_HTTP_CLIENT_ERROR_TIMEOUT without
 * being sent.
 *
 * @param[in] client the client
 * @return the count, 0 for a NULL client
 * @threadsafety Any thread.
 * @since 3.0b-19
 */
CERVER_EXPORT u64 cerver_http_client_get_waited (
	const CerverHttpClient *client
);

/** @} */

/**
 * @defgroup http_clients_request Requests
 * @ingroup http_clients
 * @brief A request: its url, its headers, its body and how it is sent.
 * @{
 */

/**
 * @brief Creates a request.
 *
 * The url is `http://host[:port][/path][?query]` or `https://host[:port][/path][?query]`: the host is a name, an
 * IPv4 or an IPv6 in brackets, the port is #CERVER_HTTP_CLIENT_DEFAULT_PORT or
 * #CERVER_HTTP_CLIENT_DEFAULT_SECURE_PORT without one, and the path is `/` without one. The request has its `Host`
 * header; a `Content-Length` is added with its body.
 *
 * @param[in] client the client
 * @param[in] method the method
 * @param[in] url the url, it is copied
 * @return the request, NULL for a NULL client, a method that is not valid, or a url that is not valid: without
 * the scheme #CERVER_HTTP_CLIENT_SCHEME or #CERVER_HTTP_CLIENT_SECURE_SCHEME, with a space or a control character,
 * with a fragment, or with a host or a port that is not valid; and for a url of `https://` of a client whose TLS
 * could not be made, with the reason in the log
 * @since 3.0b-13
 */
CERVER_EXPORT CerverHttpClientRequest *cerver_http_client_request_create (
	CerverHttpClient *client, const CerverHttpMethod method, const char *url
);

/**
 * @brief Deletes a request that was not sent, or one whose caller waited for it
 * (cerver_http_client_request_perform ()): its response is released with it.
 *
 * @param[in] request the request, it can be NULL
 * @warning A request that was sent with cerver_http_client_request_send () is of its client, that deletes it
 * after its handler. To use it after that, take a reference (cerver_http_client_request_reference ()).
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_client_request_delete (
	CerverHttpClientRequest *request
);

/**
 * @brief Adds a header to a request.
 *
 * @param[in,out] request the request, before it is sent
 * @param[in] name the name of the header, a token; it is copied
 * @param[in] value its value, without line breaks; it is copied
 * @retval 0 the header was added
 * @retval 1 a NULL argument, a name or a value that is not valid, a header that the client writes (`Host`,
 * `Content-Length`, `Content-Type`, `Transfer-Encoding`), a request that was sent, or no memory
 * @since 3.0b-13
 */
CERVER_EXPORT u8 cerver_http_client_request_add_header (
	CerverHttpClientRequest *request, const char *name, const char *value
);

/**
 * @brief Sets the body of a request, with its `Content-Type` and its `Content-Length`.
 *
 * @param[in,out] request the request, before it is sent
 * @param[in] content_type the value of its `Content-Type`, NULL to send none
 * @param[in] body the bytes, they are copied; NULL only with a length of 0
 * @param[in] length the bytes of the body
 * @retval 0 the body was set, instead of the one that the request had
 * @retval 1 a NULL request, a NULL body with a length, a content type that is not a valid value, a request that
 * was sent, or no memory: the request keeps the body that it had
 * @since 3.0b-13
 */
CERVER_EXPORT u8 cerver_http_client_request_set_body (
	CerverHttpClientRequest *request,
	const char *content_type, const char *body, const size_t length
);

/**
 * @brief The body of a request is written in pieces, before or after it is sent (cerver_http_client_request_write ()),
 * instead of the one that it had.
 *
 * The bytes that are written wait in memory only until they are sent. The time of the request is then the one that it
 * can be without activity, as with cerver_http_client_request_set_body_handler ().
 *
 * @param[in,out] request the request, before it is sent
 * @param[in] content_type the value of its `Content-Type`, NULL to send none
 * @param[in] length the bytes that the body has, sent in its `Content-Length`; SIZE_MAX when they are not known: it goes
 * in chunks in HTTP/1.1 (`Transfer-Encoding: chunked`), and without a length in HTTP/2
 * @param[in] on_drained called in the thread of the event loop of the request when every byte that was written was
 * sent, after a write that returned CERVER_HTTP_CLIENT_WRITE_FULL, with the data of the request (NULL for one whose
 * caller waits for it); it can write more. It can be NULL
 * @retval 0 the body was set
 * @retval 1 a NULL request, a content type that is not a valid value, a request that was sent, or no memory
 * @note A server can answer before it has the whole body: the request ends with that response, and the next writes
 * return CERVER_HTTP_CLIENT_WRITE_FAILED.
 * @warning A request is never sent again once a byte of its body in pieces was taken to be sent: one that its
 * connection or its server refused then fails.
 * @since 3.0b-41
 */
CERVER_EXPORT u8 cerver_http_client_request_set_body_stream (
	CerverHttpClientRequest *request, const char *content_type, const size_t length, void (*on_drained) (void *data)
);

/**
 * @brief Sets the handler of the head of the response of a request.
 *
 * @param[in,out] request the request, before it is sent
 * @param[in] on_head takes the head, with the data of the request (NULL for one whose caller waits for it); NULL for
 * none
 * @since 3.0b-41
 */
CERVER_EXPORT void cerver_http_client_request_set_head_handler (
	CerverHttpClientRequest *request, CerverHttpClientHead on_head
);

/**
 * @brief Sets the handler of the body of the response of a request, that takes each piece as it arrives. The body is
 * not kept: the response has none, and the limit of cerver_http_client_set_max_response_size () does not apply.
 *
 * The time of the request is then the one that it can be without activity: it starts again with the head and each
 * piece of the response, and with each piece of a body that is written or sent. It does not count in a pause.
 *
 * @param[in,out] request the request, before it is sent
 * @param[in] on_body takes each piece, with the data of the request (NULL for one whose caller waits for it); NULL to
 * keep the body in the response
 * @since 3.0b-41
 */
CERVER_EXPORT void cerver_http_client_request_set_body_handler (
	CerverHttpClientRequest *request, CerverHttpClientBody on_body
);

/**
 * @brief Sets the time that a request has, instead of the one of its client.
 *
 * @param[in,out] request the request, before it is sent
 * @param[in] milliseconds the time, 0 for the one of its client
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_client_request_set_timeout (
	CerverHttpClientRequest *request, const u32 milliseconds
);

/**
 * @brief Sends a request: its handler takes the response.
 *
 * The request is of its client from this call, also when it fails: it must not be used again. The handler is
 * called once, by the thread of the event loop that sent the request: the one of the calling thread when it runs
 * a loop of the cerver of the client, any loop of that cerver otherwise, or the loop of a client alone.
 *
 * @param[in] request the request
 * @param[in] handler takes the response
 * @param[in] data passed to the handler
 * @retval 0 the request was given to an event loop: the handler will be called
 * @retval 1 a NULL request or handler, a request that was already sent, a client that is being deleted, or the
 * client of a cerver that is not running; the handler is not called, and a request that had not been sent was
 * deleted
 * @threadsafety Any thread; a request is used by one thread at a time.
 * @since 3.0b-13
 */
CERVER_EXPORT u8 cerver_http_client_request_send (
	CerverHttpClientRequest *request, CerverHttpClientHandler handler, void *data
);

/**
 * @brief Sends a request and waits for its response, that stays in the request
 * (cerver_http_client_request_response ()) until it is deleted.
 *
 * @param[in,out] request the request
 * @retval 0 the request ended: its response is complete, or it has an error (cerver_http_client_response_error ())
 * @retval 1 a NULL request, a request that was already sent, a call from a thread of an event loop of the client,
 * a client that is being deleted, or the client of a cerver that is not running; a request that was not sent is
 * still of its caller, that deletes it
 * @warning It waits: it is for the threads of the pools and for the programs without event loops, never for a
 * handler that an event loop runs.
 * @since 3.0b-13
 */
CERVER_EXPORT u8 cerver_http_client_request_perform (
	CerverHttpClientRequest *request
);

/**
 * @brief Returns the response of a request that its caller waited for.
 *
 * @param[in] request the request, after cerver_http_client_request_perform () returned 0
 * @return the response, valid until the request is deleted; NULL for a NULL request or one that has not ended
 * @since 3.0b-13
 */
CERVER_EXPORT const CerverHttpClientResponse *cerver_http_client_request_response (
	const CerverHttpClientRequest *request
);

/**
 * @brief Takes a reference to a request: it can be used until the reference is released, also after its handler.
 *
 * A request that is sent with cerver_http_client_request_send () is of its client: whoever writes in it, pauses it,
 * resumes it or cancels it after that needs a reference that was taken before.
 *
 * @param[in,out] request the request, before it is sent, or with another reference
 * @return the request, NULL for a NULL one
 * @threadsafety Any thread.
 * @since 3.0b-41
 */
CERVER_EXPORT CerverHttpClientRequest *cerver_http_client_request_reference (
	CerverHttpClientRequest *request
);

/**
 * @brief Releases a reference to a request, that is deleted with the last one. It does not cancel it.
 *
 * @param[in] request the request, it can be NULL
 * @threadsafety Any thread, also after its client was deleted.
 * @since 3.0b-41
 */
CERVER_EXPORT void cerver_http_client_request_release (
	CerverHttpClientRequest *request
);

/**
 * @brief Writes a piece of the body of a request (cerver_http_client_request_set_body_stream ()). It never waits.
 *
 * Up to 64 KB wait to be sent: a piece that does not fit with the ones that wait is not taken, and one that is bigger
 * is taken whole when nothing waits.
 *
 * @param[in,out] request the request, before it is sent or with a reference
 * @param[in] data the bytes, they are copied; NULL only with a length of 0
 * @param[in] length how many
 * @retval CERVER_HTTP_CLIENT_WRITE_DONE the piece was taken
 * @retval CERVER_HTTP_CLIENT_WRITE_FULL nothing was taken: write it again once the bytes that wait were sent, when the
 * method of cerver_http_client_request_set_body_stream () is called
 * @retval CERVER_HTTP_CLIENT_WRITE_FAILED nothing was taken: a NULL argument, a request without a body in pieces, one
 * whose body or that already ended, or no memory; also a piece that is over the length of the body, that ends the
 * request with CERVER_HTTP_CLIENT_ERROR_SEND
 * @threadsafety Any thread with a reference; the pieces of many threads go in the order of their calls.
 * @since 3.0b-41
 */
CERVER_EXPORT CerverHttpClientWrite cerver_http_client_request_write (
	CerverHttpClientRequest *request, const void *data, const size_t length
);

/**
 * @brief Ends the body of a request that is written in pieces: the server waits for it to have the whole request.
 *
 * @param[in,out] request the request, before it is sent or with a reference
 * @retval 0 the body ends after what was written
 * @retval 1 a NULL request, one without a body in pieces, or one whose body or that already ended; also a body that is
 * shorter than its length, that ends the request with CERVER_HTTP_CLIENT_ERROR_SEND
 * @note A body with a length is whole with its last byte: its request can end well before this is called, that then
 * returns 1. How a request ended is what its handler is told.
 * @threadsafety Any thread with a reference.
 * @since 3.0b-41
 */
CERVER_EXPORT u8 cerver_http_client_request_write_end (
	CerverHttpClientRequest *request
);

/**
 * @brief Stops reading the response of a request: its server stops sending when what is on its way is full, and the
 * memory does not grow. The body of the request is still sent. It does nothing in a request that ended.
 *
 * What was already on its way is still given to its handlers: at most one read in HTTP/1.1 (64 KB), one record with TLS
 * (16 KB), and the window of its stream in HTTP/2 (1 MB), whose other streams go on. The request can end meanwhile.
 *
 * @param[in,out] request the request, before it is sent or with a reference
 * @note A request in pieces has no time while it is paused; one with a time in total still ends with it.
 * @threadsafety Any thread with a reference, and the handlers of the request.
 * @since 3.0b-41
 */
CERVER_EXPORT void cerver_http_client_request_pause (
	CerverHttpClientRequest *request
);

/**
 * @brief Reads the response of a request again after cerver_http_client_request_pause (). It does nothing in one that
 * is not paused, or that ended.
 *
 * @param[in,out] request the request, before it is sent or with a reference
 * @threadsafety Any thread with a reference, and the handlers of the request.
 * @since 3.0b-41
 */
CERVER_EXPORT void cerver_http_client_request_resume (
	CerverHttpClientRequest *request
);

/**
 * @brief Cancels a request, wherever it is: its handler is called with CERVER_HTTP_CLIENT_ERROR_CANCELLED, by the
 * thread of its event loop. It does nothing in one that ended, whose handler was or is being called.
 *
 * The connection of a request of HTTP/1.1 is closed; the one of HTTP/2 goes on with its other requests. One that is
 * cancelled before it is sent is not sent: its handler is called when it is given to its client.
 *
 * @param[in,out] request the request, before it is sent or with a reference
 * @note It returns before the request ends: what a server already has can be processed.
 * @threadsafety Any thread with a reference, and the handlers of the request.
 * @since 3.0b-41
 */
CERVER_EXPORT void cerver_http_client_request_cancel (
	CerverHttpClientRequest *request
);

/**
 * @brief Decides the authentication of a request of a cerver with the response of a request of a client.
 *
 * @param[in,out] context the context of the request that is being authenticated
 * @param[in] response the response of the request that was sent to decide, valid only during the call
 * @return true when the request of the context is authenticated; false rejects it, with the response that this
 * method wrote for it or with a 401 when it wrote none
 * @warning It runs in the thread of an event loop: it must not wait.
 * @since 3.0b-13
 */
typedef bool (*CerverHttpAuthenticationResponse) (
	CerverHttpContext *context, const CerverHttpClientResponse *response
);

/**
 * @brief Authenticates a request of a cerver with the response of another service: it defers the verdict of the
 * request (cerver_http_context_authentication_defer ()), sends a request of a client, and gives the verdict that
 * a method returns for its response. The authentication handler returns right after it: no thread waits.
 *
 * @param[in,out] context the context of the request, in its authentication handler
 * @param[in] request the request that is sent; it is of its client from this call, also when it fails
 * @param[in] on_response decides with the response, also with the one of a request that failed
 * (cerver_http_client_response_error ())
 * @retval 0 the request was sent: on_response will be called, and what the authentication handler returns is not
 * read
 * @retval 1 a NULL argument, a call that is not made from the authentication handler of the request, or a request
 * that could not be sent: the request of the context is rejected, and on_response is not called
 * @threadsafety The thread that runs the authentication handler of the request.
 * @since 3.0b-13
 */
CERVER_EXPORT u8 cerver_http_context_authentication_request (
	CerverHttpContext *context,
	CerverHttpClientRequest *request, CerverHttpAuthenticationResponse on_response
);

/** @} */

/**
 * @defgroup http_clients_response Responses
 * @ingroup http_clients
 * @brief What a response has: its error, its status, its headers and its body, as views of its memory.
 * @{
 */

/**
 * @brief Returns why a request failed.
 *
 * @param[in] response the response
 * @return CERVER_HTTP_CLIENT_ERROR_NONE for a complete response, whatever its status; the error otherwise;
 * CERVER_HTTP_CLIENT_ERROR_MEMORY for a NULL response
 * @since 3.0b-13
 */
CERVER_EXPORT CerverHttpClientError cerver_http_client_response_error (
	const CerverHttpClientResponse *response
);

/**
 * @brief Returns the status of a response.
 *
 * @param[in] response the response
 * @return the status, 0 for a NULL response or for one whose head did not arrive
 * @since 3.0b-13
 */
CERVER_EXPORT unsigned int cerver_http_client_response_status (
	const CerverHttpClientResponse *response
);

/**
 * @brief Returns the protocol that the request of a response was sent with.
 *
 * @param[in] response the response
 * @return the protocol, CERVER_HTTP_CLIENT_PROTOCOL_HTTP1 for a NULL response
 * @since 3.0b-26
 */
CERVER_EXPORT CerverHttpClientProtocol cerver_http_client_response_protocol (
	const CerverHttpClientResponse *response
);

/**
 * @brief Returns the value of the first header of a response with a name.
 *
 * @param[in] response the response
 * @param[in] name the name of the header, case insensitive
 * @return a view of the value; one without data for a header that the response does not have, a NULL argument or
 * a response whose head did not arrive
 * @since 3.0b-13
 */
CERVER_EXPORT CerverHttpView cerver_http_client_response_header (
	const CerverHttpClientResponse *response, const char *name
);

/**
 * @brief Returns the body of a response, without its transfer coding.
 *
 * @param[in] response the response
 * @return a view of the body, that has what arrived of it when the request failed; one without data for a NULL
 * response or one without a body
 * @since 3.0b-13
 */
CERVER_EXPORT CerverHttpView cerver_http_client_response_body (
	const CerverHttpClientResponse *response
);

/** @} */

/** @} */

#ifdef __cplusplus
}
#endif

#endif
