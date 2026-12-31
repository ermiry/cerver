/**
 * @file http/core/internal.h
 * @internal
 * @brief What the parts of the HttpCerver share and never export: the admin stats, the custom headers, the
 * responses of the errors, and the callbacks of the parsers of a request.
 */

#ifndef _CERVER_HTTP_CORE_INTERNAL_H_
#define _CERVER_HTTP_CORE_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <sys/types.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/types.h"
#include "cerver/system/system.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/pool.h"
#include "cerver/http/core/types.h"
#include "cerver/http/parser/parser.h"
#include "cerver/http/requests/multipart.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/routes/internal.h"
#include "cerver/http/routes/tree.h"

#include "cerver/json/json.h"
#include "cerver/json/writer.h"

#include "cerver/threads/thpool.h"

/** @internal @brief The size of the path of a file system of the admin stats, with its terminator. */
#define HTTP_ADMIN_FILE_SYSTEM_STATS_PATH_SIZE				128

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _HttpCerver;
struct _HttpGroup;

/**
 * @internal
 * @brief Writes a member of an object with a string, when the string can be written.
 *
 * A member whose string is NULL or is not UTF-8 is left out, key and value: the writer stays without an error and
 * the rest of the text is written, as the json of the stats and of the routes always was.
 *
 * @param[in,out] writer the writer, with an object open
 * @param[in] key the key of the member, a literal of cerver
 * @param[in] value the string, with its terminator; NULL leaves the member out
 */
CERVER_HIDDEN void http_json_member_string (
	CerverJsonWriter *writer, const char *key, const char *value
);

/**
 * @internal
 * @brief Writes a member of an object with an integer.
 *
 * @param[in,out] writer the writer, with an object open
 * @param[in] key the key of the member
 * @param[in] value the integer
 */
CERVER_HIDDEN void http_json_member_integer (
	CerverJsonWriter *writer, const char *key, const i64 value
);

/**
 * @internal
 * @brief Writes a member of an object with a real, when the real can be written.
 *
 * A member whose real is a NaN or an infinite is left out, key and value, like a string that is not UTF-8.
 *
 * @param[in,out] writer the writer, with an object open
 * @param[in] key the key of the member
 * @param[in] value the real
 */
CERVER_HIDDEN void http_json_member_real (
	CerverJsonWriter *writer, const char *key, const double value
);

/**
 * @internal
 * @brief Writes a member of an object with a boolean.
 *
 * @param[in,out] writer the writer, with an object open
 * @param[in] key the key of the member
 * @param[in] value the boolean
 */
CERVER_HIDDEN void http_json_member_boolean (
	CerverJsonWriter *writer, const char *key, const bool value
);

/**
 * @internal
 * @brief A method that writes a json text with a writer.
 *
 * @param[in,out] writer the writer
 * @param[in] data what the text is written from
 */
typedef void (*HttpJsonWrite) (CerverJsonWriter *writer, const void *data);

/**
 * @internal
 * @brief Writes a json text into memory of its own.
 *
 * The text is written once, in an arena that grows with it, and copied.
 *
 * @param[in] write the method that writes the text
 * @param[in] data what the text is written from, the data of the method
 * @return the text with its terminator, released with free (); NULL when the text could not be written (see
 * cerver_json_writer_end ()) or without memory
 */
CERVER_HIDDEN char *http_json_generate (
	const HttpJsonWrite write, const void *data
);

/**
 * @internal
 * @brief A pool of threads of an HTTP cerver (http/core/pool.h).
 *
 * The default pool, the first one of its cerver, is the thpool of the cerver: it takes its threads, its queue, its
 * policy and its wait from the cerver, and the cerver starts it and releases it.
 */
struct HttpPool {

	/** @internal @brief The name of the pool. */
	char name[HTTP_POOL_NAME_SIZE];
	/** @internal @brief Its position in the pools of its cerver, 0 for the default one. */
	unsigned int index;
	/**
	 * @internal
	 * @brief The pool of the event loops (#HTTP_POOL_LOOP_NAME): it has no threads, the loop of a request handles
	 * it; it is not one of the pools of its cerver.
	 *
	 * @since 3.0b-11
	 */
	bool in_loop;

	/** @internal @brief The HTTP cerver of the pool. */
	struct _HttpCerver *http_cerver;

	/** @internal @brief The threads of the pool. */
	unsigned int n_threads;
	/** @internal @brief The size of its queue, 0 for the default of the thpool. */
	unsigned int queue_size;

	/** @internal @brief The policy of the pool was set, without it the pool uses the one of its cerver. */
	bool policy_configured;
	/** @internal @brief What the pool does with a request when its queue is full. */
	CerverOverloadPolicy overload_policy;

	/** @internal @brief The wait of the pool was set, without it the pool uses the one of its cerver. */
	bool wait_configured;
	/** @internal @brief The seconds that a request waits for a place in the pool. */
	unsigned int wait_timeout;

	/** @internal @brief The thpool: the one of the cerver for the default pool, its own for the others; NULL until the cerver starts. */
	Thpool *thpool;
	/** @internal @brief The pool created its thpool and releases it. */
	bool owns_thpool;

	/** @internal @brief The queue of a pool whose requests are taken by the threads of the application, NULL for the others. */
	struct HttpExternalQueue *external;
	/** @internal @brief The seconds that a request waits in that queue, 0 for no limit. */
	unsigned int queue_timeout;

	/** @internal @brief Every request that waited in its event loop for a place in the pool; atomic. */
	u64 n_parked;
	/** @internal @brief Every request that was answered with 503 because the pool had no place for it, or an external one had no thread, at once or when its wait ended; atomic. */
	u64 n_unavailable;

