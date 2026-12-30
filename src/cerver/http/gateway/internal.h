/**
 * @file http/gateway/internal.h
 * @internal
 * @brief What the files of a gateway share: the paths and the headers that it takes, and its servers. Never installed.
 */

#ifndef _CERVER_HTTP_GATEWAY_INTERNAL_H_
#define _CERVER_HTTP_GATEWAY_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"
#include "cerver/http/parser/parser.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Returns whether every server reads a path as the routes of cerver did.
 *
 * It looks at the bytes that arrived. It refuses what changes when a path is normalized: an empty segment that is not
 * the last one, the segments "." and ".." (also with a parameter, as "..;a"), a backslash, a control character, a
 * space, a '#', an escape that is not complete, and the ones of '/', '\\', '.' and the control characters. Neither what
 * is not UTF-8, in its bytes or in its escapes: some servers read the long forms of a dot as one.
 *
 * @param[in] path the path, without its query
 * @param[in] length its bytes
 * @return true for a path that can be sent as it is
 * @since 3.0b-43
 */
CERVER_PRIVATE bool http_gateway_path_is_plain (const char *path, const size_t length);

/**
 * @internal
 * @brief Returns whether a query has no byte that ends a request line or starts a fragment.
 *
 * @param[in] query the query, without its '?'
 * @param[in] length its bytes
 * @return true for a query that can be sent as it is, also an empty one
 * @since 3.0b-43
 */
CERVER_PRIVATE bool http_gateway_query_is_plain (const char *query, const size_t length);

/** @internal @brief The size of the name of a gateway in the Via header, with its end. */
#define HTTP_GATEWAY_NAME_SIZE				32

/**
 * @internal
 * @brief What a gateway found in the headers of a message.
 *
 * @since 3.0b-43
 */
typedef enum HttpGatewayHeadersResult {

	/** @internal @brief They can be sent. */
	HTTP_GATEWAY_HEADERS_RESULT_DONE		= 0,
	/** @internal @brief Two servers could read them in two ways: 400 for a request, 502 for a response. */
	HTTP_GATEWAY_HEADERS_RESULT_AMBIGUOUS	= 1,
	/** @internal @brief The request asks for another protocol: 501. */
	HTTP_GATEWAY_HEADERS_RESULT_UPGRADE		= 2,
	/** @internal @brief The request already was in this gateway: 508. */
	HTTP_GATEWAY_HEADERS_RESULT_LOOP		= 3,
	/** @internal @brief There is no memory: 500. */
	HTTP_GATEWAY_HEADERS_RESULT_MEMORY		= 4,
	/** @internal @brief The body has another encoding than chunked: 501 for a request, 502 for a response. */
	HTTP_GATEWAY_HEADERS_RESULT_ENCODING	= 5

} HttpGatewayHeadersResult;

/**
 * @internal
 * @brief The headers that a gateway sends: names and values one after the other, each one with its '\0'.
 *
 * @since 3.0b-43
 */
typedef struct HttpGatewayHeaders {

	/** @internal @brief The bytes, NULL without headers. */
	char *data;
	/** @internal @brief The bytes that #data takes. */
	size_t size;
	/** @internal @brief The bytes that are used. */
	size_t length;

	/** @internal @brief The headers. */
	unsigned int count;

	/** @internal @brief The Content-Type, that the HTTP client writes with its body; NULL without one. In #data. */
	const char *content_type;

} HttpGatewayHeaders;

/**
 * @internal
 * @brief Who sent a request to a gateway.
 *
 * @since 3.0b-43
 */
typedef struct HttpGatewayPeer {

	/** @internal @brief The name of the gateway in the Via header. */
	const char *name;

	/** @internal @brief The address of the peer. */
	const char *peer_ip;
	/** @internal @brief The address of the client: another one than the peer behind a trusted proxy. */
	const char *client_ip;

	/** @internal @brief The peer is a trusted proxy: what it says of its client is kept. */
	bool trusted;
	/** @internal @brief The request arrived with TLS. */
	bool secure;

} HttpGatewayPeer;

/**
 * @internal
 * @brief Makes the headers that a gateway sends to its server for a request.
 *
 * The headers of the connection do not pass, nor the ones that its Connection names, nor the ones with a '_', that
 * some servers read as a '-'. What the request says of its client is replaced, unless its peer is a trusted proxy.
 * The Host, the Content-Length and the Content-Type are of the HTTP client: they are not in the list.
 *
 * @param[in] head the head of the request
 * @param[in] peer who sent it
 * @param[out] headers the headers, http_gateway_headers_end () releases them whatever is returned
 * @return HTTP_GATEWAY_HEADERS_RESULT_DONE, or why the request is refused
 * @since 3.0b-43
 */
CERVER_PRIVATE HttpGatewayHeadersResult http_gateway_headers_request (
	const CerverHttpHead *head, const HttpGatewayPeer *peer, HttpGatewayHeaders *headers
);

/**
 * @internal
 * @brief Makes the headers that a gateway sends to its client for a response.
 *
 * The Content-Length is not in the list: the gateway tells it to the response.
 *
 * @param[in] head the head of the response
 * @param[in] name the name of the gateway in the Via header
 * @param[out] headers the headers, http_gateway_headers_end () releases them whatever is returned
 * @return HTTP_GATEWAY_HEADERS_RESULT_DONE, HTTP_GATEWAY_HEADERS_RESULT_AMBIGUOUS or
 * HTTP_GATEWAY_HEADERS_RESULT_MEMORY
 * @since 3.0b-43
 */
CERVER_PRIVATE HttpGatewayHeadersResult http_gateway_headers_response (
	const CerverHttpHead *head, const char *name, HttpGatewayHeaders *headers
);

/**
 * @internal
 * @brief Gives the next header of a list.
 *
 * @param[in] headers the headers
 * @param[in,out] position where the list is, 0 to start
 * @param[out] name the name
 * @param[out] value the value
 * @return false when there are no more
 * @since 3.0b-43
 */
CERVER_PRIVATE bool http_gateway_headers_next (
	const HttpGatewayHeaders *headers, size_t *position, const char **name, const char **value
);

/**
 * @internal
 * @brief Returns the value of the only Host of a request.
 *
 * @param[in] head the head of the request
 * @return the value, that has no '\0' of its own; one without data for a request without a Host
 * @since 3.0b-43
 */
CERVER_PRIVATE CerverHttpView http_gateway_headers_host (const CerverHttpHead *head);

/**
 * @internal
 * @brief Releases the memory of a list of headers.
 *
 * @param[in,out] headers the headers
 * @since 3.0b-43
 */
CERVER_PRIVATE void http_gateway_headers_end (HttpGatewayHeaders *headers);

#ifdef __cplusplus
}
#endif

#endif
