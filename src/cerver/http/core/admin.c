#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cerver/version.h"

#include "cerver/core/cerver.h"
#include "cerver/events/internal.h"
#include "cerver/system/system.h"

#include "cerver/http/core/admin.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/limiter.h"
#include "cerver/http/core/metrics.h"
#include "cerver/http/core/pool.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/core/stats.h"
#include "cerver/http/json/json.h"
#include "cerver/http/json/value.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/security/auth.h"
#include "cerver/http/websockets/registry.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/worker.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

// the decimal status code, the key of the responses by status
#define HTTP_ADMIN_STATUS_CODE_SIZE				8

static const char *any_origin = { "*" };

HttpAdminFileSystemStats *http_admin_file_system_stats_new (void) {

	HttpAdminFileSystemStats *stats = (HttpAdminFileSystemStats *) malloc (sizeof (HttpAdminFileSystemStats));
	if (stats) {
		(void) memset (stats, 0, sizeof (HttpAdminFileSystemStats));
	}

	return stats;

}

void http_admin_file_system_stats_delete (void *stats_ptr) {

	if (stats_ptr) {
		free (stats_ptr);
	}

}

HttpAdminFileSystemStats *http_admin_file_system_stats_create (
	const char *path
) {

	HttpAdminFileSystemStats *stats = http_admin_file_system_stats_new ();
	if (stats) {
		(void) c_string_copy_bounded (stats->path, path, HTTP_ADMIN_FILE_SYSTEM_STATS_PATH_SIZE);
		stats->path_len = strlen (stats->path);
	}

	return stats;

}

static void http_cerver_admin_generate_info_json_internal (
	const Cerver *cerver, json_t *json
) {

	(void) json_object_set_new (
		json, "name", json_string (cerver->info->name)
	);

	(void) json_object_set_new (
		json, "alias", json_string (cerver->info->alias)
	);

	(void) json_object_set_new (
		json, "time_started", json_integer ((json_int_t) cerver->info->time_started)
	);

	// the uptime is computed for each response: the threads answer at the same time,
	// and the one that the cerver keeps (cerver_update_uptime ()) is written without a lock
	(void) json_object_set_new (
		json, "uptime", json_integer ((json_int_t) (time (NULL) - cerver->info->time_started))
	);

}

static json_t *http_cerver_admin_generate_version_json (void) {

	json_t *version_object = json_object ();

	(void) json_object_set_new (
		version_object, "name", json_string (CERVER_VERSION_NAME)
	);

	(void) json_object_set_new (
		version_object, "date", json_string (CERVER_VERSION_DATE)
	);

	(void) json_object_set_new (
		version_object, "time", json_string (CERVER_VERSION_TIME)
	);

	(void) json_object_set_new (
		version_object, "author", json_string (CERVER_VERSION_AUTHOR)
	);

	return version_object;

}

char *http_cerver_admin_generate_info_json (
	const HttpCerver *http_cerver
) {

	char *json_string = NULL;

	json_t *json = json_object ();
	if (json) {
		http_cerver_admin_generate_info_json_internal (
			http_cerver->cerver, json
		);

		(void) json_object_set_new (
			json,
			"version",
			http_cerver_admin_generate_version_json ()
		);

		json_string = json_dumps (json, 0);

		json_decref (json);
	}

	return json_string;

}

static void http_cerver_admin_handler_general_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	(void) json_object_set_new (
		json, "main_routes", json_integer ((json_int_t) http_cerver->routes->size)
	);

	size_t total_handlers = 0;
	size_t children_routes = http_cerver_stats_get_children_routes (
		http_cerver, &total_handlers
	);

	(void) json_object_set_new (
		json, "children_routes", json_integer ((json_int_t) children_routes)
	);

	(void) json_object_set_new (
		json, "total_handlers", json_integer ((json_int_t) total_handlers)
	);

}

static json_t *http_cerver_admin_handler_single_route_handler_stats (
	const HttpRequestMethod method, const HttpRouteStats *route_stats
) {

	// the stats are updated with atomic operations while the requests are handled
	HttpRouteStats snapshot;
	(void) memset (&snapshot, 0, sizeof (HttpRouteStats));
	http_route_stats_snapshot (route_stats, &snapshot);
	const HttpRouteStats *stats = &snapshot;

	json_t *handler_object = json_object ();

	(void) json_object_set_new (
		handler_object, "method", json_string (http_request_method_to_string (method))
	);

	(void) json_object_set_new (
		handler_object, "requests", json_integer ((json_int_t) stats->n_requests)
	);

	(void) json_object_set_new (
		handler_object, "min_process_time", json_real (stats->first ? 0 : stats->min_process_time)
	);

	(void) json_object_set_new (
		handler_object, "max_process_time", json_real (stats->max_process_time)
	);

	(void) json_object_set_new (
		handler_object, "mean_process_time", json_real (stats->mean_process_time)
	);

	(void) json_object_set_new (
		handler_object, "min_request_size", json_integer ((json_int_t) (stats->first ? 0 : stats->min_request_size))
	);

	(void) json_object_set_new (
		handler_object, "max_request_size", json_integer ((json_int_t) stats->max_request_size)
	);

	(void) json_object_set_new (
		handler_object, "mean_request_size", json_integer ((json_int_t) stats->mean_request_size)
	);

	(void) json_object_set_new (
		handler_object, "min_response_size", json_integer ((json_int_t) (stats->first ? 0 : stats->min_response_size))
	);

	(void) json_object_set_new (
		handler_object, "max_response_size", json_integer ((json_int_t) stats->max_response_size)
	);

	(void) json_object_set_new (
		handler_object, "mean_response_size", json_integer ((json_int_t) stats->mean_response_size)
	);

	return handler_object;

}

static json_t *http_cerver_admin_handler_single_route_handler_files_stats (
	const HttpRouteFileStats *route_file_stats
) {

	HttpRouteFileStats snapshot;
	(void) memset (&snapshot, 0, sizeof (HttpRouteFileStats));
	http_route_file_stats_snapshot (route_file_stats, &snapshot);
	const HttpRouteFileStats *file_stats = &snapshot;

	json_t *files_object = json_object ();

	(void) json_object_set_new (
		files_object, "n_uploaded_files", json_integer ((json_int_t) file_stats->n_uploaded_files)
	);

	(void) json_object_set_new (
		files_object, "min_n_files", json_integer ((json_int_t) file_stats->min_n_files)
	);

	(void) json_object_set_new (
		files_object, "max_n_files", json_integer ((json_int_t) file_stats->max_n_files)
	);

	(void) json_object_set_new (
		files_object, "mean_n_files", json_real (file_stats->mean_n_files)
	);

	(void) json_object_set_new (
		files_object, "min_file_size", json_integer ((json_int_t) file_stats->min_file_size)
	);

	(void) json_object_set_new (
		files_object, "max_file_size", json_integer ((json_int_t) file_stats->max_file_size)
	);

	(void) json_object_set_new (
		files_object, "mean_file_size", json_real (file_stats->mean_file_size)
	);

	return files_object;

}

