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
	XX(13,	CERTIFICATE,	Certificate,	The certificate of the server did not verify)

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
 * after its handler.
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
