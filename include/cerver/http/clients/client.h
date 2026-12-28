/**
 * @file cerver/http/clients/client.h
 * @brief The client of HTTP requests: HTTP/1.1 and HTTP/2, a pool of connections for each destination, timeouts and
 * redirects.
 */

#ifndef _CERVER_HTTP_CLIENTS_CLIENT_H_
#define _CERVER_HTTP_CLIENTS_CLIENT_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/requests/method.h"

#include "cerver/tls/tls.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_clients Clients
 * @ingroup http
 * @brief The client of HTTP requests.
 *
 * A client sends a request to an absolute url (`http://` or `https://`) and waits for its whole response. It keeps
 * its connections in a pool for each destination (its scheme, its host and its port) and uses them again. With TLS
 * it offers `h2` and `http/1.1` with ALPN and speaks the one that the server takes; without TLS it speaks HTTP/1.1,
 * or HTTP/2 when it was told that the server takes it (prior knowledge, RFC 9113 section 3.3).
 *
 * @threadsafety A client can send requests from many threads at once: each request takes its own connection of
 * the pool. A request and its response belong to the thread that uses them.
 * @since 2.1b-28
 * @{
 */

/** @brief The milliseconds of a connect () and of the handshake of TLS by default. */
#define HTTP_REQUEST_CLIENT_CONNECT_TIMEOUT			10000

/** @brief The milliseconds of a whole request by default, from its first byte to the last one of its response. */
#define HTTP_REQUEST_CLIENT_REQUEST_TIMEOUT			30000

/** @brief The redirects that a client follows by default: none. */
#define HTTP_REQUEST_CLIENT_REDIRECTS				0

/** @brief The bytes of the body of a response by default; a larger one is an error. Its headers also have a limit: 2^14
 * bytes and 256 fields with HTTP/1.1, 2^16 bytes with HTTP/2. */
#define HTTP_REQUEST_CLIENT_MAX_BODY_SIZE			(1 << 24)

/** @brief The idle connections that the pool keeps for each destination by default. */
#define HTTP_REQUEST_CLIENT_POOL_SIZE				4

/** @brief The milliseconds that an idle connection stays in the pool by default. */
#define HTTP_REQUEST_CLIENT_IDLE_TIMEOUT			30000

/**
 * @brief How a client uses HTTP/2: its number, its name and its description.
 */
#define HTTP_REQUEST_CLIENT_HTTP2_MAP(XX)																	\
	XX(0,	ALPN,				Alpn,				With TLS when the server takes h2 in ALPN and HTTP/1.1 without TLS)	\
	XX(1,	NEVER,				Never,				Always HTTP/1.1)													\
	XX(2,	PRIOR_KNOWLEDGE,	PriorKnowledge,		HTTP/2 also without TLS: the server takes it (RFC 9113 section 3.3))

/**
 * @brief How a client uses HTTP/2, one `HTTP_REQUEST_CLIENT_HTTP2_<name>` for each row of
 * #HTTP_REQUEST_CLIENT_HTTP2_MAP.
 */
typedef enum HttpRequestClientHttp2 {

	#define XX(num, name, string, description) HTTP_REQUEST_CLIENT_HTTP2_##name = num,
	HTTP_REQUEST_CLIENT_HTTP2_MAP (XX)
	#undef XX

} HttpRequestClientHttp2;

/**
 * @brief The errors of a request: its number, its name and its description.
 */
#define HTTP_REQUEST_CLIENT_ERROR_MAP(XX)																	\
	XX(0,	NONE,		None,		No error)																\
	XX(1,	URL,		Url,		The url is not an http or an https one)									\
	XX(2,	RESOLVE,	Resolve,	The host could not be resolved)											\
	XX(3,	CONNECT,	Connect,	No address of the host took the connection in its time)				\
	XX(4,	TLS,		Tls,		The handshake of TLS failed)											\
	XX(5,	SEND,		Send,		The request could not be sent)											\
	XX(6,	RECEIVE,	Receive,	The connection ended before the whole response)							\
	XX(7,	TIMEOUT,	Timeout,	The response did not arrive in the time of the request)				\
	XX(8,	RESPONSE,	Response,	The response is not a valid one)										\
	XX(9,	TOO_LARGE,	TooLarge,	The body of the response is larger than its limit)						\
	XX(10,	REDIRECTS,	Redirects,	The response is a redirect after the last one that the client follows)	\
	XX(11,	RESET,		Reset,		The server reset the stream of the request)								\
	XX(12,	MEMORY,		Memory,		Not enough memory)

/**
 * @brief An error of a request, one `HTTP_REQUEST_CLIENT_ERROR_<name>` for each row of
 * #HTTP_REQUEST_CLIENT_ERROR_MAP.
 */
typedef enum HttpRequestClientError {

	#define XX(num, name, string, description) HTTP_REQUEST_CLIENT_ERROR_##name = num,
	HTTP_REQUEST_CLIENT_ERROR_MAP (XX)
	#undef XX

} HttpRequestClientError;

/** @brief The protocols that a response can arrive with. */
#define HTTP_REQUEST_CLIENT_PROTOCOL_MAP(XX)			\
	XX(0,	HTTP1,	Http1,	HTTP/1.1)						\
	XX(1,	HTTP2,	Http2,	HTTP/2)

/**
 * @brief The protocol of a response, one `HTTP_REQUEST_CLIENT_PROTOCOL_<name>` for each row of
 * #HTTP_REQUEST_CLIENT_PROTOCOL_MAP.
 */
typedef enum HttpRequestClientProtocol {

	#define XX(num, name, string, description) HTTP_REQUEST_CLIENT_PROTOCOL_##name = num,
	HTTP_REQUEST_CLIENT_PROTOCOL_MAP (XX)
	#undef XX

} HttpRequestClientProtocol;

/** @brief A client of HTTP requests. Its definition is internal. */
typedef struct HttpRequestClient HttpRequestClient;

/** @brief A request of a client. Its definition is internal. */
typedef struct HttpRequestClientRequest HttpRequestClientRequest;

/** @brief The response of a request. Its definition is internal. */
typedef struct HttpRequestClientResponse HttpRequestClientResponse;

/**
 * @brief Returns the name of an error.
 *
 * @param[in] error the error
 * @return the string of its row in #HTTP_REQUEST_CLIENT_ERROR_MAP, or "Unknown" for another value
 */
CERVER_EXPORT const char *http_request_client_error_to_string (const HttpRequestClientError error);

/**
 * @brief Returns the description of an error.
 *
 * @param[in] error the error
 * @return the description of its row in #HTTP_REQUEST_CLIENT_ERROR_MAP, or "Unknown error" for another value
 */
CERVER_EXPORT const char *http_request_client_error_description (const HttpRequestClientError error);

/**
 * @brief Creates a client with the values by default.
 *
 * @return the client, deleted with http_request_client_delete (); NULL without memory
 */
CERVER_EXPORT HttpRequestClient *http_request_client_create (void);

/**
 * @brief Deletes a client and closes the connections of its pool.
 *
 * @param[in] client the client, without requests in flight; NULL does nothing
 */
CERVER_EXPORT void http_request_client_delete (HttpRequestClient *client);

/**
 * @brief Sets the timeouts of a client.
 *
 * The connect () and the handshake of TLS also end with the timeout of the request, and the handshake with the one
 * of its settings (tls_settings_set_handshake_timeout_milliseconds ()). The resolution of the name of a host has the
 * timeouts of the resolver of the system, not these ones.
 *
 * @param[in,out] client the client
 * @param[in] connect_timeout the milliseconds of a connect () and of the handshake of TLS; 0 keeps the current one
 * @param[in] request_timeout the milliseconds of a whole request; 0 keeps the current one
 */
CERVER_EXPORT void http_request_client_set_timeouts (
	HttpRequestClient *client, const unsigned int connect_timeout, const unsigned int request_timeout
);

/**
 * @brief Sets the redirects (301, 302, 303, 307 and 308) that a client follows.
 *
 * A 303, and a 301 or a 302 of a POST, follow with a GET without a body; a 307 and a 308 send the same request again.
 * A redirect to another destination does not take the Authorization nor the Cookie of the request.
 *
 * @param[in,out] client the client
 * @param[in] redirects how many, 0 does not follow any: the response is the redirect
 */
CERVER_EXPORT void http_request_client_set_redirects (HttpRequestClient *client, const unsigned int redirects);

/**
 * @brief Sets the largest body of a response.
 *
 * @param[in,out] client the client
 * @param[in] max_body_size the bytes; 0 keeps the current one
 */
CERVER_EXPORT void http_request_client_set_max_body_size (HttpRequestClient *client, const size_t max_body_size);

/**
 * @brief Sets whether a client takes as complete a response that ends with a connection of TLS that its server
 * closed without a close_notify.
 *
 * Only the body of a response without Content-Length nor chunks ends with its connection. With TLS the close_notify
 * tells that the server sent all of it: without one nothing tells that the body is whole, and the request fails with
 * `HTTP_REQUEST_CLIENT_ERROR_RECEIVE`. Some servers never send it. A connection that failed never ends a response.
 *
 * @param[in,out] client the client
 * @param[in] tolerated true takes the response as complete; false, the default, fails the request
 * @note It is set before the client sends its requests, like its other settings.
 * @since 2.1b-35
 */
CERVER_EXPORT void http_request_client_set_unclean_close (HttpRequestClient *client, const bool tolerated);

/**
 * @brief Sets how a client uses HTTP/2.
 *
 * @param[in,out] client the client
 * @param[in] http2 one of #HTTP_REQUEST_CLIENT_HTTP2_MAP
 */
CERVER_EXPORT void http_request_client_set_http2 (HttpRequestClient *client, const HttpRequestClientHttp2 http2);

/**
 * @brief Sets the pool of the connections of a client.
 *
 * @param[in,out] client the client
 * @param[in] size the idle connections that it keeps for each destination, 0 closes each one after its response
 * @param[in] idle_timeout the milliseconds that an idle connection stays; 0 keeps the current one
 */
CERVER_EXPORT void http_request_client_set_pool (
	HttpRequestClient *client, const unsigned int size, const unsigned int idle_timeout
);

/**
 * @brief Sets the settings of TLS of a client: its certificates, the ones that it trusts and its versions. Its
 * ALPN is the one of the client.
 *
 * @warning The ALPN follows how the client uses HTTP/2 when the settings are set: http_request_client_set_http2 ()
 * goes before.
 *
 * @param[in,out] client the client
 * @param[in] settings the settings, the client owns them, also when it fails
 * @retval 0 the client uses them
 * @retval 1 a NULL argument, or they could not be used
 */
CERVER_EXPORT u8 http_request_client_set_tls (HttpRequestClient *client, TlsSettings *settings);

/**
 * @brief Creates a request.
 *
 * @param[in] method its method
 * @param[in] url its absolute url, `http://` or `https://`
 * @return the request, deleted with http_request_client_request_delete (); NULL for an invalid url or without memory
 */
CERVER_EXPORT HttpRequestClientRequest *http_request_client_request_create (
	const HttpRequestMethod method, const char *url
);

/**
 * @brief Deletes a request.
 *
 * @param[in] request the request; NULL does nothing
 */
CERVER_EXPORT void http_request_client_request_delete (HttpRequestClientRequest *request);

/**
 * @brief Adds a header to a request. The client writes Host, Content-Length, Connection and the pseudo-headers of
 * HTTP/2 by itself: they can not be added.
 *
 * @param[in,out] request the request
 * @param[in] name its name
 * @param[in] value its value
 * @retval 0 it was added
 * @retval 1 a NULL argument, a name or a value that is not valid, one that the client writes, or without memory
 */
CERVER_EXPORT u8 http_request_client_request_add_header (
	HttpRequestClientRequest *request, const char *name, const char *value
);

/**
 * @brief Sets the body of a request, copied.
 *
 * @param[in,out] request the request
 * @param[in] body the bytes; NULL removes the body
 * @param[in] length the number of bytes
 * @retval 0 it was set
 * @retval 1 a NULL request, or without memory
 */
CERVER_EXPORT u8 http_request_client_request_set_body (
	HttpRequestClientRequest *request, const void *body, const size_t length
);

/**
 * @brief Sends a request and waits for its whole response.
 *
 * @param[in,out] client the client
 * @param[in] request the request, that can be sent again
 * @param[out] error why there is no response; it can be NULL
 * @return the response, deleted with http_request_client_response_delete (); NULL on error
 */
CERVER_EXPORT HttpRequestClientResponse *http_request_client_send (
	HttpRequestClient *client, const HttpRequestClientRequest *request, HttpRequestClientError *error
);

/**
 * @brief Deletes a response.
 *
 * @param[in] response the response; NULL does nothing
 */
CERVER_EXPORT void http_request_client_response_delete (HttpRequestClientResponse *response);

/**
 * @brief Returns the status of a response.
 *
 * @param[in] response the response
 * @return its status; 0 for a NULL response
 */
CERVER_EXPORT unsigned int http_request_client_response_status (const HttpRequestClientResponse *response);

/**
 * @brief Returns the protocol that a response arrived with.
 *
 * @param[in] response the response
 * @return one of #HTTP_REQUEST_CLIENT_PROTOCOL_MAP; HTTP_REQUEST_CLIENT_PROTOCOL_HTTP1 for a NULL response
 */
CERVER_EXPORT HttpRequestClientProtocol http_request_client_response_protocol (
	const HttpRequestClientResponse *response
);

/**
 * @brief Returns the value of the first header of a response with a name, in any case.
 *
 * @param[in] response the response
 * @param[in] name the name
 * @return its value, that lives with the response; NULL without one
 */
CERVER_EXPORT const char *http_request_client_response_header (
	const HttpRequestClientResponse *response, const char *name
);

/**
 * @brief Returns the body of a response.
 *
 * @param[in] response the response
 * @param[out] length its bytes; it can be NULL
 * @return its bytes, that live with the response and end with a '\0' that does not count; NULL without a body
 */
CERVER_EXPORT const char *http_request_client_response_body (
	const HttpRequestClientResponse *response, size_t *length
);

/**
 * @brief Returns the url of a response: the one of its request, or the one of the last redirect that the client
 * followed.
 *
 * @param[in] response the response
 * @return its url, that lives with the response; NULL for a NULL response
 */
CERVER_EXPORT const char *http_request_client_response_url (const HttpRequestClientResponse *response);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