static json_t *http_cerver_admin_handler_single_route_handlers_stats (
	const HttpRoute *route
) {

	json_t *handlers_array = json_array ();

	json_t *handler_object = NULL;
	HttpRequestMethod method = (HttpRequestMethod) REQUEST_METHOD_UNDEFINED;
	for (unsigned int i = 0; i < HTTP_HANDLERS_COUNT; i++) {
		if (route->handlers[i] && route->stats[i]) {
			method = (HttpRequestMethod) i;
			handler_object = http_cerver_admin_handler_single_route_handler_stats (
				method, route->stats[i]
			);

			if (
				(route->modifier == HTTP_ROUTE_MODIFIER_MULTI_PART)
				&& (method == REQUEST_METHOD_POST)
			) {
				json_t *files_object = http_cerver_admin_handler_single_route_handler_files_stats (
					route->file_stats
				);

				(void) json_object_set_new (handler_object, "files", files_object);
			}

			(void) json_array_append_new (handlers_array, handler_object);
		}
	}

	return handlers_array;

}

static json_t *http_cerver_admin_handler_single_child_stats (
	const HttpRoute *child
) {

	json_t *child_object = json_object ();

	(void) json_object_set_new (
		child_object, "route", json_string (child->route->str)
	);

	if (child->modifier == HTTP_ROUTE_MODIFIER_MULTI_PART) {
		(void) json_object_set_new (
			child_object, "modifier",
			json_string (http_route_modifier_to_string (child->modifier))
		);
	}

	json_t *handlers_array = http_cerver_admin_handler_single_route_handlers_stats (child);
	(void) json_object_set_new (
		child_object, "handlers", handlers_array
	);

	return child_object;

}

static json_t *http_cerver_admin_handler_single_route_children_stats (
	const HttpRoute *route
) {

	json_t *children_array = json_array ();

	json_t *child_object = NULL;
	for (ListElement *le = dlist_start (route->children); le; le = le->next) {
		child_object = http_cerver_admin_handler_single_child_stats ((HttpRoute *) le->data);

		(void) json_array_append_new (children_array, child_object);
	}

	return children_array;

}

static json_t *http_cerver_admin_handler_single_route_stats (
	const HttpRoute *route
) {

	json_t *route_object = json_object ();

	(void) json_object_set_new (
		route_object, "route", json_string (route->route->str)
	);

	if (route->modifier == HTTP_ROUTE_MODIFIER_MULTI_PART) {
		(void) json_object_set_new (
			route_object, "modifier",
			json_string (http_route_modifier_to_string (route->modifier))
		);
	}

	json_t *handlers_array = http_cerver_admin_handler_single_route_handlers_stats (route);
	(void) json_object_set_new (
		route_object, "handlers", handlers_array
	);

	json_t *children_array = http_cerver_admin_handler_single_route_children_stats (route);
	(void) json_object_set_new (
		route_object, "children", children_array
	);

	return route_object;

}

static void http_cerver_admin_handler_routes_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	json_t *routes_array = json_array ();

	json_t *route_object = NULL;
	for (ListElement *le = dlist_start (http_cerver->routes); le; le = le->next) {
		route_object = http_cerver_admin_handler_single_route_stats (
			(const HttpRoute *) le->data
		);

		(void) json_array_append_new (routes_array, route_object);
	}

	(void) json_object_set_new (
		json, "routes", routes_array
	);

}

static json_t *http_cerver_admin_handler_endpoint_stats (
	const HttpEndpoint *endpoint
) {

	json_t *endpoint_object = http_cerver_admin_handler_single_route_handler_stats (
		endpoint->method, endpoint->stats
	);

	(void) json_object_set_new (
		endpoint_object, "route", json_string (endpoint->path->str)
	);

	if (endpoint->resolved.modifier == HTTP_ROUTE_MODIFIER_MULTI_PART) {
		(void) json_object_set_new (
			endpoint_object, "files",
			http_cerver_admin_handler_single_route_handler_files_stats (endpoint->file_stats)
		);
	}

	return endpoint_object;

}

// the endpoints of a group and of its subgroups
static void http_cerver_admin_handler_group_stats (
	const HttpGroup *group, json_t *endpoints_array
) {

	for (ListElement *le = dlist_start (group->endpoints); le; le = le->next) {
		(void) json_array_append_new (
			endpoints_array,
			http_cerver_admin_handler_endpoint_stats ((const HttpEndpoint *) le->data)
		);
	}

	for (ListElement *le = dlist_start (group->groups); le; le = le->next) {
		http_cerver_admin_handler_group_stats ((const HttpGroup *) le->data, endpoints_array);
	}

}

// the endpoints that were registered with groups
static void http_cerver_admin_handler_endpoints_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	json_t *endpoints_array = json_array ();

	for (ListElement *le = dlist_start (http_cerver->tree->groups); le; le = le->next) {
		http_cerver_admin_handler_group_stats ((const HttpGroup *) le->data, endpoints_array);
	}

	(void) json_object_set_new (
		json, "endpoints", endpoints_array
	);

}

static void http_cerver_admin_handler_requests_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	(void) json_object_set_new (
		json, "n_incompleted_requests", json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_incompleted_requests))
	);

	(void) json_object_set_new (
		json, "n_unhandled_requests", json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_unhandled_requests))
	);

	(void) json_object_set_new (
		json, "n_catch_all_requests", json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_catch_all_requests))
	);

	(void) json_object_set_new (
		json, "n_failed_auth_requests", json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_failed_auth_requests))
	);

	(void) json_object_set_new (
		json, "n_limited_requests", json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_limited_requests))
	);

	(void) json_object_set_new (
		json, "n_timeout_requests", json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_timeout_requests))
	);

	(void) json_object_set_new (
		json, "n_unanswered_requests", json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_unanswered_requests))
	);

	(void) json_object_set_new (
		json, "n_failed_responses", json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_failed_responses))
	);

}

// the responses sent by their status code, only the codes that were sent
static void http_cerver_admin_handler_responses_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	json_t *responses = json_object ();

	char code[HTTP_ADMIN_STATUS_CODE_SIZE] = { 0 };
	for (size_t status = 0; status < HTTP_CERVER_RESPONSES_STATUS_SIZE; status++) {
		const size_t count = CERVER_STATS_GET (http_cerver->n_responses_by_status[status]);
		if (count) {
			(void) snprintf (code, HTTP_ADMIN_STATUS_CODE_SIZE, "%zu", status);
			(void) json_object_set_new (responses, code, json_integer ((json_int_t) count));
		}
	}

	(void) json_object_set_new (json, "n_responses_by_status", responses);

}

