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
#include "cerver/http/parser/api.h"
#include "cerver/http/requests/multipart.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/routes/tree.h"

#include "cerver/threads/thpool.h"

/** @internal @brief The size of the path of a file system of the admin stats, with its terminator. */
#define HTTP_ADMIN_FILE_SYSTEM_STATS_PATH_SIZE				128

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _HttpCerver;
struct _HttpEndpoint;
struct _HttpGroup;
struct _HttpRoute;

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

	/**
	 * @internal
	 * @brief The time of the queue of the pool was set, without it the pool uses the one of its cerver.
	 *
	 * @since 2.3
	 */
	bool queue_configured;
	/**
	 * @internal
	 * @brief The milliseconds that a request can wait for a thread of the pool, 0 for no time.
	 *
	 * @since 2.3
	 */
	u32 queue_timeout;
	/**
	 * @internal
	 * @brief The requests that can wait in their event loops for a place in the pool, 0 for no limit.
	 *
	 * @since 2.3
	 */
	size_t max_parked;
	/**
	 * @internal
	 * @brief The requests that wait now in their event loops for a place in the pool; atomic.
	 *
	 * @since 2.3
	 */
	size_t parked;
	/**
	 * @internal
	 * @brief Every request whose time ended before a thread of the pool took it, answered with 503; atomic.
	 *
	 * @since 2.3
	 */
	u64 n_expired;
	/**
	 * @internal
	 * @brief The ones of #n_expired whose client had already cut its connection; atomic.
	 *
	 * @since 2.3
	 */
	u64 n_expired_gone;

	/** @internal @brief Every request that waited in its event loop for a place in the pool; atomic. */
	u64 n_parked;
	/** @internal @brief Every request that was answered with 503 because the pool had no place for it, at once or when its wait ended; atomic. */
	u64 n_unavailable;

	/**
	 * @internal
	 * @brief The requests that stopped waiting in their event loop for a place in the pool (they got it, their wait
	 * ended, or the cerver stopped) by the time that they waited, in buckets of up to 2^i ms like the histograms of
	 * a thpool; atomic.
	 *
	 * @since 2.1b-19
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
CERVER_HIDDEN unsigned int http_cerver_pools_create (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Returns when a request that waits for a thread of a pool is not handled anymore: the first one of the
 * time of the queue of its pool (http_pool_set_queue_timeout ()) and the time of its endpoint
 * (http_endpoint_set_timeout ()).
 *
 * @param[in] pool the pool of the request, NULL for the default one
 * @param[in] http_receive the receive of the request, with its time started
 * @return the milliseconds of the monotonic clock, 0 for a request that waits without a time
 * @since 2.3
 */
