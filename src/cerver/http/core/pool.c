#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"
#include "cerver/core/internal.h"
#include "cerver/core/types.h"
#include "cerver/events/internal.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pool.h"
#include "cerver/http/headers/fields.h"

#include "cerver/threads/thpool.h"

#include "cerver/utils/log.h"

// the position of the default pool in the pools of its cerver
#define HTTP_POOL_DEFAULT_INDEX				0

// the threads of the pool of the admin routes that the cerver creates
#define HTTP_POOL_ADMIN_THREADS				1

#pragma region pool

static bool http_pool_name_is_valid (const char *name) {

	const size_t length = strlen (name);

	return (length < HTTP_POOL_NAME_SIZE) && http_header_name_is_valid (name, length);

}

static HttpPool *http_pool_new (
	HttpCerver *http_cerver, const char *name, const unsigned int n_threads
) {

	HttpPool *pool = (HttpPool *) calloc (1, sizeof (HttpPool));
	if (pool) {
		(void) snprintf (pool->name, HTTP_POOL_NAME_SIZE, "%s", name);
		pool->index = http_cerver->n_pools;

		pool->http_cerver = http_cerver;

		pool->n_threads = n_threads;

		pool->overload_policy = CERVER_DEFAULT_OVERLOAD_POLICY;
		pool->wait_timeout = CERVER_DEFAULT_OVERLOAD_WAIT_TIMEOUT;
	}

	return pool;

}

// adds a pool at the end of the ones of its cerver
static HttpPool *http_cerver_pool_add (
	HttpCerver *http_cerver, const char *name, const unsigned int n_threads
) {

	HttpPool *pool = http_pool_new (http_cerver, name, n_threads);
	if (pool) {
		http_cerver->pools[http_cerver->n_pools] = pool;
		http_cerver->n_pools += 1;
	}

	return pool;

}

static bool http_cerver_pool_can_be_created (
	const HttpCerver *http_cerver, const char *name, const unsigned int n_threads
) {

	return http_cerver && name && n_threads
		&& !http_cerver->pools_started
		&& (http_cerver->n_pools < HTTP_CERVER_POOLS_SIZE)
		&& http_pool_name_is_valid (name)
		&& !http_cerver_pool_get_with_name (http_cerver, name);

}

HttpPool *http_cerver_pool_create (
	HttpCerver *http_cerver, const char *name, const unsigned int n_threads
) {

	HttpPool *pool = NULL;

	if (http_cerver_pool_can_be_created (http_cerver, name, n_threads)) {
		pool = http_cerver_pool_add (http_cerver, name, n_threads);
	}

	else {
		cerver_log_error (
			"http_cerver_pool_create () - the pool \"%s\" of %u threads can not be created",
			name ? name : "", n_threads
		);
	}

	return pool;

}

HttpPool *http_cerver_pool_get_with_name (
	const HttpCerver *http_cerver, const char *name
) {

	HttpPool *pool = NULL;

	if (http_cerver && name) {
		for (unsigned int idx = 0; (idx < http_cerver->n_pools) && !pool; idx++) {
			if (!strcmp (http_cerver->pools[idx]->name, name)) pool = http_cerver->pools[idx];
		}
	}

	return pool;

}

const char *http_pool_get_name (const HttpPool *pool) {

	return pool ? pool->name : NULL;

}

void http_pool_set_queue_size (
	HttpPool *pool, const unsigned int queue_size
) {

	if (pool) pool->queue_size = queue_size;

}

static bool http_pool_overload_policy_is_valid (const CerverOverloadPolicy policy) {

	return (policy > CERVER_OVERLOAD_POLICY_NONE) && (policy < CERVER_OVERLOAD_POLICY_MAX);

}

void http_pool_set_overload_policy (
	HttpPool *pool, const CerverOverloadPolicy policy
) {

	if (pool && http_pool_overload_policy_is_valid (policy)) {
		pool->overload_policy = policy;
		pool->policy_configured = true;
	}

}