// the requests whose client left, by stage and reason, and the ones that vanished, by stage
static void http_cerver_admin_handler_gone_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	json_t *aborted = json_object ();
	json_t *vanished = json_object ();

	for (unsigned int stage = 0; stage < HTTP_STAGES; stage++) {
		json_t *reasons = json_object ();
		for (unsigned int reason = 0; reason < HTTP_ABORT_REASONS; reason++) {
			(void) json_object_set_new (
				reasons, http_abort_reason_label ((HttpAbortReason) reason),
				json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_aborted_requests[stage][reason]))
			);
		}

		(void) json_object_set_new (aborted, http_stage_label ((HttpStage) stage), reasons);

		(void) json_object_set_new (
			vanished, http_stage_label ((HttpStage) stage),
			json_integer ((json_int_t) CERVER_STATS_GET (http_cerver->n_vanished_requests[stage]))
		);
	}

	(void) json_object_set_new (json, "n_aborted_requests", aborted);
	(void) json_object_set_new (json, "n_vanished_requests", vanished);

}

static void http_cerver_admin_web_socket_value (
	json_t *web_sockets, const char *name, const u64 value
) {

	(void) json_object_set_new (web_sockets, name, json_integer ((json_int_t) value));

}

// the WebSocket connections that are open, what they did and how they ended
static void http_cerver_admin_handler_web_socket_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	HttpWebSocketStats stats;
	if (!http_cerver_web_socket_get_stats (http_cerver, &stats)) {
		json_t *web_sockets = json_object ();

		http_cerver_admin_web_socket_value (web_sockets, "connections", stats.n_connections);
		http_cerver_admin_web_socket_value (web_sockets, "n_opened", stats.n_opened);
		http_cerver_admin_web_socket_value (web_sockets, "n_closed", stats.n_closed);
		http_cerver_admin_web_socket_value (web_sockets, "n_messages_received", stats.n_messages_received);
		http_cerver_admin_web_socket_value (web_sockets, "n_messages_sent", stats.n_messages_sent);
		http_cerver_admin_web_socket_value (web_sockets, "n_bytes_received", stats.n_bytes_received);
		http_cerver_admin_web_socket_value (web_sockets, "n_bytes_sent", stats.n_bytes_sent);
		http_cerver_admin_web_socket_value (web_sockets, "n_failed_sends", stats.n_slow);
		http_cerver_admin_web_socket_value (web_sockets, "n_dropped", stats.n_dropped);
		http_cerver_admin_web_socket_value (web_sockets, "n_drains", stats.n_drains);
		http_cerver_admin_web_socket_value (web_sockets, "queued_bytes", stats.n_queued_bytes);
		http_cerver_admin_web_socket_value (web_sockets, "n_errors", stats.n_errors);

		json_t *rejected = json_object ();
		for (unsigned int rejection = 0; rejection < HTTP_WEB_SOCKET_REJECTIONS; rejection++) {
			http_cerver_admin_web_socket_value (
				rejected, http_web_socket_rejection_to_string ((HttpWebSocketRejection) rejection),
				stats.n_rejected[rejection]
			);
		}

		(void) json_object_set_new (web_sockets, "n_rejected", rejected);
		(void) json_object_set_new (json, "websockets", web_sockets);
	}

}

static void http_cerver_admin_value (
	json_t *json, const char *name, const size_t value
) {

	(void) json_object_set_new (json, name, json_integer ((json_int_t) value));

}

// a pool that has threads: what it has now and what it did
static json_t *http_cerver_admin_handler_pool_stats (const HttpPool *pool) {

	json_t *json = json_object ();

	ThpoolStats stats;
	thpool_get_stats (pool->thpool, &stats);

	(void) json_object_set_new (json, "name", json_string (pool->name));

	http_cerver_admin_value (json, "threads", thpool_get_num_threads_alive (pool->thpool));
	http_cerver_admin_value (json, "working", thpool_get_num_threads_working (pool->thpool));
	http_cerver_admin_value (json, "queued", thpool_get_queued (pool->thpool));
	http_cerver_admin_value (
		json, "parked", event_loop_group_lane_parked (pool->http_cerver->cerver, pool->index)
	);

	http_cerver_admin_value (json, "n_jobs", (size_t) stats.total_jobs);
	http_cerver_admin_value (json, "n_parked", (size_t) __atomic_load_n (&pool->n_parked, __ATOMIC_RELAXED));
	http_cerver_admin_value (
		json, "n_unavailable", (size_t) __atomic_load_n (&pool->n_unavailable, __ATOMIC_RELAXED)
	);
	http_cerver_admin_value (
		json, "parked_microseconds", (size_t) __atomic_load_n (&pool->parked_total_microseconds, __ATOMIC_RELAXED)
	);

	return json;

}

// the pools of the cerver that have threads, the first one is the thpool of the cerver;
// a cerver that has not started has none
static void http_cerver_admin_handler_pools_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	json_t *pools = json_array ();

	for (unsigned int idx = 0; idx < http_cerver->n_pools; idx++) {
		const HttpPool *pool = http_cerver->pools[idx];

		if (pool->thpool) {
			(void) json_array_append_new (pools, http_cerver_admin_handler_pool_stats (pool));
		}
	}

	(void) json_object_set_new (json, "pools", pools);

}

// the connections of the event loops: the ones that are open, the ones that wait for their next request
// and every one that was accepted
static void http_cerver_admin_handler_loops_stats (
	const Cerver *cerver, json_t *connections
) {

	http_cerver_admin_value (connections, "open", event_loop_group_connections (cerver));
	http_cerver_admin_value (connections, "idle", event_loop_group_idle (cerver));
	http_cerver_admin_value (connections, "n_accepted", (size_t) event_loop_group_accepted (cerver));

}

// the connections that were reused, and the ones that ended with their requests
static void http_cerver_admin_handler_connections_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	json_t *connections = json_object ();

	size_t ended = 0;
	for (unsigned int i = 0; i < HTTP_CERVER_CONNECTION_REQUESTS_BUCKETS; i++) {
		ended += CERVER_STATS_GET (http_cerver->connection_requests[i]);
	}

	http_cerver_admin_value (connections, "n_reused", CERVER_STATS_GET (http_cerver->n_reused_connections));
	http_cerver_admin_value (connections, "n_followed", CERVER_STATS_GET (http_cerver->n_followed_requests));
	http_cerver_admin_value (connections, "n_pool_read", CERVER_STATS_GET (http_cerver->n_pool_read_requests));
	http_cerver_admin_value (connections, "n_ended", ended);
	http_cerver_admin_value (connections, "n_requests", CERVER_STATS_GET (http_cerver->n_connection_requests));

	if (http_cerver->cerver && http_cerver->cerver->event_loops) {
		http_cerver_admin_handler_loops_stats (http_cerver->cerver, connections);
	}

	(void) json_object_set_new (json, "connections", connections);

}