CERVER_HIDDEN u64 http_pool_queue_limit (const struct HttpPool *pool, const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief Counts a request whose time ended before a thread of its pool took it.
 *
 * @param[in,out] pool the pool, NULL is not counted
 * @param[in] gone its client had already cut its connection
 * @since 2.3
 */
CERVER_HIDDEN void http_pool_expired_count (struct HttpPool *pool, const bool gone);

/**
 * @internal
 * @brief Counts a request that starts to wait in its event loop for a place in a pool, when the pool can have
 * another one (http_pool_set_max_parked ()).
 *
 * @param[in,out] pool the pool, NULL always takes it and is not counted
 * @return true when the request waits, false when the pool already has all the ones that it can
 * @since 2.3
 */
CERVER_HIDDEN bool http_pool_park (struct HttpPool *pool);

/**
 * @internal
 * @brief Releases the pools of an HTTP cerver, their threads must have ended.
 *
 * @param[in,out] http_cerver the HTTP cerver
 */
CERVER_HIDDEN void http_cerver_pools_delete (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Starts the pools of an HTTP cerver when it starts: the default one takes the thpool of the cerver, and
 * the others create their own with CERVER_HANDLER_TYPE_EVENTS; with another handler type they are not started and
 * a warning is logged.
 *
 * @param[in,out] http_cerver the HTTP cerver
 * @return 0 on success, 1 when the thpool of a pool could not be started
 */
CERVER_HIDDEN unsigned int http_cerver_pools_start (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief The milliseconds that a handler waits for the body of its request before it looks again at whether the
 * time that its cerver gave to its connections to end is over: well below the grace that follows that time
 * (#CERVER_DRAIN_GRACE_TIMEOUT).
 */
#define HTTP_CERVER_DRAIN_WAIT_MILLISECONDS			256

/**
 * @internal
 * @brief The time that a cerver that stops gave to its connections to end is over: the handlers that wait for the
 * body of their request stop waiting, within #HTTP_CERVER_DRAIN_WAIT_MILLISECONDS.
 *
 * @param[in,out] http_cerver the HTTP cerver
 */
CERVER_HIDDEN void http_cerver_drain_expire (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Whether the time that a cerver that stops gave to its connections to end is over.
 *
 * @param[in] http_cerver the HTTP cerver
 * @return true once http_cerver_drain_expire () was called
 */
CERVER_PRIVATE bool http_cerver_drain_is_expired (const struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Waits for the requests whose handlers deferred their responses (http_receive_defer ()) to be completed.
 *
 * @param[in] http_cerver the HTTP cerver, it can be NULL
 * @param[in] deadline when the wait ends, in event_clock_milliseconds (); #EVENT_LOOP_GROUP_NO_DEADLINE has no limit
 * @return true when none is left
 * @since 2.2
 */
CERVER_HIDDEN bool http_cerver_deferred_drain (const struct _HttpCerver *http_cerver, const u64 deadline);

/**
 * @internal
 * @brief The requests whose handlers deferred their responses and that were not completed.
 *
 * @param[in] http_cerver the HTTP cerver, it can be NULL
 * @return the count
 * @since 2.2
 */
CERVER_HIDDEN unsigned int http_cerver_deferred_waiting (const struct _HttpCerver *http_cerver);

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
CERVER_HIDDEN unsigned int http_cerver_pools_drain (
	struct _HttpCerver *http_cerver, const bool run_queued, const u64 deadline
);

/**
 * @internal
 * @brief Ends the threads of the named pools of an HTTP cerver and releases their thpools, after they were drained.
 *
 * @param[in,out] http_cerver the HTTP cerver
 */
CERVER_HIDDEN void http_cerver_pools_end (struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Returns the threads of the named pools of an HTTP cerver that are running a job.
 *
 * @param[in] http_cerver the HTTP cerver
 * @return the threads
 */
CERVER_HIDDEN unsigned int http_cerver_pools_working (const struct _HttpCerver *http_cerver);

/**
 * @internal
 * @brief Returns the jobs that wait in the queues of the named pools of an HTTP cerver.
 *
 * @param[in] http_cerver the HTTP cerver
 * @return the jobs
 */
CERVER_HIDDEN unsigned int http_cerver_pools_queued (const struct _HttpCerver *http_cerver);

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
CERVER_HIDDEN void http_cerver_connection_ended (struct _HttpCerver *http_cerver, const size_t n_requests);

/**
 * @internal
 * @brief Returns what a pool does when its queue is full: its own policy, or the one of the cerver.
 *
 * @param[in] cerver the cerver
 * @param[in] pool the pool, NULL for the default one
 * @return the policy
 */
CERVER_PRIVATE CerverOverloadPolicy http_pool_overload_policy (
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
CERVER_PRIVATE unsigned int http_pool_wait_timeout (
	const struct _Cerver *cerver, const struct HttpPool *pool
);

/**
 * @internal
 * @brief Counts a request that stopped waiting in its event loop for a place in a pool, with the time that it waited.
 *
 * @param[in,out] pool the pool, nothing is done with NULL
 * @param[in] milliseconds the time that it waited
 * @threadsafety Safe from any thread, it only uses atomic operations.
 * @since 2.1b-19
 */
CERVER_HIDDEN void http_pool_parked_count (struct HttpPool *pool, const u64 milliseconds);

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
 * @param[out] refused the query has more pairs than http_pairs_get_max (): nothing was reserved for them; it can be
 * NULL
 * @return the pairs, also when there are none; NULL when one of them could not be allocated, and for a query that
 * was refused
 * @since 2.1b-19
 */
CERVER_HIDDEN struct KeyValuePair *http_query_pairs_arena (
	struct Arena *arena, const char *first, const char *last, size_t *n_pairs, bool *refused
);

/**
 * @internal
 * @brief Returns the value of the first pair of an array with a key.
 *
 * @param[in] pairs the pairs, from http_query_pairs_arena ()
 * @param[in] n_pairs the pairs
 * @param[in] key the key
 * @return the value, that belongs to the pair; NULL for a NULL argument or a missing key
 * @since 2.1b-19
 */
CERVER_HIDDEN const String *http_query_pairs_find (
	const struct KeyValuePair *pairs, const size_t n_pairs, const char *key
);

/**
 * @internal
 * @brief Creates a list of KeyValuePair with a copy of each pair of an array.
 *
 * @param[in] pairs the pairs, from http_query_pairs_arena ()
 * @param[in] n_pairs the pairs
 * @return the list, released with dlist_delete (); NULL without pairs or without memory
 * @since 2.1b-19
 */
CERVER_HIDDEN DoubleList *http_query_pairs_list (const struct KeyValuePair *pairs, const size_t n_pairs);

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
 * @brief Creates a custom header with its value in an arena.
 *
 * @param[in] arena the arena of the request
 * @param[in] header the name of the header
 * @param[in] header_len the length of the name
 * @param[in] value the value, a string of the arena that the custom header keeps
 * @return the new custom header, NULL on error
 */
CERVER_PRIVATE HttpCustomHeader *http_custom_header_create_with_value (
	struct Arena *arena, const char *header, const size_t header_len, String *value
);

/**
 * @internal
 * @brief Adds a custom header with its value to a request, after the ones that it has.
 *
 * @param[in,out] request the request
 * @param[in] header the name of the header
 * @param[in] value the value, a string of the arena of the request that the custom header keeps
 * @retval 0 the header was added
 * @retval 1 the header could not be created
 */
CERVER_PRIVATE unsigned int http_request_custom_header_add (
	struct _HttpRequest *request, const String *header, String *value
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
 * @brief Returns whether a handler is one of the admin routes or the metrics of cerver.
 *
 * @param[in] handler the handler of an endpoint
 * @return true for one of them
 * @since 2.3
 */
CERVER_HIDDEN bool http_cerver_admin_is_handler (const HttpHandler handler);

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

/** @internal @brief The response of the catch all route, created by the first HTTP cerver. */
CERVER_HIDDEN HttpResponse *catch_all;

/** @internal @brief The 413 response. */
CERVER_HIDDEN HttpResponse *payload_too_large_error;
/** @internal @brief The 415 of a multi-part request to a route without the modifier for it. */
CERVER_HIDDEN HttpResponse *unsupported_media_type_error;

/** @internal @brief The 414 response. */
CERVER_HIDDEN HttpResponse *uri_too_long_error;
/** @internal @brief The 431 response. */
CERVER_HIDDEN HttpResponse *header_fields_too_large_error;
/** @internal @brief The 408 response. */
CERVER_HIDDEN HttpResponse *request_timeout_error;

/** @internal @brief The 429 of a limiter, only used without memory for the one with its Retry-After. */
CERVER_HIDDEN HttpResponse *too_many_requests_error;

/** @internal @brief The 503 of a limiter, only used without memory for the one with its Retry-After. */
CERVER_HIDDEN HttpResponse *service_unavailable_error;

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
/** @internal @brief The 425 response of a request that came as early data and is not idempotent (RFC 8470). */
CERVER_HIDDEN HttpResponse *too_early_error;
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

/**
 * @internal
 * @brief The value that a parser callback returns when it stops the parser, because it rejected the request or
 * because its client is gone (public until 2.1b-20).
 */
#define HTTP_RECEIVE_PARSER_STOP			HPE_USER

/**
 * @internal
 * @brief Returns the parser of a receive, which lives in its opaque HttpReceive::parser.
 *
 * @param[in] http_receive the receive
 * @return its parser
 */
static inline llhttp_t *http_receive_parser (HttpReceive *http_receive) {

	return (llhttp_t *) http_receive->parser.bytes;

}

/**
 * @internal
 * @brief Returns the parser of a receive that is only read.
 *
 * @param[in] http_receive the receive
 * @return its parser
 */
static inline const llhttp_t *http_receive_parser_read (const HttpReceive *http_receive) {

	return (const llhttp_t *) http_receive->parser.bytes;

}

/**
 * @internal
 * @brief Returns the callbacks of the parser of a receive, which live in its opaque HttpReceive::settings.
 *
 * @param[in] http_receive the receive
 * @return the callbacks of its parser
 */
static inline llhttp_settings_t *http_receive_parser_settings (HttpReceive *http_receive) {

	return (llhttp_settings_t *) http_receive->settings.bytes;

}

/**
 * @internal
 * @brief Returns the callbacks of the parser of a receive that are only read.
 *
 * @param[in] http_receive the receive
 * @return the callbacks of its parser
 */
static inline const llhttp_settings_t *http_receive_parser_settings_read (const HttpReceive *http_receive) {

	return (const llhttp_settings_t *) http_receive->settings.bytes;

}

/**
 * @internal
 * @brief Returns whether a request has a body to wait for: it is chunked or its Content-Length is not 0.
 *
 * @param[in] http_receive the receive, after its headers were completed
 * @return true with a body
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
 * @brief Returns whether a limiter of a request gets its key from a method of the application, that can wait.
 *
 * @param[in] http_receive the receive, with its endpoint already selected
 * @return true when the rates can not be checked in the thread of an event loop
 */
CERVER_HIDDEN bool http_receive_limit_has_key (const HttpReceive *http_receive);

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
 * one is closed when there is no place for a new one, first the ones that were closed between two requests: they never
 * take the place of a rejected one.
 */
#define HTTP_REJECTED_CONNECTIONS				256

/**
 * @internal
 * @brief The most connections that wait for the thread to take them. The thread that handled the request waits for its
 * client by itself when there is no place.
 */
#define HTTP_REJECTED_ADDED						32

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
 * @param[in] between_requests if the connection was kept and waited for its next request, it has no response to lose
 * @retval 0 the thread closes it
 * @retval 1 the thread could not start or has no place, or the cerver ends: the socket did not change
 */
CERVER_HIDDEN u8 http_rejected_add (HttpRejected *rejected, struct _Socket *socket, const bool between_requests);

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
 * @brief Marks the response as failed because its handler aborted the stream, once, and resets the connection at its
 * end when the stream is not chunked.
 *
 * @param[in,out] http_receive the receive
 */
CERVER_HIDDEN void http_receive_response_aborted (HttpReceive *http_receive);

/**
 * @internal
 * @brief Resets a TCP connection without a FIN before it, that would be the end of the response of its client.
 *
 * The socket stays open: the connection is closed like any other one.
 *
 * @param[in] sock_fd the socket of the connection
 * @retval 0 the connection was reset
 * @retval 1 the socket can not do it, like one with the TLS of the kernel
 */
CERVER_HIDDEN u8 http_receive_connection_reset (const int sock_fd);

/**
 * @internal
 * @brief Resets the connection of a response that was cut, before it is closed. One that can not be reset, with the TLS of
 * the kernel, ends without its close_notify.
 *
 * @param[in,out] socket the socket of the connection
 * @since 2.1b-41
 */
CERVER_HIDDEN void http_receive_connection_cut (struct _Socket *socket);

/**
 * @internal
 * @brief The value that a parser callback returns: the parser stops when the request was rejected or its client is
 * gone.
 *
 * @param[in] rejected not 0 when the request was rejected or its client is gone
 * @return #HTTP_RECEIVE_PARSER_STOP or 0
 */
static inline int http_receive_parser_result (const int rejected) {

	return rejected ? HTTP_RECEIVE_PARSER_STOP : 0;

}

/**
 * @internal
 * @brief Adds the admin routes to the routes, only once, when they are enabled.
 *
 * @param[in,out] http_cerver the HttpCerver
 */
CERVER_HIDDEN void http_cerver_init_admin_routes (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Releases a static path.
 *
 * @param[in] http_static_path_ptr the static path, it can be NULL
 */
CERVER_HIDDEN void http_static_path_delete (void *http_static_path_ptr);

/**
 * @internal
 * @brief Compares two static paths by their paths.
 *
 * @param[in] a the first static path
 * @param[in] b the second static path
 * @return the result of strcmp () of their paths
 */
CERVER_HIDDEN int http_static_path_comparator (const void *a, const void *b);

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
 * @brief A listener that redirects its requests to https.
 *
 * @since 2.1b-30
 */
typedef struct HttpsRedirect {

	/** @internal @brief The listener. */
	u32 listener_id;
	/** @internal @brief The start of every Location: https, the host and the port when it is not the default one. */
	String *origin;
	/** @internal @brief The one of another listener. */
	struct HttpsRedirect *next;

} HttpsRedirect;

/**
 * @internal
 * @brief Checks that no listener with TLS redirects to https.
 *
 * @param[in] http_cerver the HttpCerver, before it starts
 * @return 0 on success, 1 on error
 * @since 2.1b-30
 */
CERVER_HIDDEN unsigned int http_cerver_init_https (const HttpCerver *http_cerver);

/**
 * @internal
 * @brief Releases the redirects to https of every listener.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @since 2.1b-30
 */
CERVER_HIDDEN void http_cerver_https_redirects_delete (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Returns the redirect to https of the listener that accepted the connection of a request.
 *
 * @param[in] http_receive the receive
 * @return the redirect, NULL when the listener does not have one
 * @since 2.1b-30
 */
CERVER_HIDDEN const HttpsRedirect *http_receive_https_redirect (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Rejects a request with its redirect to https.
 *
 * @param[in,out] http_receive the receive, with the method and the url of its request
 * @param[in] redirect the redirect of its listener
 * @return always 1, like http_receive_reject ()
 * @since 2.1b-30
 */
CERVER_HIDDEN int http_receive_reject_https (HttpReceive *http_receive, const HttpsRedirect *redirect);

/**
 * @internal
 * @brief Returns the TLS of the connection of a request.
 *
 * @param[in] http_receive the receive
 * @return the TLS, NULL when the connection does not use it
 */
CERVER_HIDDEN struct _TlsConnection *http_receive_tls (const HttpReceive *http_receive);

/**
 * @internal
 * @brief What rejects a request before its handler: (value, name, description).
 *
 * The parts that find it only return it, they send nothing: the request of a stream of HTTP/2 is checked by the
 * thread of its connection, that can not send while it has its mutex, and it is answered later by the thread
 * that handles it. A request of HTTP/1.x is answered right away, with http_receive_head_reject ().
 *
 * @since 2.1b-31
 */
#define HTTP_RECEIVE_VERDICT_MAP(XX)																\
	XX(0,	NONE,				None,				The request is not rejected)					\
	XX(1,	BAD_REQUEST,		Bad Request,		A header that must be unique is repeated or the body has no end)	\
	XX(2,	NOT_IMPLEMENTED,	Not Implemented,	The method is not one that cerver knows)		\
	XX(3,	TOO_EARLY,			Too Early,			Early data with a request that is not safe to replay)	\
	XX(4,	TOO_LARGE,			Too Large,			The body exceeds its limit)						\
	XX(5,	URL_TOO_LONG,		URL Too Long,		The url exceeds its limit)						\
	XX(6,	FIELDS_TOO_LARGE,	Fields Too Large,	The headers exceed one of their limits)			\
	XX(7,	FAILED,				Failed,				A header could not be saved)					\
	XX(8,	REDIRECT,			Redirect,			The listener of the request redirects to https)

/**
 * @internal
 * @brief What rejects a request before its handler, one `HTTP_RECEIVE_VERDICT_<name>` for each row of
 * #HTTP_RECEIVE_VERDICT_MAP.
 *
 * @since 2.1b-31
 */
typedef enum HttpReceiveVerdict {

	#define XX(num, name, string, description) HTTP_RECEIVE_VERDICT_##name = num,
	HTTP_RECEIVE_VERDICT_MAP(XX)
	#undef XX

} HttpReceiveVerdict;

/**
 * @internal
 * @brief Answers a request that a verdict rejects, once, with the response and the status of the receive of that
 * verdict.
 *
 * @param[in,out] http_receive the receive
 * @param[in] verdict what rejects the request, nothing is sent with #HTTP_RECEIVE_VERDICT_NONE
 * @return 0 with #HTTP_RECEIVE_VERDICT_NONE, 1 when the request was rejected, so a parser callback stops
 * @since 2.1b-31
 */
CERVER_HIDDEN int http_receive_head_reject (HttpReceive *http_receive, const HttpReceiveVerdict verdict);

/**
 * @internal
 * @brief Saves a complete header in the request: one of the HTTP headers map or a custom one, a repeated one is
 * joined unless it must be unique. It counts the header against the limit of the headers. It sends nothing.
 *
 * @param[in,out] http_receive the receive
 * @param[in] name the name of the header, terminated with '\0'
 * @param[in] name_length the length of the name
 * @param[in] value the value
 * @param[in] value_length the length of the value
 * @return what rejects the request, #HTTP_RECEIVE_VERDICT_NONE when the header was saved
 * @since 2.1b-31
 */
CERVER_HIDDEN HttpReceiveVerdict http_receive_header_save (
	HttpReceive *http_receive,
	const char *name, const size_t name_length,
	const char *value, const size_t value_length
);

/**
 * @internal
 * @brief Saves the complete url of a request that did not come in the pieces of a parser, against the limit of
 * the url of its cerver, and splits it into the path and the query of the request. It sends nothing.
 *
 * @param[in,out] http_receive the receive
 * @param[in] url the target of the request, with its query
 * @param[in] length the length of the url
 * @return what rejects the request, #HTTP_RECEIVE_VERDICT_NONE when the url was saved
 * @since 2.1b-31
 */
CERVER_HIDDEN HttpReceiveVerdict http_receive_url_save (
	HttpReceive *http_receive, const char *url, const size_t length
);

/**
 * @internal
 * @brief Adds bytes to the body of the request, against its limit. It sends nothing.
 *
 * @param[in,out] http_receive the receive
 * @param[in] length the bytes
 * @return #HTTP_RECEIVE_VERDICT_TOO_LARGE when the body exceeds its limit, #HTTP_RECEIVE_VERDICT_NONE otherwise
 * @since 2.1b-31
 */
CERVER_HIDDEN HttpReceiveVerdict http_receive_body_count (HttpReceive *http_receive, const size_t length);

/**
 * @internal
 * @brief The callback of the parser for the pieces of the body of a request whose handler reads it by pieces:
 * they are copied to the buffer of the read that is waiting (HttpReceive::source), what does not fit stays for
 * the next one, and the parser stops when the reader has what it asked for. A body over its limit sets the error
 * of the body and stops the parser, without a response.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or HPE_PAUSED to stop the parser
 * @since 2.1b-31
 */
CERVER_HIDDEN int http_receive_handle_body_piece (
	llhttp_t *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief Adds bytes to the body that the request keeps for its handler, that it creates with the first ones.
 * They are not counted against the limit of the body, that is http_receive_body_count ().
 *
 * @param[in,out] http_receive the receive
 * @param[in] at the bytes
 * @param[in] length the number of bytes
 * @return 0 on success, 1 without memory
 * @since 2.1b-31
 */
CERVER_HIDDEN int http_receive_body_save (
	HttpReceive *http_receive, const char *at, const size_t length
);

/**
 * @internal
 * @brief Returns whether the body of the request is made of parts (its Content-Type is a multipart one).
 *
 * @param[in] http_receive the receive, with the headers of its request complete
 * @return true for a request with parts
 * @since 2.1b-31
 */
CERVER_HIDDEN bool http_receive_has_parts (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Gives bytes of the body of a request with parts to its parser, after the headers of the request were
 * authorized; the request is rejected with a 400 when they are not valid parts, or by what a part exceeds.
 * They are not counted against the limit of the body.
 *
 * @param[in,out] http_receive the receive
 * @param[in] at the bytes
 * @param[in] length the number of bytes
 * @return 0 on success, 1 when the request was rejected
 * @since 2.1b-31
 */
CERVER_HIDDEN int http_receive_parts_execute (
	HttpReceive *http_receive, const char *at, const size_t length
);

/**
 * @internal
 * @brief Checks the end of the body of a request with parts, when all of it was given to its parser; the request is
 * rejected with a 400 without its last boundary.
 *
 * @param[in,out] http_receive the receive, also one without parts
 * @return 0 on success, 1 when the request was rejected
 * @since 2.1b-37
 */
CERVER_HIDDEN int http_receive_parts_end (HttpReceive *http_receive);

/**
 * @internal
 * @brief Handles a request whose body is complete and that was not read by a parser of HTTP/1.x, like the one of
 * a stream of HTTP/2: what its connection does after it is decided and its handler answers it.
 *
 * @param[in,out] http_receive the receive, after http_receive_headers_authorize ()
 * @since 2.1b-31
 */
CERVER_HIDDEN void http_receive_message_complete (HttpReceive *http_receive);

/**
 * @internal
 * @brief The first part of the complete head of a request, only CPU: the id of the request and its client, its
 * TLS, the route that answers it and the limit of its body. The method and what the request says of itself
 * (HttpReceive::message) are already set by the parser of its protocol. It sends nothing.
 *
 * @param[in,out] http_receive the receive
 * @return what rejects the request, #HTTP_RECEIVE_VERDICT_NONE when it goes on
 * @since 2.1b-31
 */
CERVER_HIDDEN HttpReceiveVerdict http_receive_head_select (HttpReceive *http_receive);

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
 * @brief The callback of the parser for the pieces of the headers that are not kept, only counted for the limit of
 * the headers.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP when the headers exceed their limit
 */
CERVER_HIDDEN int http_receive_handle_discarded (
	llhttp_t *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the parser for a piece of the url.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_url (
	llhttp_t *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the parser when the url is complete.
 *
 * @param[in] parser the parser, its data is the receive
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_url_complete (llhttp_t *parser);

/**
 * @internal
 * @brief The callback of the parser for a piece of the protocol of the request line.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_protocol (
	llhttp_t *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the parser when the protocol of the request line is complete.
 *
 * @param[in] parser the parser, its data is the receive
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_protocol_complete (llhttp_t *parser);

/**
 * @internal
 * @brief The callback of the parser when the version of the request line is complete.
 *
 * @param[in] parser the parser, its data is the receive
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_version_complete (llhttp_t *parser);

/**
 * @internal
 * @brief Sets what the request of a parser of HTTP/1.x says of itself, when its headers are complete: its
 * version (never the one of HTTP/2), its length, its transfer encoding, its upgrade and what it asked for its
 * connection.
 *
 * @param[in,out] http_receive the receive
 * @param[in] parser the parser of the request
 */
CERVER_HIDDEN void http_receive_message_set (HttpReceive *http_receive, const llhttp_t *parser);

/**
 * @internal
 * @brief The callback of the parser for a piece of the name of a header.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_header_field (
	llhttp_t *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the parser for a piece of the value of a header.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_header_value (
	llhttp_t *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the parser when the value of a header is complete.
 *
 * @param[in] parser the parser, its data is the receive
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_header_value_complete (llhttp_t *parser);

/**
 * @internal
 * @brief The callback of the parser for a piece of a body that is not multipart.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_body (
	llhttp_t *parser, const char *at, size_t length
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
 * @brief Returns whether a content type is the one of a multipart form, compared without case or its parameters.
 *
 * @param[in] content the value of the Content-Type, it must not be NULL
 * @return true for a multipart form
 */
CERVER_HIDDEN bool is_multipart (const char *content);

/**
 * @internal
 * @brief Creates the pool of the multi-parts that every HTTP cerver of the process shares, with
 * #HTTP_CERVER_MULTI_PARTS_POOL_INIT multi-parts.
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
	multipart_parser *parser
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
	multipart_parser *parser, const char *at, size_t length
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
	multipart_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the multipart parser when the headers of a part are complete: a file part opens its file.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @return 0 to continue, not 0 to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_headers_completed (
	multipart_parser *parser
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
	multipart_parser *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The callback of the multipart parser when the data of a part ends.
 *
 * @param[in] parser the multipart parser, its data is the receive
 * @return 0 to continue, not 0 to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_data_end (multipart_parser *parser);

/**
 * @internal
 * @brief The callback of the parser for a piece of a multipart body, that goes to the multipart parser.
 *
 * @param[in] parser the parser, its data is the receive
 * @param[in] at the piece
 * @param[in] length the bytes of the piece
 * @return 0, or #HTTP_RECEIVE_PARSER_STOP to stop the parser
 */
CERVER_HIDDEN int http_receive_handle_mpart_body (
	llhttp_t *parser, const char *at, size_t length
);

/**
 * @internal
 * @brief The default catch all handler.
 *
 * @param[in] http_receive the receive
 * @param[in] request the request
 */
CERVER_HIDDEN void http_receive_handle_default_route (
	const HttpReceive *http_receive, const HttpRequest *request
);

/**
 * @internal
 * @brief The default not found handler, that answers with 404.
 *
 * @param[in] http_receive the receive
 * @param[in] request the request
 */
CERVER_HIDDEN void http_receive_handle_not_found_route (
	const HttpReceive *http_receive, const HttpRequest *request
);

/**
 * @internal
 * @brief Prepares the multipart parser of a request and the directory of its uploads.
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
 * The request of an event loop (HttpReceive::connection) is not handled by the parser: it stops with
 * HPE_PAUSED and HttpReceive::pause tells why.
 *
 * @param[in,out] http_receive the receive
 * @param[in] buffer the bytes, a valid pointer also when length is 0
 * @param[in] length the bytes of the buffer
 * @param[out] n_parsed the bytes of the buffer that the parser consumed
 * @return the result of the parser: HPE_OK when it needs more bytes, HPE_PAUSED after a pause, or its error
 */
CERVER_HIDDEN llhttp_errno_t http_receive_execute (
	HttpReceive *http_receive,
	const char *buffer, const size_t length, size_t *n_parsed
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
 * @brief Answers with 400 a request that the parser could not parse, unless it was answered or its client is gone.
 *
 * @param[in,out] http_receive the receive
 * @param[in] parser_errno the error of the parser
 * @param[in] n_parsed the bytes that the parser consumed
 * @param[in] received the bytes that it was given
 */
CERVER_HIDDEN void http_receive_parser_failed (
	HttpReceive *http_receive, const llhttp_errno_t parser_errno,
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
 * is gone, or when the authentication of an endpoint left a remote request to wait in the loop
 * (http_remote_is_waiting ())
 */
CERVER_HIDDEN int http_receive_headers_authorize (HttpReceive *http_receive);

/**
 * @internal
 * @brief Whether a request is authenticated before its body arrives: its endpoint needs a client certificate, or an
 * authentication that does not use the body.
 *
 * @param[in] http_receive the receive, after http_receive_head_select ()
 * @return true when http_receive_headers_authorize () can reject the request without its body
 * @since 2.1b-41
 */
CERVER_HIDDEN bool http_receive_authorizes_first (const HttpReceive *http_receive);

/**
 * @internal
 * @brief The thread starts a part of the request, whose ids go in the lines that it logs in JSON.
 *
 * It ends with cerver_log_context_leave (), in the same thread.
 *
 * @param[in] http_receive the receive
 */
CERVER_HIDDEN void http_receive_log_enter (const HttpReceive *http_receive);

/**
 * @internal
 * @brief What the second part of the complete headers of an endpoint runs after its authentication: the validation
 * of an upgrade, the directory of the uploads and "100 Continue"; the remote authentication continues there.
 *
 * @param[in,out] http_receive the receive, of a request of an endpoint that was authenticated
 * @return 0 on success, #HTTP_RECEIVE_PARSER_STOP when the request was rejected (it was answered) or its client
 * is gone
 * @since 2.1b-24
 */
CERVER_HIDDEN int http_receive_headers_authorized (HttpReceive *http_receive);

/**
 * @internal
 * @brief Answers a request whose remote authentication did not accept it, like a custom authentication that fails.
 *
 * @param[in,out] http_receive the receive
 * @return #HTTP_RECEIVE_PARSER_STOP
 * @since 2.1b-24
 */
CERVER_HIDDEN int http_receive_remote_rejected (HttpReceive *http_receive);

/**
 * @internal
 * @brief Handles a complete request: it serves its file, runs its endpoint or the handler of the requests that
 * no endpoint handles, and answers with 500 the one that was not answered.
 *
 * A request with HttpReceive::authorize_pending is authorized first, a rejected one is not handled.
 *
 * @param[in,out] http_receive the receive
 */
CERVER_HIDDEN void http_receive_dispatch (HttpReceive *http_receive);

/**
 * @internal
 * @brief What follows the handler of a request that deferred its response: the middlewares that run after it, the end
 * of its stream, and the 500 of a request that was completed without a response.
 *
 * @param[in,out] http_receive the receive, of the thread that ends the request
 * @since 2.2
 */
CERVER_HIDDEN void http_receive_dispatch_end (HttpReceive *http_receive);

/**
 * @internal
 * @brief Looks at the client of a request that another thread can be answering: nothing of the receive is written.
 *
 * @param[in] http_receive the receive
 * @return true when nobody waits for its response
 * @since 2.2
 */
CERVER_HIDDEN bool http_receive_socket_is_gone (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Sets the body of an authorized request to be read by pieces by its handler, when its endpoint asked for it
 * and a body follows: its parser stays before the body, and the request is handled with
 * http_receive_dispatch_streamed ().
 *
 * @param[in,out] http_receive the receive
 * @return true when the handler reads the body by pieces
 * @since 2.1b-34
 */
CERVER_HIDDEN bool http_receive_body_stream (HttpReceive *http_receive);

/**
 * @internal
 * @brief Handles a request whose handler reads its body by pieces, from the buffer of its HttpReceive::source.
 *
 * @param[in,out] http_receive the receive
 * @param[in] length the bytes that the buffer has
 * @param[in] position where the ones that were not parsed start
 * @since 2.1b-34
 */
CERVER_HIDDEN void http_receive_dispatch_streamed (
	HttpReceive *http_receive, const size_t length, const size_t position
);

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
 * @brief Starts the clock and the deadlines of a request again, when the first bytes of the next request of a
 * connection that was kept arrive: the time that the connection waited idle is not the one of the request.
 *
 * @param[in,out] http_receive the receive, after http_receive_reset ()
 */
CERVER_HIDDEN void http_receive_request_arrived (HttpReceive *http_receive);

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
 * @brief The most milliseconds, in total, that an event loop, or the thread of the rejected connections, reads what the
 * client of a rejected request still sends: no thread that handles requests waits for it, so it can be longer than
 * HTTP_RECEIVE_DRAIN_TIMEOUT.
 */
#define HTTP_CONNECTION_DRAIN_TIMEOUT				30000

/** @internal @brief The most milliseconds that they wait for more data of the client of a rejected request. */
#define HTTP_CONNECTION_DRAIN_IDLE_TIMEOUT			5000

/**
 * @internal
 * @brief The milliseconds of HTTP_RECEIVE_DRAIN_TIMEOUT when the drain of the cerver expired: the wait has to end before
 * its grace does.
 */
#define HTTP_RECEIVE_DRAIN_EXPIRED_MILLISECONDS		(1 << 8)

/** @internal @brief The milliseconds between the looks for that drain of a thread that waits for a client to close. */
#define HTTP_RECEIVE_DRAIN_LOOK						(1 << 6)

/**
 * @internal
 * @brief Returns the most milliseconds that a connection that ends waits for its client to close it.
 *
 * @param[in] cerver the cerver, it must not be NULL
 */
CERVER_HIDDEN u32 http_receive_drain_timeout (const Cerver *cerver);

/**
 * @internal
 * @brief Looks, without waiting and without reading it, if the next request of a connection is complete in its socket:
 * a cerver that stops only answers the ones that are, so it does not wait for what their clients did not send.
 *
 * One of a connection with TLS, one that does not fit in the buffer, and one that asks for an upgrade are not found.
 *
 * @param[in] http_receive the receive of the connection, that is between two requests
 * @param[out] buffer where what the socket has is copied to look at it
 * @param[in] size the size of the buffer
 * @return true when the next read of the connection has its whole request
 */
CERVER_HIDDEN bool http_receive_next_is_whole (const HttpReceive *http_receive, char *buffer, const size_t size);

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
 * @param[in,out] http_receive the receive, with what its request says of itself already set
 * @return 0 to continue, not 0 when the request was rejected
 */
CERVER_HIDDEN int http_receive_handle_headers_web_socket (HttpReceive *http_receive);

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
 * @brief Checks if a routes tree has all of its lists: a cerver without memory for one of them does not start.
 *
 * @param[in] tree the tree, it can be NULL
 * @return true if it has them
 */
CERVER_HIDDEN bool http_tree_is_complete (const struct _HttpTree *tree);

/**
 * @internal
 * @brief Starts the time of a request that is complete, with the time of its endpoint (http_endpoint_set_timeout ());
 * nothing is done in a request that already has it.
 *
 * @param[in,out] http_receive the receive, with its endpoint
 * @param[in] now the milliseconds of the monotonic clock
 * @since 2.3
 */
CERVER_HIDDEN void http_receive_time_start (HttpReceive *http_receive, const u64 now);

#ifdef __cplusplus
}
#endif

#endif