void http_pool_set_wait_timeout (
	HttpPool *pool, const unsigned int seconds
) {

	if (pool) {
		pool->wait_timeout = seconds;
		pool->wait_configured = true;
	}

}

CerverOverloadPolicy http_pool_overload_policy (
	const struct _Cerver *cerver, const struct HttpPool *pool
) {

	return (pool && pool->policy_configured) ? pool->overload_policy : cerver->overload_policy;

}

unsigned int http_pool_wait_timeout (
	const struct _Cerver *cerver, const struct HttpPool *pool
) {

	return (pool && pool->wait_configured) ? pool->wait_timeout : cerver->overload_wait_timeout;

}

void http_pool_set_queue_timeout (
	HttpPool *pool, const u32 milliseconds
) {

	if (pool) {
		pool->queue_timeout = milliseconds;
		pool->queue_configured = true;
	}

}

void http_cerver_set_queue_timeout (
	HttpCerver *http_cerver, const u32 milliseconds
) {

	if (http_cerver) http_cerver->queue_timeout = milliseconds;

}

void http_pool_set_max_parked (
	HttpPool *pool, const size_t max_parked
) {

	if (pool) pool->max_parked = max_parked;

}

static u32 http_pool_queue_timeout (const struct HttpPool *pool, const HttpCerver *http_cerver) {

	return (pool && pool->queue_configured) ? pool->queue_timeout : http_cerver->queue_timeout;

}

u64 http_pool_queue_limit (const struct HttpPool *pool, const struct _HttpReceive *http_receive) {

	const u32 timeout = http_pool_queue_timeout (pool, http_receive->http_cerver);

	u64 limit = (timeout && http_receive->completed) ? (http_receive->completed + timeout) : 0;

	if (http_receive->deadline && (!limit || (http_receive->deadline < limit))) limit = http_receive->deadline;

	return limit;

}

void http_pool_expired_count (struct HttpPool *pool, const bool gone) {

	if (pool) {
		(void) __atomic_add_fetch (&pool->n_expired, 1, __ATOMIC_RELAXED);

		if (gone) (void) __atomic_add_fetch (&pool->n_expired_gone, 1, __ATOMIC_RELAXED);
	}

}

// the count can pass the limit by the requests that the other loops park at the same time, never by more
bool http_pool_park (struct HttpPool *pool) {

	bool parked = true;

	if (pool) {
		const size_t waiting = __atomic_add_fetch (&pool->parked, 1, __ATOMIC_RELAXED);

		(void) __atomic_add_fetch (&pool->n_parked, 1, __ATOMIC_RELEASE);

		if (pool->max_parked && (waiting > pool->max_parked)) {
			(void) __atomic_sub_fetch (&pool->parked, 1, __ATOMIC_RELAXED);
			(void) __atomic_sub_fetch (&pool->n_parked, 1, __ATOMIC_RELEASE);

			parked = false;
		}
	}

	return parked;

}

// every request that parked stops waiting once, and it is counted here
void http_pool_parked_count (struct HttpPool *pool, const u64 milliseconds) {

	if (pool) {
		(void) __atomic_sub_fetch (&pool->parked, 1, __ATOMIC_RELAXED);

		const u64 microseconds = milliseconds * THPOOL_MICROSECONDS_PER_MILLISECOND;

		(void) __atomic_add_fetch (
			&pool->parked_histogram[thpool_histogram_bucket (microseconds)], 1, __ATOMIC_RELAXED
		);

		(void) __atomic_add_fetch (&pool->parked_total_microseconds, microseconds, __ATOMIC_RELAXED);
	}

}

#pragma endregion

#pragma region lifecycle

unsigned int http_cerver_pools_create (struct _HttpCerver *http_cerver) {

	return http_cerver_pool_add (http_cerver, HTTP_POOL_DEFAULT_NAME, 0) ? 0 : 1;

}

