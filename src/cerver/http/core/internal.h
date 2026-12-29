/**
 * @file http/core/internal.h
 * @internal
 * @brief What the parts of the HttpCerver share and never export: the admin stats, the responses of the errors,
 * and the callbacks of the parser of a request.
 */

#ifndef _CERVER_HTTP_CORE_INTERNAL_H_
#define _CERVER_HTTP_CORE_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include <sys/types.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/system/system.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/parser/http_parser.h"
#include "cerver/http/requests/multipart.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/response.h"

/** @internal @brief The size of the path of a file system of the admin stats, with its terminator. */
#define HTTP_ADMIN_FILE_SYSTEM_STATS_PATH_SIZE				128

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;
struct _HttpEndpoint;
struct _HttpGroup;
struct _HttpRoute;

/**
 * @internal
 * @brief A file system whose stats the admin routes report.
 */
typedef struct HttpAdminFileSystemStats {

	/** @internal @brief The length of #path. */
	size_t path_len;
	/** @internal @brief The path of the file system. */
	char path[HTTP_ADMIN_FILE_SYSTEM_STATS_PATH_SIZE];

	/** @internal @brief Its stats, read when they are requested. */
	FileSystemStats stats;

} HttpAdminFileSystemStats;

/**
 * @internal
 * @brief Allocates the stats of a file system with an empty path.
 *
 * @return the new stats, NULL if they could not be allocated
 */
CERVER_PRIVATE HttpAdminFileSystemStats *http_admin_file_system_stats_new (void);

/**
 * @internal
 * @brief Releases the stats of a file system.
 *
 * @param[in] stats_ptr the stats, they can be NULL
 */
CERVER_PRIVATE void http_admin_file_system_stats_delete (void *stats_ptr);

/**
 * @internal
 * @brief Creates the stats of a file system.
 *
 * @param[in] path the path, truncated to HTTP_ADMIN_FILE_SYSTEM_STATS_PATH_SIZE - 1 characters; it must not be NULL
 * @return the new stats, NULL if they could not be allocated
 */
CERVER_PRIVATE HttpAdminFileSystemStats *http_admin_file_system_stats_create (
	const char *path
);

/**
 * @internal
 * @brief Generates the json of the info of the cerver: its name, its alias, its uptime and its version.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the json, released with free (); NULL on error
 */
