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

#include "cerver/http/clients/client.h"
#include "cerver/http/core/context.h"
#include "cerver/http/gateway/gateway.h"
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

/** @internal @brief The most servers of a gateway: one bit of a word for each one. */
#define HTTP_GATEWAY_MAX_SERVERS			64

/** @internal @brief The most weight of a server. */
#define HTTP_GATEWAY_MAX_WEIGHT				100

/** @internal @brief The failures in a row that take a server out. */
#define HTTP_GATEWAY_SERVER_FAILURES		3

/** @internal @brief The milliseconds that a server is out before a request tries it. */
#define HTTP_GATEWAY_SERVER_OUT_TIME		10000

/**
 * @internal
 * @brief Whether a server takes requests.
 *
 * @since 3.0b-43
 */
typedef enum HttpGatewayServerState {

	/** @internal @brief It takes requests. */
	HTTP_GATEWAY_SERVER_STATE_IN		= 0,
	/** @internal @brief It failed, it takes none until its time ends. */
	HTTP_GATEWAY_SERVER_STATE_OUT		= 1,
	/** @internal @brief One request is trying it, and it takes no other. */
	HTTP_GATEWAY_SERVER_STATE_TRIAL		= 2

} HttpGatewayServerState;

/**
 * @internal
 * @brief How a request to a server ended.
 *
 * @since 3.0b-43
 */
typedef enum HttpGatewayServerResult {

	/** @internal @brief The server answered, whatever its status. */
	HTTP_GATEWAY_SERVER_RESULT_ANSWERED	= 0,
	/** @internal @brief The server did not connect, did not answer in time, or ended without a response. */
	HTTP_GATEWAY_SERVER_RESULT_FAILED	= 1,
	/** @internal @brief The request ended for a reason that says nothing of the server, as a client that left. */
	HTTP_GATEWAY_SERVER_RESULT_DROPPED	= 2

} HttpGatewayServerResult;

/**
 * @internal
 * @brief The health and the load of a server. Every event loop uses them, without a lock.
 *
 * @since 3.0b-43
 */
typedef struct HttpGatewayServer {

	/** @internal @brief Its part of the requests, set before the first one. */
	unsigned int weight;

	/** @internal @brief The requests that it has now; atomic. */
	unsigned int n_active;

	/** @internal @brief The failures since its last response; atomic. */
	unsigned int n_failures;

	/** @internal @brief A value of HttpGatewayServerState; atomic. */
	unsigned int state;

	/** @internal @brief When a request can try it, also instead of one that takes too long, in milliseconds; atomic. */
	u64 out_until;

	/** @internal @brief When it came back the last time: what started before does not take it out; atomic. */
	u64 in_since;

} HttpGatewayServer;

/**
 * @internal
 * @brief Chooses the server of a request and counts the request in it.
 *
 * A server whose time out ended takes one request, that tries it. Without one, two servers are taken at random, by
 * their weight, and the one with less requests for its weight gets it.
 *
 * @param[in,out] servers the servers
 * @param[in] n_servers how many, up to #HTTP_GATEWAY_MAX_SERVERS
 * @param[in] now the time in milliseconds, of a clock that never goes back
 * @param[in] random a random value
 * @param[out] is_trial whether the request tries a server that was out
 * @return the index of the server, that http_gateway_server_end () must be called for once; n_servers when none takes
 * requests
 * @since 3.0b-43
 */
CERVER_PRIVATE unsigned int http_gateway_servers_choose (
	HttpGatewayServer *servers, const unsigned int n_servers,
	const u64 now, const u64 random, bool *is_trial
);

/**
 * @internal
 * @brief The head of a response arrived: the server works, and one that was tried takes requests again. The request is
 * still in it until http_gateway_server_end (), that is told then that it is not a trial.
 *
 * @param[in,out] server the server
 * @param[in] is_trial what http_gateway_servers_choose () said of the request
 * @param[in] now the time in milliseconds
 * @since 3.0b-43
 */
CERVER_PRIVATE void http_gateway_server_answered (HttpGatewayServer *server, const bool is_trial, const u64 now);

/**
 * @internal
 * @brief Ends a request in its server.
 *
 * @param[in,out] server the server
 * @param[in] result how the request ended
 * @param[in] is_trial what http_gateway_servers_choose () said of the request
 * @param[in] started the time when the server was chosen
 * @param[in] now the time in milliseconds
 * @since 3.0b-43
 */
CERVER_PRIVATE void http_gateway_server_end (
	HttpGatewayServer *server, const HttpGatewayServerResult result, const bool is_trial,
	const u64 started, const u64 now
);

/**
 * @internal
 * @brief A server of a gateway: where it is and the HTTP client that calls it.
 *
 * Each one has its own client: its names, its connections and its limits are not of the others.
 *
 * @since 3.0b-43
 */
typedef struct HttpGatewayTarget {

	/** @internal @brief Its url, without a path. */
	char *url;
	/** @internal @brief The bytes of #url. */
	size_t url_length;

	/** @internal @brief Its client. */
	CerverHttpClient *client;

} HttpGatewayTarget;

/**
 * @internal
 * @brief A gateway. Only #servers and #random change after its cerver starts.
 *
 * @since 3.0b-43
 */
struct _CerverHttpGateway {

	/** @internal @brief The HTTP cerver that owns it. */
	struct _HttpCerver *http_cerver;
	/** @internal @brief The group of its routes. */
	CerverHttpGroup *group;

	/** @internal @brief Its name in the Via header: random, so it finds a request that comes back. */
	char name[HTTP_GATEWAY_NAME_SIZE];

	/** @internal @brief The state of a sequence of random values; atomic. */
	u64 random;

	/** @internal @brief Its servers, and where each one is in the same position. */
	HttpGatewayServer servers[HTTP_GATEWAY_MAX_SERVERS];
	HttpGatewayTarget targets[HTTP_GATEWAY_MAX_SERVERS];
	/** @internal @brief How many. */
	unsigned int n_servers;

	/** @internal @brief What each client gets when the cerver starts. */
	u32 connect_timeout;
	u32 idle_timeout;
	unsigned int max_connections;
	CerverHttpClientHttp2 http2;

	/** @internal @brief The servers get the Host of the request. */
	bool keep_host;

};

/**
 * @internal
 * @brief Gives each client of the gateways of a cerver its settings, before the first request.
 *
 * @param[in,out] http_cerver the HTTP cerver, that starts
 * @retval 0 the gateways are ready, or there are none
 * @retval 1 a gateway has no servers, or its cerver has no event loops
 * @since 3.0b-43
 */
CERVER_HIDDEN unsigned int http_gateways_init (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Releases a gateway and its clients.
 *
 * @param[in] gateway_ptr the gateway, of a cerver whose event loops ended; it can be NULL
 * @since 3.0b-43
 */
CERVER_HIDDEN void http_gateway_delete (void *gateway_ptr);

/**
 * @internal
 * @brief The handler of the routes of a gateway: the request is sent to one of its servers, and it waits without a
 * thread.
 *
 * @param[in,out] context the context of the request
 * @since 3.0b-43
 */
CERVER_HIDDEN void http_gateway_handler (CerverHttpContext *context);

#ifdef __cplusplus
}
#endif

#endif