void http_cerver_pools_delete (struct _HttpCerver *http_cerver) {

	// a cerver that was not ended, like the one of a test that only was initialized
	http_cerver_pools_end (http_cerver);

	for (unsigned int idx = 0; idx < http_cerver->n_pools; idx++) {
		free (http_cerver->pools[idx]);
		http_cerver->pools[idx] = NULL;
	}

	http_cerver->n_pools = 0;

}

// the thpool of a named pool, with its own threads and its own queue
// returns 0 on success, 1 on error
static unsigned int http_pool_start (HttpPool *pool, const struct _Cerver *cerver) {

	unsigned int errors = 1;

	Thpool *thpool = thpool_create (pool->n_threads);
	if (thpool) {
		thpool_set_name (thpool, pool->name);

		errors = pool->queue_size ? thpool_set_queue_size (thpool, pool->queue_size) : 0;

		errors |= thpool_init_of (thpool, cerver);
	}

	// the threads that started end with the thpool
	if (errors) {
		thpool_destroy (thpool);
	}

	else {
		pool->thpool = thpool;
		pool->owns_thpool = true;
	}

	return errors;

}

static void http_pool_start_log (const HttpPool *pool) {

	const Cerver *cerver = pool->http_cerver->cerver;

	cerver_log_msg (
		"Cerver %s pool %s: %u threads - %u queue size - %s overload policy",
		cerver->info->name, pool->name,
		pool->n_threads, thpool_get_queue_size (pool->thpool),
		cerver_overload_policy_to_string (http_pool_overload_policy (cerver, pool))
	);

}

// returns 0 on success, 1 on error
static unsigned int http_cerver_pools_start_named (HttpCerver *http_cerver) {

	unsigned int errors = 0;

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; (idx < http_cerver->n_pools) && !errors; idx++) {
		HttpPool *pool = http_cerver->pools[idx];

		// a cerver that is initialized again keeps the threads that it has
		if (!pool->owns_thpool) errors = http_pool_start (pool, http_cerver->cerver);

		if (!errors) http_pool_start_log (pool);
	}

	if (errors) {
		cerver_log_error (
			"Failed to init the pools of cerver %s!", http_cerver->cerver->info->name
		);
	}

	return errors;

}

// only an event loop gives each request to the pool of its endpoint:
// with the other handler types the thread that has a connection handles its requests
static void http_cerver_pools_unused (const HttpCerver *http_cerver) {

	if (http_cerver->n_pools > (HTTP_POOL_DEFAULT_INDEX + 1)) {
		cerver_log_warning (
			"Cerver %s does not start its %u named pools with the %s handler type: "
			"every request is handled by the thread of its connection",
			http_cerver->cerver->info->name,
			http_cerver->n_pools - (HTTP_POOL_DEFAULT_INDEX + 1),
			cerver_handler_type_to_string (http_cerver->cerver->handler_type)
		);
	}

}

// the default pool is the thpool that the cerver already started
static void http_cerver_pools_start_default (HttpCerver *http_cerver) {

	if (http_cerver->n_pools) {
		HttpPool *pool = http_cerver->pools[HTTP_POOL_DEFAULT_INDEX];

		pool->thpool = http_cerver->cerver->thpool;
		pool->n_threads = http_cerver->cerver->n_thpool_threads;
	}

}

// the admin routes and the metrics have a thread of their own, to be answered when the other ones are busy: that is
// when they are needed; an application that created a pool with that name already gave them one
// a cerver that can not have another pool handles them in its default one, like before
static void http_cerver_pools_admin (HttpCerver *http_cerver) {

	if (
		http_cerver->enable_admin_routes
		&& (http_cerver->n_pools < HTTP_CERVER_POOLS_SIZE)
		&& !http_cerver_pool_get_with_name (http_cerver, HTTP_POOL_ADMIN_NAME)
	) {
		HttpPool *pool = http_cerver_pool_add (http_cerver, HTTP_POOL_ADMIN_NAME, HTTP_POOL_ADMIN_THREADS);

		// its requests never expire in its queue, also when the cerver has a time for the other pools
		if (pool) pool->queue_configured = true;
	}

}