	/**
	 * @internal
	 * @brief The requests that stopped waiting in their event loop for a place in the pool (they got it, their wait
	 * ended, or the cerver stopped) by the time that they waited, in buckets of up to 2^i ms like the histograms of
	 * a thpool; atomic.
	 *
	 * @since 3.0b-10
	 */
	u64 parked_histogram[THPOOL_HISTOGRAM_BUCKETS];
	/** @internal @brief The microseconds that those requests waited; atomic. */
	u64 parked_total_microseconds;

};

/**
 * @internal
 * @brief Creates the default pool of an HTTP cerver, when it is created.
 *
 * @param[in,out] http_cerver the HTTP cerver
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN unsigned int cerver_http_pools_create (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Releases the pools of an HTTP cerver, their threads must have ended.
 *
 * @param[in,out] http_cerver the HTTP cerver
 */
CERVER_HIDDEN void cerver_http_pools_delete (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Starts the pools of an HTTP cerver when it starts: the default one takes the thpool of the cerver, and
 * the others create their own with CERVER_HANDLER_TYPE_EVENTS; with another handler type they are not started and
 * a warning is logged.
 *
 * @param[in,out] http_cerver the HTTP cerver
 * @return 0 on success, 1 when the thpool of a pool could not be started
 */
CERVER_HIDDEN unsigned int cerver_http_pools_start (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Drains the named pools of an HTTP cerver, like the cerver drains its thpool (thpool_drain ()); the pools
 * share the deadline.
 *
 * A pool whose turn comes when the deadline passed does not wait: it stops taking jobs, rejects the ones that it
 * has queued and it is counted when it was not idle.
 *
 * @param[in,out] http_cerver the HTTP cerver
 * @param[in] run_queued true to run the jobs that wait in their queues, false to drop them
 * @param[in] deadline the milliseconds of event_clock_milliseconds () when the drain ends,
 * #EVENT_LOOP_GROUP_NO_DEADLINE waits until every job has finished
 * @return the pools that still had threads working or jobs queued when the time ended, 0 when every pool was drained
 */
CERVER_HIDDEN unsigned int cerver_http_pools_drain (
	struct _HttpCerver *http_cerver, const bool run_queued, const u64 deadline
);

/**
 * @internal
 * @brief Ends the threads of the named pools of an HTTP cerver and releases their thpools, after they were drained.
 *
 * @param[in,out] http_cerver the HTTP cerver
 */
CERVER_HIDDEN void cerver_http_pools_end (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Closes the external pools of an HTTP cerver and drops the requests that wait in them, without a wait.
 *
 * @param[in,out] http_cerver the HTTP cerver
 */
CERVER_HIDDEN void cerver_http_pools_reject_external (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Returns the threads of the named pools of an HTTP cerver that are running a job.
 *
 * @param[in] http_cerver the HTTP cerver
 * @return the threads
 */
CERVER_HIDDEN unsigned int cerver_http_pools_working (const struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Returns the jobs that wait in the queues of the named pools of an HTTP cerver.
 *
 * @param[in] http_cerver the HTTP cerver
 * @return the jobs
 */
CERVER_HIDDEN unsigned int cerver_http_pools_queued (const struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Counts a connection that ended by the requests that it handled (HttpCerver::connection_requests).
 *
 * The owner of the connection calls it once, when the connection ends: its event loop or the thread that had it.
 * A connection of a thread that goes back to the thpool to wait for its next request has not ended.
 *
 * @param[in,out] http_cerver the HTTP cerver, NULL does nothing
 * @param[in] n_requests the requests that the connection handled, a connection without one is not counted
 * @threadsafety Any thread, the counters are atomic.
 */
CERVER_HIDDEN void cerver_http_connection_ended (struct _HttpCerver *http_cerver, const size_t n_requests);

/**
 * @internal
 * @brief Returns what a pool does when its queue is full: its own policy, or the one of the cerver.
 *
 * @param[in] cerver the cerver
 * @param[in] pool the pool, NULL for the default one
 * @return the policy
 */
CERVER_PRIVATE CerverOverloadPolicy cerver_http_pool_overload_policy (
	const struct _Cerver *cerver, const struct HttpPool *pool
);

/**
 * @internal
 * @brief Returns the seconds that a request waits for a place in a pool: its own wait, or the one of the cerver.
 *
 * @param[in] cerver the cerver
 * @param[in] pool the pool, NULL for the default one
 * @return the seconds
 */
CERVER_PRIVATE unsigned int cerver_http_pool_wait_timeout (
	const struct _Cerver *cerver, const struct HttpPool *pool
);

/**
 * @internal
 * @brief Counts a request that stopped waiting in its event loop for a place in a pool, with the time that it waited.
 *
 * @param[in,out] pool the pool, nothing is done with NULL
 * @param[in] milliseconds the time that it waited
 * @threadsafety Safe from any thread, it only uses atomic operations.
 * @since 3.0b-10
 */
CERVER_HIDDEN void cerver_http_pool_parked_count (struct HttpPool *pool, const u64 milliseconds);

struct Arena;
struct KeyValuePair;

/**
 * @internal
 * @brief Parses the query of an url into an array of key value pairs in an arena, like
 * http_parse_query_into_pairs () does into a list: the pairs, their keys and their values are released with it.
 *
 * @param[in,out] arena the arena
 * @param[in] first the first character of the query
 * @param[in] last the character after the last one of the query
 * @param[out] n_pairs the pairs
 * @param[out] refused the query has more pairs than cerver_http_pairs_get_max (): nothing was reserved for them; it
 * can be NULL
 * @return the pairs, also when there are none; NULL when one of them could not be allocated, and for a query that
 * was refused
 * @since 3.0b-10
 */
CERVER_HIDDEN struct KeyValuePair *cerver_http_query_pairs_arena (
	struct Arena *arena, const char *first, const char *last, size_t *n_pairs, bool *refused
);

/**
 * @internal
 * @brief Returns the value of the first pair of an array with a key.
 *
 * @param[in] pairs the pairs, from cerver_http_query_pairs_arena ()
 * @param[in] n_pairs the pairs
 * @param[in] key the key
 * @return the value, that belongs to the pair; NULL for a NULL argument or a missing key
 * @since 3.0b-10
 */
CERVER_HIDDEN const String *cerver_http_query_pairs_find (
	const struct KeyValuePair *pairs, const size_t n_pairs, const char *key
);

/**
 * @internal
 * @brief Creates a list of KeyValuePair with a copy of each pair of an array.
 *
 * @param[in] pairs the pairs, from cerver_http_query_pairs_arena ()
 * @param[in] n_pairs the pairs
 * @return the list, released with dlist_delete (); NULL without pairs or without memory
 * @since 3.0b-10
 */
CERVER_HIDDEN DoubleList *cerver_http_query_pairs_list (const struct KeyValuePair *pairs, const size_t n_pairs);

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
CERVER_PRIVATE char *cerver_http_admin_generate_info_json (
	const struct _HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Generates the json of the stats of the routes: the ones of each endpoint and the ones of the cerver.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the json, released with free (); NULL on error
 */
CERVER_PRIVATE char *cerver_http_admin_generate_routes_stats_json (
	const struct _HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Generates the json of the stats of the registered file systems.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the json, released with free (); NULL on error
 */
CERVER_PRIVATE char *cerver_http_admin_generate_file_systems_stats_json (
	const struct _HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Generates the json of the states of the registered workers.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the json, released with free (); NULL on error
 */
CERVER_PRIVATE char *cerver_http_admin_generate_workers_json (
	const struct _HttpCerver *http_cerver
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
CERVER_PRIVATE u8 cerver_http_admin_group_init (
	const struct _HttpCerver *http_cerver,
	struct _HttpGroup *group
);

/**
 * @internal
 * @brief Creates a custom header with an empty value in an arena.
 *
 * @param[in] arena the arena of the request
 * @param[in] header the name of the header
 * @param[in] header_len the length of the name
 * @return the new custom header, NULL on error
 */
CERVER_PRIVATE HttpCustomHeader *http_custom_header_create (
	struct Arena *arena, const char *header, const size_t header_len
);

/**
 * @internal
 * @brief Sets the value of a custom header, a new string in the arena.
 *
 * @param[in] arena the arena of the request
 * @param[in,out] custom_header the custom header
 * @param[in] value the value
 * @param[in] value_len the length of the value
 * @retval 0 the value was set
 * @retval 1 the string could not be created
 */
CERVER_PRIVATE unsigned int http_custom_header_set_value (
	struct Arena *arena, HttpCustomHeader *custom_header,
	const char *value, const size_t value_len
);

/** @internal @brief The response of the catch all route, created by the first HTTP cerver. */
CERVER_HIDDEN HttpResponse *catch_all;

/** @internal @brief The 413 response. */
CERVER_HIDDEN HttpResponse *payload_too_large_error;

/**
 * @internal
 * @brief Returns whether an origin is one of the endpoint of a request, of its groups or of the whitelist of its cerver.
 *
 * @param[in] http_receive the receive
 * @param[in] origin the origin
 * @return true when it is
 */
CERVER_HIDDEN bool http_response_origin_is_whitelisted (
	const struct _HttpReceive *http_receive, const char *origin
);

/**
 * @internal
 * @brief Returns whether a request is the CORS preflight of an admin route from an allowed origin.
 *
 * It is answered without authentication, because a browser sends no credentials in it, and its body is not used.
 *
 * @param[in] http_receive the receive, with its endpoint and its headers
 * @return true for a preflight, with the admin CORS headers enabled, from the admin origin or, without it, from one of
 * the whitelist
 */
CERVER_HIDDEN bool cerver_http_admin_is_preflight (const struct _HttpReceive *http_receive);

/** @internal @brief The 415 of a multi-part request to a route that does not take them. */
CERVER_HIDDEN HttpResponse *unsupported_media_type_error;
/** @internal @brief The 414 response. */
CERVER_HIDDEN HttpResponse *uri_too_long_error;
/** @internal @brief The 431 response. */
CERVER_HIDDEN HttpResponse *header_fields_too_large_error;
/** @internal @brief The 429 of a limiter, only used without memory for the one with its Retry-After. */
CERVER_HIDDEN HttpResponse *too_many_requests_error;

/** @internal @brief The 503 of a limiter, only used without memory for the one with its Retry-After. */
CERVER_HIDDEN HttpResponse *service_unavailable_error;

/** @internal @brief The 408 response. */
CERVER_HIDDEN HttpResponse *request_timeout_error;
/** @internal @brief The 405 response. */
CERVER_HIDDEN HttpResponse *method_not_allowed_error;
/** @internal @brief The 501 response. */
CERVER_HIDDEN HttpResponse *not_implemented_error;
/** @internal @brief The 505 response. */
CERVER_HIDDEN HttpResponse *http_version_not_supported_error;

/** @internal @brief The 426 response of a request that has to upgrade to a WebSocket. */
CERVER_HIDDEN HttpResponse *upgrade_required_error;
/** @internal @brief The 403 response. */
CERVER_HIDDEN HttpResponse *forbidden_error;
/** @internal @brief The 425 response of a request that came in the early data of its client. */
CERVER_HIDDEN HttpResponse *too_early_error;
/** @internal @brief The 421 response of a request for a host that the certificate of its connection does not have. */
CERVER_HIDDEN HttpResponse *misdirected_error;
/** @internal @brief The 503 response of a WebSocket that the cerver can not take. */
CERVER_HIDDEN HttpResponse *web_socket_unavailable_error;

/**
 * @internal
 * @brief The 503 response of the ready route of a cerver that can not take a request, with its Retry-After; it
 * does not close its connection like the one of a request that was rejected.
 */
CERVER_HIDDEN HttpResponse *not_ready_error;

/**
 * @internal
 * @brief Keeps the memory of a string but empties its contents.
 *
 * @param[in,out] buffer the string, it can be NULL
 */
static inline void http_receive_buffer_reset (String *buffer) {

	if (buffer) {
		buffer->len = 0;
		if (buffer->str) buffer->str[0] = '\0';
	}

}

/** @internal @brief What a part of the receive returns when it stops the request, because it rejected it or because its client is gone. */
#define HTTP_RECEIVE_PARSER_STOP			1

/**
 * @internal
 * @brief The value that a part of the receive returns: the request stops when it was rejected or its client is gone.
 *
 * @param[in] rejected not 0 when the request was rejected or its client is gone
 * @return #HTTP_RECEIVE_PARSER_STOP or 0
 */
static inline int http_receive_parser_result (const int rejected) {

	return rejected ? HTTP_RECEIVE_PARSER_STOP : 0;

}

/**
 * @internal
 * @brief What the bytes that a receive read did to its request.
 */
typedef enum HttpReceiveParse {

	/** @internal @brief Every byte was read, the request is not complete. */
	HTTP_RECEIVE_PARSE_MORE			= 0,
	/** @internal @brief The request stopped: it was complete and handled, or it waits for a thread of the pool. */
	HTTP_RECEIVE_PARSE_PAUSED		= 1,
	/** @internal @brief The request was an upgrade: the bytes after it belong to its new protocol. */
	HTTP_RECEIVE_PARSE_UPGRADE		= 2,
	/** @internal @brief The request was not valid, it was rejected or its client is gone. */
	HTTP_RECEIVE_PARSE_ERROR		= 3

} HttpReceiveParse;

/** @internal @brief How the array of the fields of a receive grows for a request with more of them than it takes. */
#define HTTP_RECEIVE_FIELDS_GROWTH			2

/**
 * @internal
 * @brief Adds the admin routes to the routes, only once, when they are enabled.
 *
 * @param[in,out] http_cerver the HttpCerver
 */
CERVER_HIDDEN void cerver_http_init_admin_routes (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Releases a static path.
 *
 * @param[in] http_static_path_ptr the static path, it can be NULL
 */
CERVER_HIDDEN void cerver_http_static_path_delete (void *http_static_path_ptr);

/**
 * @internal
 * @brief Compares two static paths by their paths.
 *
 * @param[in] a the first static path
 * @param[in] b the second static path
 * @return the result of strcmp () of their paths
 */
CERVER_HIDDEN int cerver_http_static_path_comparator (const void *a, const void *b);

/**
 * @internal
 * @brief Binds the health listener of a cerver and starts its thread, if it has one.
 *
 * @param[in,out] http_cerver the cerver, it can be NULL
 * @retval 0 it is running or the cerver does not have one
 * @retval 1 it failed to start
 */
CERVER_PRIVATE u8 cerver_http_health_start (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Stops the health listener of a cerver, if it is running, and joins its thread.
 *
 * @param[in,out] http_cerver the cerver, it can be NULL
 */
CERVER_PRIVATE void cerver_http_health_stop (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Stops and releases a health listener.
 *
 * @param[in] health_ptr the health listener, it can be NULL
 */
CERVER_PRIVATE void http_health_delete (void *health_ptr);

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
CERVER_HIDDEN bool cerver_http_proxy_address_parse (
	const char *ip, const size_t ip_length, int *family, unsigned char *address
);

/**
 * @internal
 * @brief Answers a request that is rejected, once: it sends the response and sets the status of the receive.
 *
 * @param[in,out] http_receive the receive
 * @param[in] response the response
 * @param[in] status the new status; HTTP_RECEIVE_STATUS_LIMIT also counts a limited request
 * @return always 1, so a parser callback stops
 */
CERVER_HIDDEN int http_receive_reject (
	HttpReceive *http_receive,
	HttpResponse *response, const HttpReceiveStatus status
);

/**
 * @internal
 * @brief The bytes that the body of the request of a stream of HTTP/2 took in the arena of its request: the text
 * of the parts of a multipart. Every allocation counts, also the ones that a text left behind when it grew.
 *
 * @param[in] http_receive the receive
 * @return the bytes, 0 for a request that did not choose how its body is handled yet
 */
CERVER_HIDDEN size_t http_receive_buffered_arena (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Checks if more bytes in the arena of the request of a stream of HTTP/2 pass the limit of its cerver for
 * the memory of the bodies of a connection (Http2Settings::max_buffered_size).
 *
 * @param[in] http_receive the receive
 * @param[in] length the bytes to add
 * @return true when they pass it, false for a request that did not come in a stream or without a limit
 */
CERVER_HIDDEN bool http_receive_arena_is_over_buffer (const HttpReceive *http_receive, const size_t length);

/**
 * @internal
 * @brief Adds bytes to the body of the request and rejects it with 413 when it exceeds its limit.
 *
 * @param[in,out] http_receive the receive
 * @param[in] length the bytes
 * @return 0 while it is below the limit, 1 when it was rejected
 */
CERVER_HIDDEN int http_receive_check_body_size (
	HttpReceive *http_receive, const size_t length
);

/**
 * @internal
 * @brief Makes the request of a head that the parser completed: the head is copied once to the memory of the
 * request, and its target and its fields are the strings of the request over that copy.
 *
 * @param[in,out] http_receive the receive
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP when the request was rejected
 */
CERVER_HIDDEN int http_receive_head_complete (HttpReceive *http_receive);

/**
 * @internal
 * @brief Answers a request that the parser rejected: 414 for a target too long, 431 for headers too large, 505 for
 * a version that is not served, 501 for a method that is not implemented and 400 for anything else.
 *
 * @param[in,out] http_receive the receive
 */
CERVER_HIDDEN void http_receive_parser_rejected (HttpReceive *http_receive);

/**
 * @internal
 * @brief Takes a piece of a body that is not multipart: it is saved in the body of the request.
 *
 * @param[in,out] http_receive the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the request
 */
CERVER_HIDDEN int http_receive_handle_body (
	HttpReceive *http_receive, const char *at, size_t length
);

/**
 * @internal
 * @brief Returns whether a content type starts with the one of a multipart form.
 *
 * @param[in] content the value of the Content-Type, it must not be NULL
 * @return true for a multipart form
 */
CERVER_HIDDEN bool is_multipart (const char *content);

/**
 * @internal
 * @brief Returns whether the route of a request takes multi-part requests.
 *
 * @param[in] http_receive the receive, with its endpoint
 * @return true with HTTP_ROUTE_MODIFIER_MULTI_PART or with handlers of its own for the parts
 */
CERVER_HIDDEN bool http_receive_takes_multi_part (const struct _HttpReceive *http_receive);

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
 * @brief Creates the pool of the multi-parts that every HTTP cerver of the process shares, with
 * #CERVER_HTTP_MULTI_PARTS_POOL_INIT multi-parts.
 *
 * @retval 0 the pool is ready
 * @retval 1 it could not be created
 */
CERVER_HIDDEN unsigned int http_multi_parts_init_pool (void);

/**
 * @internal
 * @brief Releases the pool of the multi-parts.
 */
CERVER_HIDDEN void http_multi_parts_end_pool (void);

/**
 * @internal
 * @brief Gives a multi-part back to its pool.
 *
 * @param[in] multi_part_ptr the multi-part
 */
CERVER_HIDDEN void http_multi_parts_return (void *multi_part_ptr);

/**
 * @internal
 * @brief Copies the boundary of a multipart Content-Type, with its leading "--".
 *
 * @param[out] boundary the buffer of HTTP_MULTI_PART_BOUNDARY_MAX_SIZE bytes; a longer boundary is truncated
 * @param[in] content_type the value of the Content-Type
 * @param[in] content_type_len its length
 * @retval 0 the boundary was copied
 * @retval 1 the Content-Type has no boundary
 */
CERVER_HIDDEN unsigned int http_mpart_get_boundary (
	char *boundary,
	const char *content_type, const unsigned int content_type_len
);

/**
 * @internal
 * @brief The callback of the multipart parser when a part begins.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @return 0 to continue, not 0 to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_part_data_begin (
	CerverHttpMultipart *parser
);

/**
 * @internal
 * @brief The callback of the multipart parser for a piece of the name of a header of a part.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0 to continue, not 0 to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_header_field (
	CerverHttpMultipart *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the multipart parser for a piece of the value of a header of a part.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0 to continue, not 0 to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_header_value (
	CerverHttpMultipart *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the multipart parser when the headers of a part are complete: a file part opens its file.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @return 0 to continue, not 0 to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_headers_completed (
	CerverHttpMultipart *parser
);

/**
 * @internal
 * @brief The callback of the multipart parser for a piece of the data of a part.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0 to continue, not 0 to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_data (
	CerverHttpMultipart *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the multipart parser when the data of a part ends.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @return 0 to continue, not 0 to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_data_end (CerverHttpMultipart *parser);

/**
 * @internal
 * @brief Takes a piece of a multipart body, that goes to the multipart parser.
 *
 * @param[in,out] http_receive the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the request
 */
CERVER_HIDDEN int http_receive_handle_mpart_body (
	HttpReceive *http_receive, const char *at, size_t length
);

/**
 * @internal
 * @brief The default catch all handler.
 *
 * @param[in] http_receive the receive
 */
CERVER_HIDDEN void http_receive_handle_default_route (HttpReceive *http_receive);

/**
 * @internal
 * @brief The default not found handler, that answers with 404.
 *
 * @param[in] http_receive the receive
 */
CERVER_HIDDEN void http_receive_handle_not_found_route (HttpReceive *http_receive);

/**
 * @internal
 * @brief Prepares the multipart parser of a request and the directory of its uploads; the directory of a request
 * whose body a thread of a pool parses is left to that thread (http_receive_uploads_directory_prepare ()).
 *
 * @param[in,out] http_receive the receive
 * @param[in] boundary the boundary of the body
 * @retval 0 the parser is ready
 * @retval 1 the parser, the list of the parts or the directory could not be created
 */
CERVER_HIDDEN int http_receive_init_mpart_parser (
	HttpReceive *http_receive, const char *boundary
);

/**
 * @internal
 * @brief Names and creates the directory of the uploads of a request that left it for the thread that parses its
 * body, with its first bytes; nothing for one that already has it.
 *
 * @param[in,out] http_receive the receive, in the thread that parses its body
 * @return 0, or what http_receive_reject () returned when the directory could not be created (answered with 500)
 * @since 3.0b-14
 */
CERVER_HIDDEN int http_receive_uploads_directory_prepare (HttpReceive *http_receive);

/**
 * @internal
 * @brief Handles a buffer that the connection received: it parses it and answers the requests that it completes.
 *
 * @param[in,out] http_receive the receive
 * @param[in] rc the bytes that were received
 * @param[in] packet_buffer the buffer
 */
CERVER_HIDDEN void http_receive_handle (
	HttpReceive *http_receive,
	ssize_t rc, char *packet_buffer
);

/**
 * @internal
 * @brief Gives a buffer to the parser of the receive, without closing its connection: what
 * http_receive_handle () does before it handles the result of the parser.
 *
 * The request of an event loop (HttpReceive::connection) is not handled in the parse: it stops with
 * #HTTP_RECEIVE_PARSE_PAUSED and HttpReceive::pause tells why.
 *
 * @param[in,out] http_receive the receive
 * @param[in] buffer the bytes, a valid pointer also when length is 0
 * @param[in] length the bytes of the buffer
 * @param[out] n_parsed the bytes of the buffer that were consumed
 * @return #HTTP_RECEIVE_PARSE_MORE when it needs more bytes, #HTTP_RECEIVE_PARSE_PAUSED or
 * #HTTP_RECEIVE_PARSE_UPGRADE after a pause, #HTTP_RECEIVE_PARSE_ERROR when the request stopped
 */
CERVER_HIDDEN HttpReceiveParse http_receive_execute (
	HttpReceive *http_receive,
	const char *buffer, const size_t length, size_t *n_parsed
);

/**
 * @internal
 * @brief Takes the head of a request that did not come as text, the fields of a header block of HTTP/2: what
 * http_receive_execute () does when its parser completes a head. The head of the parser of the receive
 * (CerverHttpParser::head) has it, with its base, its method, its target, its fields, its flags, its
 * Content-Length and its version; its bytes are copied to the memory of the request.
 *
 * @param[in,out] http_receive the receive of an event loop (HttpReceive::connection)
 * @param[in] ended the request has no body: its stream ended with its headers
 * @return #HTTP_RECEIVE_PARSE_MORE when its body follows, #HTTP_RECEIVE_PARSE_PAUSED with HttpReceive::pause
 * telling why (its authorization before its body, or its complete message), #HTTP_RECEIVE_PARSE_ERROR when the
 * request was rejected and answered
 * @since 3.0b-22
 */
CERVER_HIDDEN HttpReceiveParse http_receive_head_given (HttpReceive *http_receive, const bool ended);

/**
 * @internal
 * @brief Takes bytes of the body of a request that did not come as text, the DATA of a stream of HTTP/2: they
 * go to the handler of the body of the receive (its body in memory, or its multipart parts), and the end of the
 * stream completes its message. The thread that owns the request calls it.
 *
 * @param[in,out] http_receive the receive of a stream, after http_receive_head_given ()
 * @param[in] bytes the bytes; they can be none when the stream only ended
 * @param[in] length their size
 * @param[in] ended its client ended the stream after these bytes: the request is complete
 * @return #HTTP_RECEIVE_PARSE_MORE when more of its body follows, #HTTP_RECEIVE_PARSE_PAUSED with its complete
 * message, #HTTP_RECEIVE_PARSE_ERROR when the request was rejected and answered
 * @since 3.0b-22
 */
CERVER_HIDDEN HttpReceiveParse http_receive_body_given (
	HttpReceive *http_receive, const char *bytes, const size_t length, const bool ended
);

/**
 * @internal
 * @brief Lets the parser of a receive continue after a pause in its headers (#HTTP_RECEIVE_PAUSE_HEADERS), the
 * next http_receive_execute () gives it the bytes of the body.
 *
 * @param[in,out] http_receive the receive
 */
CERVER_HIDDEN void http_receive_resume (HttpReceive *http_receive);

/**
 * @internal
 * @brief Answers a request that the parser could not parse (http_receive_parser_rejected ()), unless it was
 * answered or its client is gone.
 *
 * @param[in,out] http_receive the receive
 * @param[in] n_parsed the bytes that were consumed
 * @param[in] received the bytes that it was given
 */
CERVER_HIDDEN void http_receive_parser_failed (
	HttpReceive *http_receive,
	const size_t n_parsed, const ssize_t received
);

/**
 * @internal
 * @brief Counts a request that did not arrive in time and answers it with 408, without closing its connection;
 * when the client did not send anything only the status of the receive changes.
 *
 * @param[in,out] http_receive the receive
 * @param[in] received the client sent bytes of the request
 */
CERVER_HIDDEN void http_receive_timed_out (
	HttpReceive *http_receive, const bool received
);

/**
 * @internal
 * @brief Runs the second part of the complete headers: the authentication of the endpoint or of the static path,
 * the validation of an upgrade, the directory of the uploads and "100 Continue".
 *
 * It runs inside the parser, or in a thread of the pool for the request of an event loop that set
 * HttpReceive::authorize_pending.
 *
 * @param[in,out] http_receive the receive
 * @return 0 on success, #HTTP_RECEIVE_PARSER_STOP when the request was rejected (it was answered) or its client
 * is gone
 */
CERVER_HIDDEN int http_receive_headers_authorize (HttpReceive *http_receive);

/**
 * @internal
 * @brief Handles a complete request: it serves its file, runs its endpoint or the handler of the requests that
 * no endpoint handles, and answers with 500 the one that was not answered.
 *
 * A request with HttpReceive::authorize_pending is authorized first, a rejected one is not handled.
 *
 * A handler that deferred the response of its request (cerver_http_context_defer ()) leaves it without what
 * follows the handler: http_receive_dispatch_end () does it when the request is completed.
 *
 * @param[in,out] http_receive the receive
 */
CERVER_HIDDEN void http_receive_dispatch (HttpReceive *http_receive);

/**
 * @internal
 * @brief The headers of a request that takes its body by pieces (HttpReceive::body_streaming) were authorized: it is
 * handled now, as a complete request, and its connection gives it its body (#HTTP_RECEIVE_PAUSE_STREAM).
 *
 * @param[in,out] http_receive the receive
 * @since 3.0b-36
 */
CERVER_HIDDEN void http_receive_stream_start (HttpReceive *http_receive);

/**
 * @internal
 * @brief Returns whether the caller can defer the response of a request: it is its handler, in its own thread.
 *
 * @param[in] context the context of the request, it can be NULL
 * @return true for the handler of a request of an event loop, while it runs
 * @since 3.0b-36
 */
CERVER_HIDDEN bool http_context_can_defer (const CerverHttpContext *context);

/**
 * @internal
 * @brief What follows the handler of a request, for one whose response was deferred: the after middlewares of its
 * endpoint, the end of the stream that was left open, and the 500 of a request that nobody answered.
 *
 * @param[in,out] http_receive the receive
 * @threadsafety The thread that completes the request: it owns it until its connection goes back to its loop.
 */
CERVER_HIDDEN void http_receive_dispatch_end (HttpReceive *http_receive);

/**
 * @internal
 * @brief Returns whether cerver answers the complete request by itself with a short response (a redirect, an
 * OPTIONS, a 405 or the default routes of a request without an endpoint), so an event loop can answer it
 * without the pool.
 *
 * @param[in] http_receive the receive
 * @return true when no method of the application nor a file is needed to answer it
 */
CERVER_HIDDEN bool http_receive_dispatch_is_inline (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Returns whether the request was received completely and it was not rejected: its handler answers it, or
 * cerver when no route matched it.
 *
 * A response that is sent to a request that was not handled says that its connection is closed, whatever
 * HttpReceive::keep_alive has.
 *
 * @param[in] http_receive the receive
 * @return true with HTTP_RECEIVE_STATUS_COMPLETED or HTTP_RECEIVE_STATUS_UNHANDLED
 */
CERVER_HIDDEN bool http_receive_was_handled (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Returns whether the connection of a request that was answered is kept for the next request of its
 * client, and updates HttpReceive::keep_alive with it.
 *
 * The cerver decided it when the request was completed; a request that was not answered, a response whose end
 * the client can not find or that could not be sent, an upgrade, a client that left or a cerver that stops
 * close the connection anyway.
 *
 * @param[in,out] http_receive the receive, after its request was handled
 * @return true when the owner of the connection starts its next request with http_receive_reset ()
 */
CERVER_HIDDEN bool http_receive_keeps_connection (HttpReceive *http_receive);

/**
 * @internal
 * @brief Counts bytes of the response of a request that were sent: in the stats of its cerver and of its
 * connection and in the request, whose response stage starts with the first of them.
 *
 * @param[in,out] http_receive the receive
 * @param[in] bytes the bytes that were sent
 */
CERVER_HIDDEN void http_receive_response_bytes (HttpReceive *http_receive, const size_t bytes);

/**
 * @internal
 * @brief Counts the response that a request gave to the event loop of its connection (HttpReceive::response_written),
 * once the loop sent it whole: its bytes and its status. Nothing is done for a request that wrote none.
 *
 * @param[in,out] http_receive the receive of a connection of an event loop, in the thread of its loop
 */
CERVER_HIDDEN void http_receive_response_sent (HttpReceive *http_receive);

/**
 * @internal
 * @brief Counts what left of a response that the event loop of its connection could not send whole: its bytes,
 * that start its response stage, and not its status.
 *
 * @param[in,out] http_receive the receive of a connection of an event loop, in the thread of its loop
 * @param[in] sent the bytes of the output of the connection that its client took since the request started
 */
CERVER_HIDDEN void http_receive_response_cut (HttpReceive *http_receive, const size_t sent);

/**
 * @internal
 * @brief Starts the clock and the deadlines of a request again, when the first bytes of the next request of a
 * connection that was kept arrive: the time that the connection waited idle is not the one of the request.
 *
 * @param[in,out] http_receive the receive, after http_receive_reset ()
 */
CERVER_HIDDEN void http_receive_request_arrived (HttpReceive *http_receive);

/**
 * @internal
 * @brief Ends the request of a prepared receive as http_receive_reset (), without creating the next one: the receive
 * does not use its arena anymore, and it can only be woken or deleted.
 *
 * @param[in,out] http_receive the receive
 */
CERVER_HIDDEN void http_receive_rest (HttpReceive *http_receive);

/**
 * @internal
 * @brief Works as http_receive_prepare (), but the receive rests: its first request is not created.
 *
 * @param[out] http_receive the receive
 * @param[in] cerver_receive the cerver receive of the connection
 * @param[in] head_buffer the buffer of the heads of its requests
 */
CERVER_HIDDEN void http_receive_prepare_resting (
	HttpReceive *http_receive, CerverReceive *cerver_receive, String *head_buffer
);

/**
 * @internal
 * @brief Creates the next request of a receive that rests. Its clock is the one of http_receive_request_arrived ().
 *
 * @param[in,out] http_receive the receive, after http_receive_rest () or http_receive_prepare_resting ()
 * @param[in] arena the arena of the request, empty
 * @retval 0 the receive is ready for the request
 * @retval 1 the request could not be created
 */
CERVER_HIDDEN u8 http_receive_wake (HttpReceive *http_receive, struct Arena *arena);

/**
 * @internal
 * @brief Returns whether the connection of a receive is between two requests: it handled one and nothing of
 * the next one has arrived. A connection that ends there has no request to log or to count.
 *
 * @param[in] http_receive the receive
 * @return true for a connection that was kept and waits for its next request
 */
CERVER_HIDDEN bool http_receive_is_between_requests (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Ends a connection that is not kept alive: it shuts down its writes, reads what the client still sends and
 * ends the connection.
 *
 * @param[in,out] http_receive the receive
 * @param[in] rejected the request was rejected, so the rest of it is read with a short timeout
 */
CERVER_HIDDEN void http_receive_close (
	HttpReceive *http_receive, const bool rejected
);

/**
 * @internal
 * @brief Returns whether an endpoint takes WebSocket connections: its modifier is the one of WebSockets and it has
 * its handlers.
 *
 * @param[in] endpoint the endpoint, it must not be NULL
 * @return true for a WebSocket endpoint
 */
CERVER_HIDDEN bool http_endpoint_is_web_socket (const HttpEndpoint *endpoint);

/**
 * @internal
 * @brief Releases the WebSocket handshake of a request, and its reservation in the registry if it had one.
 *
 * @param[in,out] http_receive the receive
 */
CERVER_HIDDEN void http_receive_web_socket_release (HttpReceive *http_receive);

/**
 * @internal
 * @brief Checks the headers of a request to a WebSocket endpoint and keeps its handshake.
 *
 * @param[in,out] http_receive the receive
 * @param[in] parser the parser of the request
 * @return 0 to continue, not 0 when the request was rejected
 */
CERVER_HIDDEN int http_receive_handle_headers_web_socket (
	HttpReceive *http_receive, const CerverHttpParser *parser
);

/**
 * @internal
 * @brief Keeps the bytes that arrived after the request of an upgrade, for its WebSocket.
 *
 * @param[in,out] http_receive the receive
 * @param[in] unparsed the bytes after the request
 */
CERVER_HIDDEN void http_receive_web_socket_pending (
	HttpReceive *http_receive, const char *unparsed
);

/**
 * @internal
 * @brief Upgrades the connection of a request to a WebSocket of its endpoint.
 *
 * @param[in,out] http_receive the receive
 * @param[in,out] request the request
 * @param[in] endpoint the WebSocket endpoint
 */
CERVER_HIDDEN void http_receive_web_socket_upgrade (
	HttpReceive *http_receive, HttpRequest *request, const HttpEndpoint *endpoint
);

/**
 * @internal
 * @brief Verifies a token like cerver_http_auth_jwt_verify (), with the key and the values of the JWT that an
 * endpoint or its groups set (cerver_http_group_set_jwt_key ()): what they did not set is the one of the cerver.
 *
 * @param[in] http_cerver the CerverHttp
 * @param[in] jwt the JWT of the resolved settings of the endpoint, NULL for the ones of the cerver
 * @param[in,out] arena the arena where the claims are read
 * @param[in] token the token, without "Bearer "
 * @param[in] token_length its length
 * @return the claims of the token, that live as long as the arena; NULL if the token is not valid or there is no
 * key to verify it
 * @since 3.0b-14
 */
CERVER_HIDDEN const CerverJsonValue *cerver_http_auth_jwt_verify_route (
	const HttpCerver *http_cerver, const HttpRouteJwt *jwt, struct Arena *arena,
	const char *token, const size_t token_length
);

/**
 * @internal
 * @brief The origins that a request accepts: the ones of its endpoint or of its groups, or else the whitelist of
 * its cerver.
 *
 * @param[in] http_receive the receive of the request
 * @param[out] n_origins the origins of the list
 * @return the list; NULL, with 0 origins, without an HTTP cerver
 * @since 3.0b-14
 */
CERVER_HIDDEN const HttpOrigin *http_receive_origins (
	const HttpReceive *http_receive, u8 *n_origins
);

/**
 * @internal
 * @brief The directory where the files of a request are saved: the one of its endpoint or of its groups
 * (cerver_http_group_set_uploads_path ()), or else the one of its cerver.
 *
 * @param[in] http_receive the receive of the request, with its HTTP cerver
 * @param[out] length the length of the directory, 0 when the request saves no file
 * @return the directory, never NULL
 * @since 3.0b-14
 */
CERVER_HIDDEN const char *http_receive_uploads_path (
	const HttpReceive *http_receive, size_t *length
);

/**
 * @internal
 * @brief The method that names the directory of the uploads of a request: the one of its endpoint or of its groups,
 * or else the one of its cerver.
 *
 * @param[in] http_receive the receive of the request, with its HTTP cerver
 * @return the method, NULL for none
 * @since 3.0b-14
 */
CERVER_HIDDEN CerverHttpHandler http_receive_uploads_dirname_generator (const HttpReceive *http_receive);

/**
 * @internal
 * @brief The method that names each file of a request: the one of its endpoint or of its groups, or else the one
 * of its cerver.
 *
 * @param[in] http_receive the receive of the request, with its HTTP cerver
 * @return the method, NULL keeps the name that the client sent
 * @since 3.0b-14
 */
CERVER_HIDDEN CerverHttpHandler http_receive_uploads_filename_generator (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Checks if a routes tree has all of its lists: a cerver without memory for one of them does not start.
 *
 * @param[in] tree the tree, it can be NULL
 * @return true if it has them
 */
CERVER_HIDDEN bool http_tree_is_complete (const struct _HttpTree *tree);

/**
 * @internal
 * @brief Releases a series.
 *
 * @param[in] metric_ptr the series, it can be NULL
 * @since 3.0b-33
 */
CERVER_HIDDEN void http_metric_delete (void *metric_ptr);

/**
 * @internal
 * @brief Adds the series of the application to the metrics.
 *
 * @param[in,out] metrics the metrics
 * @param[in] http_cerver the HttpCerver
 * @since 3.0b-33
 */
CERVER_HIDDEN void http_metrics_application (String *metrics, const struct _HttpCerver *http_cerver);

#ifdef __cplusplus
}
#endif

#endif