// the requests of the health and the ready routes, and what the uploads wrote
static void http_cerver_admin_handler_health_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	http_cerver_admin_value (json, "n_health_requests", CERVER_STATS_GET (http_cerver->n_health_requests));
	http_cerver_admin_value (json, "n_ready_requests", CERVER_STATS_GET (http_cerver->n_ready_requests));
	http_cerver_admin_value (json, "n_not_ready_requests", CERVER_STATS_GET (http_cerver->n_not_ready_requests));

	http_cerver_admin_value (
		json, "uploads_write_microseconds", CERVER_STATS_GET (http_cerver->uploads_write_microseconds)
	);

	http_cerver_admin_value (json, "uploads_write_bytes", CERVER_STATS_GET (http_cerver->uploads_write_bytes));

}

// the requests that each limiter rejected
static void http_cerver_admin_handler_limiters_stats (
	const HttpCerver *http_cerver, json_t *json
) {

	json_t *limiters = json_array ();

	for (const ListElement *le = http_cerver_limiters_first (http_cerver); le; le = le->next) {
		const HttpLimiter *limiter = (const HttpLimiter *) le->data;

		json_t *stats = json_object ();
		(void) json_object_set_new (stats, "name", json_string (limiter->name->str));
		(void) json_object_set_new (stats, "n_limited", json_integer ((json_int_t) CERVER_STATS_GET (limiter->n_limited)));
		(void) json_object_set_new (stats, "n_saturated", json_integer ((json_int_t) CERVER_STATS_GET (limiter->n_saturated)));
		(void) json_object_set_new (stats, "n_replaced", json_integer ((json_int_t) CERVER_STATS_GET (limiter->n_replaced)));

		(void) json_array_append_new (limiters, stats);
	}

	(void) json_object_set_new (json, "limiters", limiters);

}

char *http_cerver_admin_generate_routes_stats_json (
	const HttpCerver *http_cerver
) {

	char *json_string = NULL;

	json_t *json = json_object ();
	if (json) {
		http_cerver_admin_handler_general_stats (http_cerver, json);

		http_cerver_admin_handler_routes_stats (http_cerver, json);

		http_cerver_admin_handler_endpoints_stats (http_cerver, json);

		http_cerver_admin_handler_requests_stats (http_cerver, json);

		http_cerver_admin_handler_responses_stats (http_cerver, json);

		http_cerver_admin_handler_gone_stats (http_cerver, json);

		http_cerver_admin_handler_web_socket_stats (http_cerver, json);

		http_cerver_admin_handler_pools_stats (http_cerver, json);

		http_cerver_admin_handler_connections_stats (http_cerver, json);

		http_cerver_admin_handler_health_stats (http_cerver, json);

		http_cerver_admin_handler_limiters_stats (http_cerver, json);

		json_string = json_dumps (json, 0);

		json_decref (json);
	}

	return json_string;

}

static json_t *http_cerver_admin_handler_single_file_systems_stats (
	const HttpAdminFileSystemStats *admin_file_system
) {

	(void) system_get_stats (
		admin_file_system->path, (FileSystemStats *) &admin_file_system->stats
	);

	#ifdef HTTP_ADMIN_DEBUG
	system_print_stats (&admin_file_system->stats);
	#endif

	json_t *file_system_object = json_object ();

	if (file_system_object) {
		(void) json_object_set_new (
			file_system_object, "path", json_string (admin_file_system->path)
		);

		(void) json_object_set_new (
			file_system_object, "total", json_real (admin_file_system->stats.total)
		);

		(void) json_object_set_new (
			file_system_object, "available", json_real (admin_file_system->stats.available)
		);

		(void) json_object_set_new (
			file_system_object, "used", json_real (admin_file_system->stats.used)
		);

		(void) json_object_set_new (
			file_system_object, "used_percentage", json_real (admin_file_system->stats.used_percentage)
		);
	}

	return file_system_object;

}

char *http_cerver_admin_generate_file_systems_stats_json (
	const HttpCerver *http_cerver
) {

	char *json_string = NULL;

	(void) pthread_mutex_lock ((pthread_mutex_t *) http_cerver->admin_mutex);

	json_t *json = json_object ();
	if (json) {
		json_t *file_systems_array = json_array ();

		json_t *file_system_object = NULL;
		for (ListElement *le = dlist_start (http_cerver->admin_file_systems_stats); le; le = le->next) {
			file_system_object = http_cerver_admin_handler_single_file_systems_stats (
				(const HttpAdminFileSystemStats *) le->data
			);

			if (file_system_object) {
				(void) json_array_append_new (file_systems_array, file_system_object);
			}
		}

		(void) json_object_set_new (
			json, "filesystems", file_systems_array
		);

		json_string = json_dumps (json, 0);

		json_decref (json);
	}

	(void) pthread_mutex_unlock ((pthread_mutex_t *) http_cerver->admin_mutex);

	return json_string;

}

static json_t *worker_state_to_json (Worker *worker) {

	json_t *worker_object = json_object ();

	if (worker_object) {
		(void) json_object_set_new (
			worker_object, "id", json_integer ((json_int_t) worker->id)
		);

		(void) json_object_set_new (
			worker_object, "name", json_string (worker->name)
		);

		(void) json_object_set_new (
			worker_object, "state",
			json_string (
				worker_state_to_string (worker_get_state (worker))
			)
		);
	}

	return worker_object;

}

char *http_cerver_admin_generate_workers_json (
	const HttpCerver *http_cerver
) {

	char *json_string = NULL;

	json_t *json = json_object ();
	if (json) {
		json_t *workers_array = json_array ();

		json_t *worker_object = NULL;
		for (ListElement *le = dlist_start (http_cerver->admin_workers); le; le = le->next) {
			worker_object = worker_state_to_json ((Worker *) le->data);

			if (worker_object) {
				(void) json_array_append_new (workers_array, worker_object);
			}
		}

		(void) json_object_set_new (json, "workers", workers_array);

		json_string = json_dumps (json, 0);

		json_decref (json);
	}

	return json_string;

}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

// sets "Access-Control-Allow-Origin" header
// returns 0 when the origin was set, 1 when the request has none that is allowed
static inline u8 http_cerver_admin_response_set_allow_origin_header (
	const HttpReceive *http_receive, HttpResponse *response
) {

	return http_receive->http_cerver->admin_origin.len ?
		http_response_add_cors_header (
			response,
			http_receive->http_cerver->admin_origin.value
		) : http_response_add_whitelist_cors_header_from_request (
			http_receive, response
		);

}