CERVER_PRIVATE char *http_cerver_admin_generate_info_json (
	const struct _HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Generates the json of the stats of the routes of the first routes API.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the json, released with free (); NULL on error
 */
CERVER_PRIVATE char *http_cerver_admin_generate_routes_stats_json (
	const struct _HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Generates the json of the stats of the registered file systems.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the json, released with free (); NULL on error
 */
CERVER_PRIVATE char *http_cerver_admin_generate_file_systems_stats_json (
	const struct _HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Generates the json of the states of the registered workers.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the json, released with free (); NULL on error
 */
CERVER_PRIVATE char *http_cerver_admin_generate_workers_json (
	const struct _HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Adds the admin routes as children of a top level route of the first routes API.
 *
 * @param[in] http_cerver the HttpCerver, with its admin settings
 * @param[in,out] top_level_route the route
 * @retval 0 the routes were added
 * @retval 1 a NULL route
 */
CERVER_PRIVATE u8 http_cerver_admin_init (
	const struct _HttpCerver *http_cerver,
	struct _HttpRoute *top_level_route
);

/**
 * @internal
 * @brief Adds the admin routes as endpoints of a group of the routes tree.
 *
 * @param[in] http_cerver the HttpCerver, with its admin settings
 * @param[in,out] group the group
 * @retval 0 the routes were added
 * @retval 1 a NULL group
 */
CERVER_PRIVATE u8 http_cerver_admin_group_init (
	const struct _HttpCerver *http_cerver,
	struct _HttpGroup *group
);

/**
 * @internal
 * @brief Checks if a request is the CORS preflight of an admin route from an allowed origin.
 *
 * It is answered without authentication, because a browser sends no credentials in it, and its body is not used.
 *
 * @param[in] http_receive the receive, with its endpoint and its headers
 * @return true for a preflight, with the admin CORS headers enabled, from the admin origin or, without it, from one
 * of the whitelist
 */
CERVER_PRIVATE bool http_cerver_admin_is_preflight (
	const struct _HttpReceive *http_receive
);

/**
 * @internal
 * @brief Checks if an origin is in the whitelist of the cerver.
 *
 * @param[in] http_cerver the HttpCerver
 * @param[in] origin the origin of a request
 * @return true when it is
 */
CERVER_PRIVATE bool http_response_origin_is_whitelisted (
	const struct _HttpCerver *http_cerver, const String *origin
);

/**
 * @brief Takes a route that has a path.
 *
 * @param[in,out] args the ones of the visit
 * @param[in] node the node of the route, with endpoints
 * @param[in] literal whether the path of the route has no params
 * @param[in] path the path, with the upper and lower case letters of the literals of the route
 * @param[in] path_len the length of the path
 * @return true to stop the visit
 */
typedef bool (*HttpTreeNodeVisit)(
	void *args, const HttpRouteNode *node, const bool literal, const char *path, const size_t path_len
);

/**
 * @brief Visits every route that has a path, without its upper and lower case (ASCII): all of its literals, its
 * params and its wildcards, whatever their methods and their listeners, not only the one that a request uses. The path
 * "/" is never visited, no file has it.
 *
 * @param[in] tree the compiled tree
 * @param[in] original a copy of the path
 * @param[in,out] path the path, that is written as each route has it and is restored after its visit
 * @param[in] path_len the length of the path
 * @param[in] visit takes each route
 * @param[in,out] args the ones of the visit
 * @return true if a visit stopped it
 * @note For the internal methods of cerver.
 */
CERVER_HIDDEN bool http_tree_visit_path (
	const HttpTree *tree, const char *original, char *path, const size_t path_len,
	const HttpTreeNodeVisit visit, void *args
);

/**
 * @internal
 * @brief Returns whether a listener serves an endpoint, with its resolved settings.
 *
 * @param[in] endpoint the endpoint of a compiled tree, it must not be NULL
 * @param[in] listener the listener
 * @return true if its groups did not set a listener, or if they set that one
 */
CERVER_HIDDEN bool http_endpoint_is_served (
	const struct _HttpEndpoint *endpoint, const u32 listener
);

/** @internal @brief The response of the catch all route, created by http_cerver_init (). */
CERVER_HIDDEN HttpResponse *catch_all;

/** @internal @brief The 413 of a body, a header or a part that is too large. */
CERVER_HIDDEN HttpResponse *payload_too_large_error;

/** @internal @brief The 415 of a multi-part request to a route without the modifier for it. */
CERVER_HIDDEN HttpResponse *unsupported_media_type_error;

/** @internal @brief The 414 of a url that is too long. */
CERVER_HIDDEN HttpResponse *uri_too_long_error;

/** @internal @brief The 431 of headers that are too large. */
CERVER_HIDDEN HttpResponse *header_fields_too_large_error;

/** @internal @brief The 408 of a request that did not arrive in time. */
CERVER_HIDDEN HttpResponse *request_timeout_error;

/** @internal @brief The 429 of a limiter, only used without memory for the one with its Retry-After. */
CERVER_HIDDEN HttpResponse *too_many_requests_error;

/** @internal @brief The 503 of a limiter, only used without memory for the one with its Retry-After. */
CERVER_HIDDEN HttpResponse *service_unavailable_error;

/** @internal @brief The 405 of a method that the route does not have. */
CERVER_HIDDEN HttpResponse *method_not_allowed_error;

/** @internal @brief The 501 of a method that cerver does not serve. */
CERVER_HIDDEN HttpResponse *not_implemented_error;

/**
 * @internal
 * @brief Adds the admin routes once, when they are enabled: to the main route (the first route when it has none),
 * or else to the first group of the routes tree.
 *
 * @param[in,out] http_cerver the HttpCerver
 */
CERVER_HIDDEN void http_cerver_init_admin_routes (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Releases a static path, the destroy of the list of the static paths.
 *
 * @param[in] http_static_path_ptr the static path, it can be NULL
 */
CERVER_HIDDEN void http_static_path_delete (void *http_static_path_ptr);

/**
 * @internal
 * @brief Compares two static paths by their path, the comparator of the list of the static paths.
 *
 * @param[in] a the first static path
 * @param[in] b the second static path
 * @return the result of strcmp () of their paths
 */
CERVER_HIDDEN int http_static_path_comparator (const void *a, const void *b);

/**
 * @internal
 * @brief Sends a response before the request was completed and marks the receive with a status, once: a receive
 * that already responded keeps its response and its status.
 *
 * A status of HTTP_RECEIVE_STATUS_LIMIT is counted in the limited requests of the HttpCerver.
 *
 * @param[in,out] http_receive the receive
 * @param[in] response the response that is sent
 * @param[in] status the status of the receive
 * @return always 1, the value that stops the parser
 */
CERVER_HIDDEN int http_receive_reject (
	HttpReceive *http_receive,
	HttpResponse *response, const HttpReceiveStatus status
);

/**
 * @internal
 * @brief Returns whether the request of a receive has a body, after its headers were completed.
 *
 * @param[in] http_receive the receive
 * @return true with a Content-Length that is not 0 or with a chunked body
 */
CERVER_HIDDEN bool http_receive_has_body (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Checks the rates of the limiters of a request, and answers it with 429 when one was exceeded.
 *
 * @param[in,out] http_receive the receive, with its endpoint already selected
 * @return true if the request was rejected
 */
CERVER_HIDDEN bool http_receive_limit_rate (HttpReceive *http_receive);

/**
 * @internal
 * @brief Takes a place for a request in its limiters, and answers it with 503 when one is full.
 *
 * @param[in,out] http_receive the receive, with its endpoint already selected
 * @return true if the request was rejected, and it has no place
 */
CERVER_HIDDEN bool http_receive_limit_concurrent (HttpReceive *http_receive);

/**
 * @internal
 * @brief Gives back the places of a request in its limiters; it does nothing without them.
 *
 * @param[in,out] http_receive the receive
 */
CERVER_HIDDEN void http_receive_limit_release (HttpReceive *http_receive);

/**
 * @internal
 * @brief Returns the first element of the list of the limiters of an HttpCerver.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the element, NULL without limiters or if the list could not be allocated
 */
CERVER_HIDDEN const ListElement *http_cerver_limiters_first (const HttpCerver *http_cerver);

/**
 * @internal
 * @brief Allocates the memory of the limiters of an HttpCerver, when it starts.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @retval 0 every limiter is ready
 * @retval 1 one failed
 */
CERVER_HIDDEN u8 http_cerver_limiters_init (HttpCerver *http_cerver);

/**
 * @internal
 * @brief The most connections of rejected requests that wait for their clients at once. The cerver does not count them
 * with the ones that it handles, so they take up to HTTP_REJECTED_CONNECTIONS + HTTP_REJECTED_ADDED fds more. The oldest
 * one is closed when there is no place for a new one.
 */
#define HTTP_REJECTED_CONNECTIONS				256

/**
 * @internal
 * @brief The most connections that wait for the thread to take them. The thread that handled the request waits for its
 * client by itself when there is no place.
 */
#define HTTP_REJECTED_ADDED						32

/** @internal @brief The most milliseconds, in total, that what a rejected client still sends is read. */
#define HTTP_REJECTED_TIMEOUT					30000

/** @internal @brief The most milliseconds that more data of a rejected client is waited for. */
#define HTTP_REJECTED_IDLE_TIMEOUT				5000

/**
 * @internal
 * @brief The milliseconds of HTTP_RECEIVE_DRAIN_TIMEOUT when the drain of the cerver expired: the wait has to end before
 * the last second of the drain.
 */
#define HTTP_RECEIVE_DRAIN_EXPIRED_MILLISECONDS	(1 << 8)

struct _Socket;

/**
 * @internal
 * @brief The thread that waits for the clients whose requests were rejected before they were sent: it reads what they
 * still send and throws it away, because a close with data that was not read can destroy their response. The threads
 * that handle the requests never wait for them. It starts with the first one.
 */
typedef struct _HttpRejected HttpRejected;

/**
 * @internal
 * @brief Creates what the rejected connections of an HttpCerver need, without its thread.
 *
 * @return the new HttpRejected, NULL on error
 */
CERVER_HIDDEN HttpRejected *http_rejected_create (void);

/**
 * @internal
 * @brief Gives the fd of a connection, whose writes were already shut down, to the thread of the rejected ones.
 *
 * @param[in,out] rejected the rejected connections, it can be NULL
 * @param[in,out] socket the socket of the connection, it has no fd after a success
 * @retval 0 the thread closes it
 * @retval 1 the thread could not start or has no place, or the cerver ends: the socket did not change
 */
CERVER_HIDDEN u8 http_rejected_add (HttpRejected *rejected, struct _Socket *socket);

/**
 * @internal
 * @brief Ends the thread, after waiting for its clients at most HTTP_RECEIVE_DRAIN_TIMEOUT, or
 * HTTP_RECEIVE_DRAIN_EXPIRED_MILLISECONDS when the drain of the cerver already took more than its timeout. A drain that
 * ended just before its timeout can still be followed by the whole wait.
 *
 * @param[in,out] rejected the rejected connections, it can be NULL
 * @param[in] late if the drain of the cerver took more than its timeout
 */
CERVER_HIDDEN void http_rejected_stop (HttpRejected *rejected, const bool late);

/**
 * @internal
 * @brief Stops the thread and releases the rejected connections.
 *
 * @param[in] rejected_ptr the rejected connections, it can be NULL
 */
CERVER_HIDDEN void http_rejected_delete (void *rejected_ptr);

/**
 * @internal
 * @brief Stops the health listener of an HttpCerver, if it is running, and joins its thread.
 *
 * @param[in,out] http_cerver the HttpCerver, it can be NULL
 */
CERVER_HIDDEN void http_cerver_health_stop (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Binds the health listener of an HttpCerver and starts its thread, if it has one.
 *
 * @param[in,out] http_cerver the HttpCerver, it can be NULL
 * @retval 0 it is running or the cerver does not have one
 * @retval 1 it failed to start
 */
CERVER_HIDDEN u8 http_cerver_health_start (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Stops and releases a health listener.
 *
 * @param[in] health_ptr the health listener, it can be NULL
 */
CERVER_HIDDEN void http_health_delete (void *health_ptr);

/**
 * @internal
 * @brief Releases a limiter, the destroy of the list of the limiters.
 *
 * @param[in] limiter_ptr the limiter, it can be NULL
 */
CERVER_HIDDEN void http_limiter_delete (void *limiter_ptr);

/**
 * @internal
 * @brief Parses an IPv4 or an IPv6 address; an IPv4 written as an IPv6 is an IPv4, and the zone is ignored.
 *
 * @param[in] ip the address, it does not need a '\0'
 * @param[in] ip_length its length
 * @param[out] family AF_INET or AF_INET6, it does not change on error
 * @param[out] address the HTTP_PROXY_ADDRESS_SIZE bytes of the address
 * @return true if the address is valid
 */
CERVER_HIDDEN bool http_proxy_address_parse (
	const char *ip, const size_t ip_length, int *family, unsigned char *address
);

/**
 * @internal
 * @brief Marks the response as failed because its handler, or the end of its cerver, aborted the stream, once, and
 * resets the connection at its end when the stream is not chunked.
 *
 * @param[in,out] http_receive the receive
 * @param[in] reason why, for the log
 */
CERVER_HIDDEN void http_receive_response_aborted (HttpReceive *http_receive, const char *reason);

/**
 * @internal
 * @brief Resets a TCP connection without a FIN before it; its socket stays open until the connection is closed.
 *
 * @param[in] sock_fd the fd of the socket
 * @retval 0 the connection was reset
 * @retval 1 the socket could not be disconnected
 */
CERVER_HIDDEN u8 http_receive_connection_reset (const int sock_fd);

/**
 * @internal
 * @brief Empties a buffer of the parser that is reused.
 *
 * @param[in,out] buffer the buffer, it can be NULL
 */
CERVER_HIDDEN void http_receive_buffer_reset (String *buffer);

// what http_query_pairs_parse () returns for a query that was refused
#define HTTP_QUERY_PAIRS_TOO_MANY			2

/**
 * @internal
 * @brief Parses the query of an url into a list of key value pairs, like http_parse_query_into_pairs ().
 *
 * @param[in] first the first character of the query
 * @param[in] last the character after the last one of the query
 * @param[out] pairs the list with the pairs that were added, NULL if it could not be created or the query was refused
 * @retval 0 the list has all the pairs of the query
 * @retval 1 the list or one of its pairs could not be allocated
 * @retval HTTP_QUERY_PAIRS_TOO_MANY the query has more pairs than http_pairs_get_max (), and nothing was created
 */
CERVER_HIDDEN u8 http_query_pairs_parse (
	const char *first, const char *last, DoubleList **pairs
);

/**
 * @internal
 * @brief Closes the url of the request that arrived in pieces, in on_headers_complete.
 *
 * @param[in,out] http_receive the receive
 * @retval 0 the request has its url, and its query when the target has one
 * @retval 1 the url or the query could not be allocated
 */
CERVER_HIDDEN u8 http_receive_close_url (HttpReceive *http_receive);

/**
 * @internal
 * @brief Saves the header whose field and value arrived in pieces, and empties both buffers.
 *
 * @param[in,out] http_receive the receive
 * @return 0 without a field, or the result of saving the header
 */
CERVER_HIDDEN int http_receive_close_header (HttpReceive *http_receive);

/**
 * @internal
 * @brief Adds the bytes of the body that arrived and checks them against the max body size of the request.
 *
 * @param[in,out] http_receive the receive
 * @param[in] length the bytes of the body that arrived
 * @return 0, or the value of the rejection with a 413 (http_receive_reject ()) when the body is too large
 */
CERVER_HIDDEN int http_receive_check_body_size (
	HttpReceive *http_receive, const size_t length
);

/**
 * @internal
 * @brief Returns whether the value of a Content-Type has a mime, compared without case and without its parameters.
 *
 * @param[in] value the value of the Content-Type, it must not be NULL
 * @param[in] mime the mime, its parameters are not compared, it must not be NULL
 * @return true for the mime alone or followed by its parameters
 */
CERVER_HIDDEN bool http_content_type_has_mime (const char *value, const char *mime);

/**
 * @internal
 * @brief Gets the name of a part as a text that can be printed.
 *
 * @param[in] mpart the part
 * @return its name, or "NULL" when it arrived without one
 */
CERVER_HIDDEN const char *http_multi_part_name_text (const MultiPart *mpart);

/**
 * @internal
 * @brief Returns whether a content type is a multipart form.
 *
 * @param[in] content the value of the Content-Type header, it must not be NULL
 * @return true if it starts with `multipart/form-data;`, compared without case
 */
CERVER_HIDDEN bool is_multipart (const char *content);

/**
 * @internal
 * @brief Creates the pool of the multi parts that the HTTP cervers share.
 *
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN unsigned int http_multi_parts_init_pool (void);

/**
 * @internal
 * @brief Releases the pool of the multi parts.
 */
CERVER_HIDDEN void http_multi_parts_end_pool (void);

/**
 * @internal
 * @brief Copies the boundary of a multipart Content-Type header.
 *
 * @param[out] boundary where the boundary is copied
 * @param[in] content_type the value of the header
 * @param[in] content_type_len its length
 * @return 0 on success, 1 when the header does not have a valid boundary
 */
CERVER_HIDDEN unsigned int http_mpart_get_boundary (
	char *boundary,
	const char *content_type, const unsigned int content_type_len
);

/**
 * @internal
 * @brief Answers a request with the response of the catch all route.
 *
 * @param[in] http_receive the receive
 * @param[in] request the request
 */
CERVER_HIDDEN void http_receive_handle_default_route (
	const HttpReceive *http_receive, const HttpRequest *request
);

/**
 * @internal
 * @brief Answers a request whose route was not found with a 404.
 *
 * @param[in] http_receive the receive
 * @param[in] request the request
 */
CERVER_HIDDEN void http_receive_handle_not_found_route (
	const HttpReceive *http_receive, const HttpRequest *request
);

/**
 * @internal
 * @brief Creates the multipart parser of a request with the boundary of its Content-Type, the list of its parts,
 * and the directory of its uploads.
 *
 * @param[in,out] http_receive the receive
 * @param[in] boundary the boundary
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN int http_receive_init_mpart_parser (
	HttpReceive *http_receive,
	const char *boundary
);

/**
 * @internal
 * @brief Gives the bytes of a recv () to the parser of the receive.
 *
 * @param[in,out] http_receive the receive
 * @param[in] rc the bytes that were received
 * @param[in] packet_buffer the buffer with the bytes
 */
CERVER_HIDDEN void http_receive_handle (
	HttpReceive *http_receive,
	ssize_t rc, char *packet_buffer
);

/**
 * @internal
 * @brief The `on_url` callback of the parser of a request: a piece of the url, closed in on_headers_complete.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length its length
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_url (
	http_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The `on_header_field` callback: a piece of the field of a header, a new field closes the previous header.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length its length
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_header_field (
	http_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The `on_header_value` callback: a piece of the value of a header.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length its length
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_header_value (
	http_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The `on_body` callback of a request that is not a multipart form.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece of the body
 * @param[in] length its length
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_body (
	http_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The `on_part_data_begin` callback of the multipart parser: a new part starts.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_part_data_begin (
	multipart_parser *parser
);

/**
 * @internal
 * @brief The `on_header_field` callback of the multipart parser.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @param[in] at the piece of the field
 * @param[in] length its length
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_header_field (
	multipart_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The `on_header_value` callback of the multipart parser.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @param[in] at the piece of the value
 * @param[in] length its length
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_header_value (
	multipart_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The `on_headers_complete` callback of the multipart parser: the headers of a part ended.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_headers_completed (multipart_parser *parser);

/**
 * @internal
 * @brief The `on_part_data` callback of the multipart parser: a piece of the data of a part.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length its length
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_data (
	multipart_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The `on_part_data_end` callback of the multipart parser: a part ended.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_data_end (multipart_parser *parser);

/**
 * @internal
 * @brief The `on_body` callback of a multipart form: it gives the body to the multipart parser.
 *
 * @param[in] parser the parser of the request, its data is the receive
 * @param[in] at the piece of the body
 * @param[in] length its length
 * @return 0 to go on, other value to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_body (
	http_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief Resets a multi part and returns it to the pool, the destroy of the list of the parts of a request.
 *
 * @param[in] multi_part_ptr the multi part, it can be NULL
 */
CERVER_HIDDEN void http_multi_parts_return (void *multi_part_ptr);

/**
 * @internal
 * @brief Compiles the header of a response with the default headers of an HttpCerver, the one of its request.
 *
 * http_response_compile_header () compiles it without them: the cerver that sends it adds its own ones.
 *
 * @param[in,out] response the response, it must not be NULL
 * @param[in] http_cerver the cerver of the request; NULL for none of the default headers
 */
CERVER_HIDDEN void http_response_compile_header_with_cerver (
	HttpResponse *response, const HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Works like http_response_compile (), with the default headers of an HttpCerver, the one of its request.
 *
 * @param[in,out] response the response, it can be NULL
 * @param[in] http_cerver the cerver of the request; NULL for none of the default headers
 * @retval 0 the response was compiled
 * @retval 1 a NULL response or its buffer could not be allocated
 */
CERVER_HIDDEN u8 http_response_compile_with_cerver (
	HttpResponse *response, const HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Checks if a routes tree has all of its lists: a cerver without memory for one of them does not start.
 *
 * @param[in] tree the tree, it can be NULL
 * @return true if it has them
 */
CERVER_HIDDEN bool http_tree_is_complete (const struct _HttpTree *tree);

#ifdef __cplusplus
}
#endif

#endif