unsigned int http_cerver_pools_start (struct _HttpCerver *http_cerver) {

	unsigned int errors = 0;

	if (http_cerver->cerver->handler_type == CERVER_HANDLER_TYPE_EVENTS) http_cerver_pools_admin (http_cerver);

	http_cerver->pools_started = true;

	http_cerver_pools_start_default (http_cerver);

	if (http_cerver->cerver->handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		errors = http_cerver_pools_start_named (http_cerver);
	}

	else {
		http_cerver_pools_unused (http_cerver);
	}

	return errors;

}

// a pool drains until the deadline that the pools share
// returns 1 if it still had jobs queued or running at the end
static unsigned int http_cerver_pool_drain (
	Thpool *thpool, const bool run_queued, const u64 deadline
) {

	struct timespec until = { 0, 0 };

	return thpool_drain_until (thpool, run_queued, event_clock_deadline_timespec (deadline, &until));

}

unsigned int http_cerver_pools_drain (
	struct _HttpCerver *http_cerver, const bool run_queued, const u64 deadline
) {

	unsigned int working = 0;

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; idx < http_cerver->n_pools; idx++) {
		const HttpPool *pool = http_cerver->pools[idx];

		if (pool->owns_thpool) working += http_cerver_pool_drain (pool->thpool, run_queued, deadline);
	}

	return working;

}

void http_cerver_pools_end (struct _HttpCerver *http_cerver) {

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; idx < http_cerver->n_pools; idx++) {
		HttpPool *pool = http_cerver->pools[idx];

		if (pool->owns_thpool) thpool_destroy (pool->thpool);

		pool->thpool = NULL;
		pool->owns_thpool = false;
	}

	// the cerver releases its thpool
	if (http_cerver->n_pools) http_cerver->pools[HTTP_POOL_DEFAULT_INDEX]->thpool = NULL;

}

unsigned int http_cerver_pools_working (const struct _HttpCerver *http_cerver) {

	unsigned int working = 0;

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; idx < http_cerver->n_pools; idx++) {
		const HttpPool *pool = http_cerver->pools[idx];

		if (pool->owns_thpool) working += thpool_get_num_threads_working (pool->thpool);
	}

	return working;

}

unsigned int http_cerver_pools_queued (const struct _HttpCerver *http_cerver) {

	unsigned int queued = 0;

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; idx < http_cerver->n_pools; idx++) {
		const HttpPool *pool = http_cerver->pools[idx];

		if (pool->owns_thpool) queued += thpool_get_queued (pool->thpool);
	}

	return queued;

}

#pragma endregion

#pragma region health

// the path of a route that the cerver answers by itself
static void http_cerver_set_own_route (String **route, const char *path) {

	str_delete (*route);

	*route = path ? str_new (path) : NULL;

}

void http_cerver_set_health_route (
	HttpCerver *http_cerver, const char *path
) {

	if (http_cerver) http_cerver_set_own_route (&http_cerver->health_route, path);

}

void http_cerver_set_ready_route (
	HttpCerver *http_cerver, const char *path
) {

	if (http_cerver) http_cerver_set_own_route (&http_cerver->ready_route, path);

}

// a pool can take a request when its queue has a place and no request waits for one
// a pool without threads (a named one without an event loop) takes none: it is not counted
static bool http_pool_is_ready (const HttpPool *pool) {

	return !pool->thpool || (
		!thpool_is_full (pool->thpool)
		&& !event_loop_group_lane_parked (pool->http_cerver->cerver, pool->index)
	);

}

bool http_cerver_is_ready (const HttpCerver *http_cerver) {

	bool ready = false;

	if (http_cerver && cerver_is_running (http_cerver->cerver) && !cerver_is_leaving (http_cerver->cerver)) {
		ready = true;

		for (unsigned int idx = 0; (idx < http_cerver->n_pools) && ready; idx++) {
			ready = http_pool_is_ready (http_cerver->pools[idx]);
		}
	}

	return ready;

}

#pragma endregion