// sets "Access-Control-Allow-Methods" header based on config
static inline void http_cerver_admin_response_set_allow_methods_header (
	const HttpReceive *http_receive, HttpResponse *response
) {

	if (http_receive->http_cerver->enable_admin_head_handlers) {
		(void) http_response_add_header (
			response,
			HTTP_HEADER_ACCESS_CONTROL_ALLOW_METHODS,
			"GET, HEAD, OPTIONS"
		);
	}

	else {
		(void) http_response_add_header (
			response,
			HTTP_HEADER_ACCESS_CONTROL_ALLOW_METHODS,
			"GET, OPTIONS"
		);
	}

}

// sets "Access-Control-Allow-Credentials" header
static inline void http_cerver_admin_response_set_allow_credentials (
	const HttpReceive *http_receive, HttpResponse *response
) {

	if (http_receive->http_cerver->enable_admin_routes_auth) {
		(void) http_response_add_header (
			response,
			HTTP_HEADER_ACCESS_CONTROL_ALLOW_CREDENTIALS,
			"true"
		);
	}

}

// set CORS related headers based on HTTP config
// returns 0 when the origin of the request is allowed, 1 if not
static inline u8 http_cerver_admin_response_set_cors_headers (
	const HttpReceive *http_receive, HttpResponse *response
) {

	u8 retval = 1;

	if (http_receive->http_cerver->enable_admin_cors_headers) {
		// set "Access-Control-Allow-Origin" header
		retval = http_cerver_admin_response_set_allow_origin_header (
			http_receive, response
		);

		// set "Access-Control-Allow-Methods" header based on config
		http_cerver_admin_response_set_allow_methods_header (
			http_receive, response
		);

		// set "Access-Control-Allow-Credentials" header
		http_cerver_admin_response_set_allow_credentials (
			http_receive, response
		);
	}

	return retval;

}

// allows the headers that a preflight asks for, like the one of the token
// returns 1 when they do not fit in the response: without them the browser blocks the request
static inline u8 http_cerver_admin_response_set_allow_headers (
	const HttpReceive *http_receive, HttpResponse *response
) {

	const String *headers = http_receive->request->headers[HTTP_HEADER_ACCESS_CONTROL_REQUEST_HEADERS];

	return headers ? http_response_add_header (
		response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_HEADERS, headers->str
	) : 0;

}

// sends back a matching response to an OPTIONS preflight request
// that is generally sent to fetch CORS information
static inline void http_cerver_admin_send_options (
	const HttpReceive *http_receive
) {

	HttpResponse *response = http_response_get ();
	if (response) {
		// sets response's status to be 204 No Content
		http_response_set_status (response, HTTP_STATUS_NO_CONTENT);

		// set CORS related headers based on HTTP config
		const u8 origin_error = http_cerver_admin_response_set_cors_headers (
			http_receive, response
		);

		if (!origin_error && http_cerver_admin_response_set_allow_headers (http_receive, response)) {
			(void) http_response_send (header_fields_too_large_error, http_receive);
		}

		else {
			(void) http_response_compile_with_cerver (response, http_receive->http_cerver);

			(void) http_response_send (response, http_receive);
		}

		http_response_return (response);
	}

}

// sends back a response to a HEAD request
// that only includes the headers that would be returned
// if the HEAD request's URL was instead requested with GET
static inline void http_cerver_admin_send_head (
	const HttpReceive *http_receive,
	const size_t json_len
) {

	HttpResponse *response = http_response_get ();
	if (response) {
		http_response_set_status (response, HTTP_STATUS_OK);
		http_response_add_json_headers (response, json_len);

		// set CORS related headers based on HTTP config
		(void) http_cerver_admin_response_set_cors_headers (
			http_receive, response
		);

		(void) http_response_compile_with_cerver (response, http_receive->http_cerver);

		(void) http_response_send (response, http_receive);

		http_response_return (response);
	}

}

static inline void http_cerver_admin_send_response (
	const HttpReceive *http_receive,
	const HttpRequest *request,
	const char *json, const size_t json_len
) {

	HttpResponse *response = http_response_get ();
	if (response) {
		http_response_set_status (response, HTTP_STATUS_OK);
		http_response_add_json_headers (response, json_len);

		// set CORS related headers based on HTTP config
		(void) http_cerver_admin_response_set_cors_headers (
			http_receive, response
		);

		(void) http_response_set_data_ref (
			response, (void *) json, json_len
		);

		(void) http_response_compile_with_cerver (response, http_receive->http_cerver);

		(void) http_response_send (response, http_receive);

		http_response_return (response);
	}

}

// OPTIONS [top level]/cerver/info
// OPTIONS [top level]/cerver/stats
// OPTIONS [top level]/cerver/stats/filesystems
// OPTIONS [top level]/cerver/stats/workers
static void http_cerver_admin_options_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	http_cerver_admin_send_options (http_receive);

}

// the only origins that the admin CORS headers allow: the one of the admin or the ones of the whitelist
static bool http_cerver_admin_origin_is_allowed (
	const HttpCerver *http_cerver, const String *origin
) {

	const HttpOrigin *admin_origin = &http_cerver->admin_origin;

	return admin_origin->len ?
		(!strcmp (admin_origin->value, any_origin) || !strcmp (admin_origin->value, origin->str)) :
		http_response_origin_is_whitelisted (http_cerver, origin);

}

static void http_cerver_admin_info_head_handler (const HttpReceive *http_receive, const HttpRequest *request);
static void http_cerver_admin_info_handler (const HttpReceive *http_receive, const HttpRequest *request);
static void http_cerver_admin_stats_head_handler (const HttpReceive *http_receive, const HttpRequest *request);
static void http_cerver_admin_stats_handler (const HttpReceive *http_receive, const HttpRequest *request);
static void http_cerver_admin_file_systems_head_handler (const HttpReceive *http_receive, const HttpRequest *request);
static void http_cerver_admin_file_systems_handler (const HttpReceive *http_receive, const HttpRequest *request);
static void http_cerver_admin_workers_head_handler (const HttpReceive *http_receive, const HttpRequest *request);
static void http_cerver_admin_workers_handler (const HttpReceive *http_receive, const HttpRequest *request);
static void http_cerver_admin_metrics_handler (const HttpReceive *http_receive, const HttpRequest *request);

// the handlers of the admin routes and the metrics, that have a pool of their own (HTTP_POOL_ADMIN_NAME)
bool http_cerver_admin_is_handler (const HttpHandler handler) {

	return (handler == http_cerver_admin_options_handler)
		|| (handler == http_cerver_admin_info_head_handler)
		|| (handler == http_cerver_admin_info_handler)
		|| (handler == http_cerver_admin_stats_head_handler)
		|| (handler == http_cerver_admin_stats_handler)
		|| (handler == http_cerver_admin_file_systems_head_handler)
		|| (handler == http_cerver_admin_file_systems_handler)
		|| (handler == http_cerver_admin_workers_head_handler)
		|| (handler == http_cerver_admin_workers_handler)
		|| (handler == http_cerver_admin_metrics_handler);

}

bool http_cerver_admin_is_preflight (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;
	const HttpRequest *request = http_receive->request;
	const String *origin = request->headers[HTTP_HEADER_ORIGIN];

	return endpoint && (endpoint->handler == http_cerver_admin_options_handler)
		&& http_receive->http_cerver->enable_admin_cors_headers
		&& request->headers[HTTP_HEADER_ACCESS_CONTROL_REQUEST_METHOD]
		&& origin && http_cerver_admin_origin_is_allowed (http_receive->http_cerver, origin);

}

// HEAD [top level]/cerver/info
static void http_cerver_admin_info_head_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	char *info_json = http_cerver_admin_generate_info_json (
		http_cerver
	);

	if (info_json) {
		http_cerver_admin_send_head (
			http_receive, strlen (info_json)
		);

		free (info_json);
	}

	else {
		(void) http_response_send (server_error, http_receive);
	}

}

// GET [top level]/cerver/info
static void http_cerver_admin_info_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	char *info_json = http_cerver_admin_generate_info_json (
		http_cerver
	);

	if (info_json) {
		http_cerver_admin_send_response (
			http_receive, request,
			info_json, strlen (info_json)
		);

		free (info_json);
	}

	else {
		(void) http_response_send (server_error, http_receive);
	}

}

// HEAD [top level]/cerver/stats
static void http_cerver_admin_stats_head_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	char *routes_json = http_cerver_admin_generate_routes_stats_json (
		http_cerver
	);

	if (routes_json) {
		http_cerver_admin_send_head (
			http_receive, strlen (routes_json)
		);

		free (routes_json);
	}

	else {
		(void) http_response_send (server_error, http_receive);
	}

}

// GET [top level]/cerver/stats
static void http_cerver_admin_stats_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	char *routes_json = http_cerver_admin_generate_routes_stats_json (
		http_cerver
	);

	if (routes_json) {
		http_cerver_admin_send_response (
			http_receive, request,
			routes_json, strlen (routes_json)
		);

		free (routes_json);
	}

	else {
		(void) http_response_send (server_error, http_receive);
	}

}

// HEAD [top level]/cerver/stats/filesystems
static void http_cerver_admin_file_systems_head_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	char *file_systems_json = http_cerver_admin_generate_file_systems_stats_json (
		http_cerver
	);

	if (file_systems_json) {
		http_cerver_admin_send_head (
			http_receive, strlen (file_systems_json)
		);

		free (file_systems_json);
	}

	else {
		(void) http_response_send (server_error, http_receive);
	}

}

// GET [top level]/cerver/stats/filesystems
static void http_cerver_admin_file_systems_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	char *file_systems_json = http_cerver_admin_generate_file_systems_stats_json (
		http_cerver
	);

	if (file_systems_json) {
		http_cerver_admin_send_response (
			http_receive, request,
			file_systems_json, strlen (file_systems_json)
		);

		free (file_systems_json);
	}

	else {
		(void) http_response_send (server_error, http_receive);
	}

}

// HEAD [top level]/cerver/stats/workers
static void http_cerver_admin_workers_head_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	char *workers_json = http_cerver_admin_generate_workers_json (
		http_cerver
	);

	if (workers_json) {
		http_cerver_admin_send_head (
			http_receive, strlen (workers_json)
		);

		free (workers_json);
	}

	else {
		(void) http_response_send (server_error, http_receive);
	}

}

// GET [top level]/cerver/stats/workers
static void http_cerver_admin_workers_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	char *workers_json = http_cerver_admin_generate_workers_json (
		http_cerver
	);

	if (workers_json) {
		http_cerver_admin_send_response (
			http_receive, request,
			workers_json, strlen (workers_json)
		);

		free (workers_json);
	}

	else {
		(void) http_response_send (server_error, http_receive);
	}

}

static void http_cerver_admin_send_metrics (
	const HttpReceive *http_receive, const String *metrics
) {

	HttpResponse *response = http_response_get ();
	if (response) {
		http_response_set_status (response, HTTP_STATUS_OK);
		(void) http_response_add_header (response, HTTP_HEADER_CONTENT_TYPE, HTTP_METRICS_CONTENT_TYPE);
		(void) http_response_add_content_length_header (response, metrics->len);

		(void) http_cerver_admin_response_set_cors_headers (http_receive, response);

		(void) http_response_set_data_ref (response, metrics->str, metrics->len);

		(void) http_response_send (response, http_receive);

		http_response_return (response);
	}

}

// GET [top level]/cerver/metrics
// HEAD [top level]/cerver/metrics
static void http_cerver_admin_metrics_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	String *metrics = http_cerver_metrics_generate (http_receive->http_cerver);
	if (metrics) {
		http_cerver_admin_send_metrics (http_receive, metrics);

		str_delete (metrics);
	}

	else {
		(void) http_response_send (server_error, http_receive);
	}

}

#pragma GCC diagnostic pop

static void http_cerver_admin_route_set_auth (
	const HttpCerver *http_cerver,
	HttpRoute *admin_route
) {

	// the metrics must be available when the clients are being limited
	admin_route->limiter_exempt = true;

	if (http_cerver->enable_admin_routes_auth) {
		switch (http_cerver->admin_auth_type) {
			case HTTP_ROUTE_AUTH_TYPE_NONE: break;

			case HTTP_ROUTE_AUTH_TYPE_BEARER: {
				http_route_set_auth (admin_route, HTTP_ROUTE_AUTH_TYPE_BEARER);
				http_route_set_decode_data (
					admin_route,
					http_cerver->admin_decode_data,
					http_cerver->admin_delete_decoded_data
				);
			} break;

			case HTTP_ROUTE_AUTH_TYPE_CUSTOM: {
				http_route_set_auth (admin_route, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
				http_route_set_authentication_handler (
					admin_route, http_cerver->admin_auth_handler
				);
			} break;

			default: break;
		}
	}

}

static void http_cerver_admin_set_info_route (
	const HttpCerver *http_cerver, HttpRoute *top_level_route
) {

	// GET [top level]/cerver/info
	HttpRoute *info_route = http_route_create (
		REQUEST_METHOD_GET,  "cerver/info", http_cerver_admin_info_handler
	);

	if (http_cerver->enable_admin_head_handlers) {
		http_route_set_handler (
			info_route,
			REQUEST_METHOD_HEAD,
			http_cerver_admin_info_head_handler
		);
	}

	if (http_cerver->enable_admin_options_handlers) {
		http_route_set_handler (
			info_route,
			REQUEST_METHOD_OPTIONS,
			http_cerver_admin_options_handler
		);
	}

	http_cerver_admin_route_set_auth (http_cerver, info_route);

	http_route_set_custom_data (info_route, http_cerver->admin_routes_custom_data);

	http_route_child_add (top_level_route, info_route);

}

static void http_cerver_admin_set_stats_route (
	const HttpCerver *http_cerver, HttpRoute *top_level_route
) {

	// GET [top level]/cerver/stats
	HttpRoute *stats_route = http_route_create (
		REQUEST_METHOD_GET, "cerver/stats", http_cerver_admin_stats_handler
	);

	if (http_cerver->enable_admin_head_handlers) {
		http_route_set_handler (
			stats_route,
			REQUEST_METHOD_HEAD,
			http_cerver_admin_stats_head_handler
		);
	}

	if (http_cerver->enable_admin_options_handlers) {
		http_route_set_handler (
			stats_route,
			REQUEST_METHOD_OPTIONS,
			http_cerver_admin_options_handler
		);
	}

	http_cerver_admin_route_set_auth (http_cerver, stats_route);

	http_route_set_custom_data (stats_route, http_cerver->admin_routes_custom_data);

	http_route_child_add (top_level_route, stats_route);

}

static void http_cerver_admin_set_file_systems_route (
	const HttpCerver *http_cerver, HttpRoute *top_level_route
) {

	// GET [top level]/cerver/stats/filesystems
	HttpRoute *file_systems_route = http_route_create (
		REQUEST_METHOD_GET,
		"cerver/stats/filesystems",
		http_cerver_admin_file_systems_handler
	);

	if (http_cerver->enable_admin_head_handlers) {
		http_route_set_handler (
			file_systems_route,
			REQUEST_METHOD_HEAD,
			http_cerver_admin_file_systems_head_handler
		);
	}

	if (http_cerver->enable_admin_options_handlers) {
		http_route_set_handler (
			file_systems_route,
			REQUEST_METHOD_OPTIONS,
			http_cerver_admin_options_handler
		);
	}

	http_cerver_admin_route_set_auth (http_cerver, file_systems_route);

	http_route_set_custom_data (file_systems_route, http_cerver->admin_routes_custom_data);

	http_route_child_add (top_level_route, file_systems_route);

}

static void http_cerver_admin_set_workers_route (
	const HttpCerver *http_cerver, HttpRoute *top_level_route
) {

	// GET [top level]/cerver/stats/workers
	HttpRoute *workers_route = http_route_create (
		REQUEST_METHOD_GET,
		"cerver/stats/workers",
		http_cerver_admin_workers_handler
	);

	if (http_cerver->enable_admin_head_handlers) {
		http_route_set_handler (
			workers_route,
			REQUEST_METHOD_HEAD,
			http_cerver_admin_workers_head_handler
		);
	}

	if (http_cerver->enable_admin_options_handlers) {
		http_route_set_handler (
			workers_route,
			REQUEST_METHOD_OPTIONS,
			http_cerver_admin_options_handler
		);
	}

	http_cerver_admin_route_set_auth (http_cerver, workers_route);

	http_route_set_custom_data (workers_route, http_cerver->admin_routes_custom_data);

	http_route_child_add (top_level_route, workers_route);

}

static void http_cerver_admin_set_metrics_route (
	const HttpCerver *http_cerver, HttpRoute *top_level_route
) {

	// GET [top level]/cerver/metrics
	HttpRoute *metrics_route = http_route_create (
		REQUEST_METHOD_GET, "cerver/metrics", http_cerver_admin_metrics_handler
	);

	if (http_cerver->enable_admin_head_handlers) {
		http_route_set_handler (
			metrics_route,
			REQUEST_METHOD_HEAD,
			http_cerver_admin_metrics_handler
		);
	}

	if (http_cerver->enable_admin_options_handlers) {
		http_route_set_handler (
			metrics_route,
			REQUEST_METHOD_OPTIONS,
			http_cerver_admin_options_handler
		);
	}

	http_cerver_admin_route_set_auth (http_cerver, metrics_route);

	http_route_set_custom_data (metrics_route, http_cerver->admin_routes_custom_data);

	http_route_child_add (top_level_route, metrics_route);

}

u8 http_cerver_admin_init (
	const HttpCerver *http_cerver,
	HttpRoute *top_level_route
) {

	u8 retval = 1;

	if (top_level_route) {
		// GET [top level]/cerver/info
		if (http_cerver->enable_admin_info_route) {
			http_cerver_admin_set_info_route (
				http_cerver, top_level_route
			);
		}

		// GET [top level]/cerver/stats
		http_cerver_admin_set_stats_route (
			http_cerver, top_level_route
		);

		// GET [top level]/cerver/stats/filesystems
		http_cerver_admin_set_file_systems_route (
			http_cerver, top_level_route
		);

		// GET [top level]/cerver/stats/workers
		http_cerver_admin_set_workers_route (
			http_cerver, top_level_route
		);

		// GET [top level]/cerver/metrics
		http_cerver_admin_set_metrics_route (
			http_cerver, top_level_route
		);

		retval = 0;
	}

	return retval;

}

// the same auth of the admin routes of the first routes API,
// without its own auth an admin endpoint would inherit the one of its group
static void http_cerver_admin_endpoint_set_auth (
	const HttpCerver *http_cerver, HttpEndpoint *endpoint
) {

	if (http_cerver->enable_admin_routes_auth) {
		switch (http_cerver->admin_auth_type) {
			case HTTP_ROUTE_AUTH_TYPE_BEARER: {
				http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_BEARER);
				http_endpoint_set_decode_data (
					endpoint,
					http_cerver->admin_decode_data,
					http_cerver->admin_delete_decoded_data
				);
			} break;

			case HTTP_ROUTE_AUTH_TYPE_CUSTOM: {
				http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
				http_endpoint_set_authentication_handler (
					endpoint, http_cerver->admin_auth_handler
				);
			} break;

			default: {
				http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_NONE);
			} break;
		}
	}

	else {
		http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_NONE);
	}

	// the metrics must be available when the clients are being limited
	endpoint->settings.limiter_exempt = true;

	// the cerver owns the admin custom data
	http_endpoint_set_custom_data (
		endpoint, http_cerver->admin_routes_custom_data, NULL
	);

}

static void http_cerver_admin_group_endpoint (
	const HttpCerver *http_cerver, HttpGroup *group,
	const HttpRequestMethod method, const char *path, const HttpHandler handler
) {

	HttpEndpoint *endpoint = http_group_route_add (group, method, path, handler);
	if (endpoint) {
		http_cerver_admin_endpoint_set_auth (http_cerver, endpoint);
	}

}

// the GET endpoint of the path, with its HEAD and OPTIONS if they are enabled
static void http_cerver_admin_group_route (
	const HttpCerver *http_cerver, HttpGroup *group, const char *path,
	const HttpHandler handler, const HttpHandler head_handler
) {

	http_cerver_admin_group_endpoint (
		http_cerver, group, REQUEST_METHOD_GET, path, handler
	);

	if (http_cerver->enable_admin_head_handlers) {
		http_cerver_admin_group_endpoint (
			http_cerver, group, REQUEST_METHOD_HEAD, path, head_handler
		);
	}

	if (http_cerver->enable_admin_options_handlers) {
		http_cerver_admin_group_endpoint (
			http_cerver, group, REQUEST_METHOD_OPTIONS, path, http_cerver_admin_options_handler
		);
	}

}

u8 http_cerver_admin_group_init (
	const HttpCerver *http_cerver,
	HttpGroup *group
) {

	u8 retval = 1;

	if (group) {
		// GET [group]/cerver/info
		if (http_cerver->enable_admin_info_route) {
			http_cerver_admin_group_route (
				http_cerver, group, "cerver/info",
				http_cerver_admin_info_handler, http_cerver_admin_info_head_handler
			);
		}

		// GET [group]/cerver/stats
		http_cerver_admin_group_route (
			http_cerver, group, "cerver/stats",
			http_cerver_admin_stats_handler, http_cerver_admin_stats_head_handler
		);

		// GET [group]/cerver/stats/filesystems
		http_cerver_admin_group_route (
			http_cerver, group, "cerver/stats/filesystems",
			http_cerver_admin_file_systems_handler, http_cerver_admin_file_systems_head_handler
		);

		// GET [group]/cerver/stats/workers
		http_cerver_admin_group_route (
			http_cerver, group, "cerver/stats/workers",
			http_cerver_admin_workers_handler, http_cerver_admin_workers_head_handler
		);

		// GET [group]/cerver/metrics, a HEAD is answered without the body by the same handler
		http_cerver_admin_group_route (
			http_cerver, group, "cerver/metrics",
			http_cerver_admin_metrics_handler, http_cerver_admin_metrics_handler
		);

		retval = 0;
	}

	return retval;

}

#pragma region admin

// enables the ability to have admin routes
// to fetch cerver's HTTP stats
// the initial value is HTTP_CERVER_DEFAULT_ENABLE_ADMIN
void http_cerver_enable_admin_routes (
	HttpCerver *http_cerver, const bool enable
) {

	if (http_cerver) {
		http_cerver->enable_admin_routes = enable;
	}

}

// enables the ability to have an admin info route
// to fetch cerver's information
// the initial value is HTTP_CERVER_DEFAULT_ENABLE_ADMIN_INFO
void http_cerver_enable_admin_info_route (
	HttpCerver *http_cerver, const bool enable
) {

	if (http_cerver) {
		http_cerver->enable_admin_info_route = enable;
	}

}

// enables HTTP admin routes to handle HEAD requests
// the initial value is HTTP_CERVER_DEFAULT_ENABLE_ADMIN_HEADS
void http_cerver_enable_admin_head_handlers (
	HttpCerver *http_cerver, const bool enable
) {

	if (http_cerver) {
		http_cerver->enable_admin_head_handlers = enable;
	}

}

// enables HTTP admin routes to handle OPTIONS requests
// the initial value is HTTP_CERVER_DEFAULT_ENABLE_ADMIN_OPTIONS
void http_cerver_enable_admin_options_handlers (
	HttpCerver *http_cerver, const bool enable
) {

	if (http_cerver) {
		http_cerver->enable_admin_options_handlers = enable;
	}

}

// enables authentication in admin routes
// the initial value is HTTP_CERVER_DEFAULT_ENABLE_ADMIN_AUTH
void http_cerver_enable_admin_routes_authentication (
	HttpCerver *http_cerver, const HttpRouteAuthType auth_type
) {

	if (http_cerver) {
		http_cerver->enable_admin_routes_auth = true;
		http_cerver->admin_auth_type = auth_type;
	}

}

// sets the method to be used to decode incoming data from JWT
// and sets a method to delete it after use
// if no delete method is set, data won't be freed
void http_cerver_admin_routes_auth_set_decode_data (
	HttpCerver *http_cerver,
	void *(*decode_data)(void *), void (*delete_decoded_data)(void *)
) {

	if (http_cerver) {
		http_cerver->admin_decode_data = decode_data;
		http_cerver->admin_delete_decoded_data = delete_decoded_data;
	}

}

// works like http_cerver_enable_admin_routes_authentication ()
// but sets a method to decode data from a JWT into a json string
void http_cerver_admin_routes_auth_decode_to_json (
	HttpCerver *http_cerver
) {

	if (http_cerver) {
		http_cerver->admin_decode_data = http_decode_data_into_json;
		http_cerver->admin_delete_decoded_data = free;
	}

}

// sets a method to be used to handle auth in admin routes
// HTTP cerver must had been configured with HTTP_ROUTE_AUTH_TYPE_CUSTOM
// method must return 0 on success and 1 on error
void http_cerver_admin_routes_set_authentication_handler (
	HttpCerver *http_cerver,
	unsigned int (*authentication_handler)(
		const HttpReceive *http_receive,
		const HttpRequest *request
	)
) {

	if (http_cerver) {
		http_cerver->admin_auth_handler = authentication_handler;
	}

}

// sets a custom data reference to be set in all admin routes
void http_cerver_admin_routes_set_custom_data (
	HttpCerver *http_cerver, void *custom_data
) {

	if (http_cerver) {
		http_cerver->admin_routes_custom_data = custom_data;
	}

}

// sets how the custom data will be disposed when the service gets destroyed
void http_cerver_admin_routes_set_delete_custom_data (
	HttpCerver *http_cerver, void (*delete_custom_data)(void *)
) {

	if (http_cerver) {
		http_cerver->delete_admin_routes_custom_data = delete_custom_data;
	}

}

// enables CORS headers in admin routes responses
// always uses admin origin's value
// if there is no dedicated origin, it will dynamically
// set the header based on the origins whitelist
// the initial value is HTTP_CERVER_DEFAULT_ENABLE_ADMIN_CORS
void http_cerver_enable_admin_cors_headers (
	HttpCerver *http_cerver, const bool enable
) {

	if (http_cerver) {
		http_cerver->enable_admin_cors_headers = enable;
	}

}

// sets the dedicated domain that will be walways set
// in the admin responses CORS headers
void http_cerver_admin_set_origin (
	HttpCerver *http_cerver, const char *domain
) {

	if (http_cerver) {
		http_origin_init (
			&http_cerver->admin_origin,
			domain
		);
	}

}

// registers a new file system to be handled
// when requesting for fs stats, a NULL path is not registered
void http_cerver_register_admin_file_system (
	HttpCerver *http_cerver, const char *path
) {

	if (http_cerver && path) {
		(void) dlist_insert_at_end_unsafe (
			http_cerver->admin_file_systems_stats,
			http_admin_file_system_stats_create (path)
		);
	}

}

// registers an existing worker to be handled
// when requisting for workers states
void http_cerver_register_admin_worker (
	HttpCerver *http_cerver, const Worker *worker
) {

	if (http_cerver && worker) {
		(void) dlist_insert_at_end_unsafe (
			http_cerver->admin_workers,
			worker
		);
	}

}

#pragma endregion
