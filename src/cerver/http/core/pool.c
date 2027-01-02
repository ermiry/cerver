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

#include "cerver/http/core/external.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pool.h"
#include "cerver/http/headers/fields.h"

#include "cerver/threads/thpool.h"

#include "cerver/utils/log.h"

// the position of the default pool in the pools of its cerver
#define HTTP_POOL_DEFAULT_INDEX				0

#pragma region pool

static bool cerver_http_pool_name_is_valid (const char *name) {

	const size_t length = strlen (name);

	return (length < HTTP_POOL_NAME_SIZE) && http_header_name_is_valid (name, length);

}

static HttpPool *cerver_http_pool_new (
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
static HttpPool *cerver_http_pool_add (
	HttpCerver *http_cerver, const char *name, const unsigned int n_threads
) {

	HttpPool *pool = cerver_http_pool_new (http_cerver, name, n_threads);
	if (pool) {
		http_cerver->pools[http_cerver->n_pools] = pool;
		http_cerver->n_pools += 1;
	}

	return pool;

}

static bool cerver_http_pool_can_be_created (
	const HttpCerver *http_cerver, const char *name, const unsigned int n_threads
) {

	return http_cerver && name && n_threads
		&& !http_cerver->pools_started
		&& (http_cerver->n_pools < CERVER_HTTP_POOLS_SIZE)
		&& cerver_http_pool_name_is_valid (name)
		&& !cerver_http_pool_get_with_name (http_cerver, name);

}

HttpPool *cerver_http_pool_create (
	HttpCerver *http_cerver, const char *name, const unsigned int n_threads
) {

	HttpPool *pool = NULL;

	if (cerver_http_pool_can_be_created (http_cerver, name, n_threads)) {
		pool = cerver_http_pool_add (http_cerver, name, n_threads);
	}

	else {
		cerver_log_error (
			"cerver_http_pool_create () - the pool \"%s\" of %u threads can not be created",
			name ? name : "", n_threads
		);
	}

	return pool;

}

HttpPool *cerver_http_pool_create_external (
	HttpCerver *http_cerver, const char *name
) {

	// the threads are the ones of the application, only the check of the name and of the cerver is shared
	HttpExternalQueue *queue = cerver_http_pool_can_be_created (http_cerver, name, 1) ?
		http_external_queue_create () : NULL;

	HttpPool *pool = queue ? cerver_http_pool_add (http_cerver, name, 0) : NULL;
	if (pool) {
		pool->external = queue;
		pool->queue_timeout = HTTP_EXTERNAL_DEFAULT_QUEUE_TIMEOUT;

		cerver_http_pool_set_overload_policy (pool, CERVER_OVERLOAD_POLICY_REJECT);
	}

	else {
		http_external_queue_delete (queue);

		cerver_log_error (
			"cerver_http_pool_create_external () - the pool \"%s\" can not be created", name ? name : ""
		);
	}

	return pool;

}

u8 cerver_http_pool_delete_external (HttpPool *pool) {

	u8 retval = 1;

	if (pool && pool->external && !pool->http_cerver) {
		http_external_queue_delete (pool->external);
		free (pool);

		retval = 0;
	}

	return retval;

}

void cerver_http_pool_set_queue_timeout (HttpPool *pool, const unsigned int seconds) {

	if (pool) pool->queue_timeout = seconds;

}

HttpPool *cerver_http_pool_get_with_name (
	const HttpCerver *http_cerver, const char *name
) {

	HttpPool *pool = NULL;

	if (http_cerver && name) {
		for (unsigned int idx = 0; (idx < http_cerver->n_pools) && !pool; idx++) {
			if (!strcmp (http_cerver->pools[idx]->name, name)) pool = http_cerver->pools[idx];
		}

		// the pool of the event loops is not one of the pools with threads
		if (!pool && http_cerver->loop_pool && !strcmp (http_cerver->loop_pool->name, name)) {
			pool = http_cerver->loop_pool;
		}
	}

	return pool;

}

u8 cerver_http_set_handlers_pool (
	HttpCerver *http_cerver, const char *name
) {

	u8 retval = 1;

	if (http_cerver) {
		// without a name the handlers go back to the event loops, the pool of a cerver that chose none
		HttpPool *pool = name ? cerver_http_pool_get_with_name (http_cerver, name) : http_cerver->loop_pool;

		if (pool) {
			http_cerver->handlers_pool = pool;

			retval = 0;
		}
	}

	return retval;

}

const char *cerver_http_pool_get_name (const HttpPool *pool) {

	return pool ? pool->name : NULL;

}

void cerver_http_pool_set_queue_size (
	HttpPool *pool, const unsigned int queue_size
) {

	if (pool) {
		pool->queue_size = queue_size;

		if (pool->external) http_external_queue_set_size (pool->external, queue_size);
	}

}

static bool cerver_http_pool_overload_policy_is_valid (const CerverOverloadPolicy policy) {

	return (policy > CERVER_OVERLOAD_POLICY_NONE) && (policy < CERVER_OVERLOAD_POLICY_MAX);

}

void cerver_http_pool_set_overload_policy (
	HttpPool *pool, const CerverOverloadPolicy policy
) {

	if (pool && cerver_http_pool_overload_policy_is_valid (policy)) {
		pool->overload_policy = policy;
		pool->policy_configured = true;
	}

}

void cerver_http_pool_set_wait_timeout (
	HttpPool *pool, const unsigned int seconds
) {

	if (pool) {
		pool->wait_timeout = seconds;
		pool->wait_configured = true;
	}

}

CerverOverloadPolicy cerver_http_pool_overload_policy (
	const struct _Cerver *cerver, const struct HttpPool *pool
) {

	return (pool && pool->policy_configured) ? pool->overload_policy : cerver->overload_policy;

}

unsigned int cerver_http_pool_wait_timeout (
	const struct _Cerver *cerver, const struct HttpPool *pool
) {

	return (pool && pool->wait_configured) ? pool->wait_timeout : cerver->overload_wait_timeout;

}

void cerver_http_pool_parked_count (struct HttpPool *pool, const u64 milliseconds) {

	if (pool) {
		const u64 microseconds = milliseconds * THPOOL_MICROSECONDS_PER_MILLISECOND;

		(void) __atomic_add_fetch (
			&pool->parked_histogram[thpool_histogram_bucket (microseconds)], 1, __ATOMIC_RELAXED
		);

		(void) __atomic_add_fetch (&pool->parked_total_microseconds, microseconds, __ATOMIC_RELAXED);
	}

}

#pragma endregion

#pragma region lifecycle

// the default pool is the first one of the cerver; the one of the event loops has no threads,
// so it is apart from the ones that have a lane in each loop
// the handlers of a cerver run in its event loops until it chooses another pool for them
unsigned int cerver_http_pools_create (struct _HttpCerver *http_cerver) {

	http_cerver->loop_pool = cerver_http_pool_new (http_cerver, HTTP_POOL_LOOP_NAME, 0);
	if (http_cerver->loop_pool) http_cerver->loop_pool->in_loop = true;

	http_cerver->handlers_pool = http_cerver->loop_pool;

	return (http_cerver->loop_pool && cerver_http_pool_add (http_cerver, HTTP_POOL_DEFAULT_NAME, 0)) ? 0 : 1;

}

// an external pool is left closed and without its cerver: a thread of the application can be about to take from it
static void cerver_http_pool_delete (HttpPool *pool) {

	if (pool && pool->external) {
		(void) http_external_queue_drain (pool->external, false, 0);

		pool->http_cerver = NULL;
	}

	else {
		free (pool);
	}

}

void cerver_http_pools_delete (struct _HttpCerver *http_cerver) {

	// a cerver that was not ended, like the one of a test that only was initialized
	cerver_http_pools_end (http_cerver);

	for (unsigned int idx = 0; idx < http_cerver->n_pools; idx++) {
		cerver_http_pool_delete (http_cerver->pools[idx]);
		http_cerver->pools[idx] = NULL;
	}

	http_cerver->n_pools = 0;

	free (http_cerver->loop_pool);
	http_cerver->loop_pool = NULL;
	http_cerver->handlers_pool = NULL;

}

// the thpool of a named pool, with its own threads and its own queue
// returns 0 on success, 1 on error
static unsigned int cerver_http_pool_start (HttpPool *pool, const struct _Cerver *cerver) {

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

static void cerver_http_pool_start_log (const HttpPool *pool) {

	const Cerver *cerver = pool->http_cerver->cerver;

	cerver_log_msg (
		"Cerver %s pool %s: %u threads - %u queue size - %s overload policy",
		cerver->info->name, pool->name,
		pool->n_threads, thpool_get_queue_size (pool->thpool),
		cerver_overload_policy_to_string (cerver_http_pool_overload_policy (cerver, pool))
	);

}

// returns 0 on success, 1 on error
static unsigned int cerver_http_pools_start_named (HttpCerver *http_cerver) {

	unsigned int errors = 0;

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; (idx < http_cerver->n_pools) && !errors; idx++) {
		HttpPool *pool = http_cerver->pools[idx];

		// a cerver that is initialized again keeps the threads that it has
		if (!pool->owns_thpool && !pool->external) errors = cerver_http_pool_start (pool, http_cerver->cerver);

		if (!errors && !pool->external) cerver_http_pool_start_log (pool);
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
static void cerver_http_pools_unused (const HttpCerver *http_cerver) {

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
static void cerver_http_pools_start_default (HttpCerver *http_cerver) {

	if (http_cerver->n_pools) {
		HttpPool *pool = http_cerver->pools[HTTP_POOL_DEFAULT_INDEX];

		pool->thpool = http_cerver->cerver->thpool;
		pool->n_threads = http_cerver->cerver->n_thpool_threads;
	}

}

unsigned int cerver_http_pools_start (struct _HttpCerver *http_cerver) {

	unsigned int errors = 0;

	http_cerver->pools_started = true;

	cerver_http_pools_start_default (http_cerver);

	if (http_cerver->cerver->handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		errors = cerver_http_pools_start_named (http_cerver);
	}

	else {
		cerver_http_pools_unused (http_cerver);
	}

	return errors;

}

// a pool drains until the deadline that the pools share
// returns 1 if it still had jobs queued or running at the end
static unsigned int cerver_http_pool_drain (
	Thpool *thpool, const bool run_queued, const u64 deadline
) {

	struct timespec until = { 0, 0 };

	return thpool_drain_until (thpool, run_queued, event_clock_deadline_timespec (deadline, &until));

}

unsigned int cerver_http_pools_drain (
	struct _HttpCerver *http_cerver, const bool run_queued, const u64 deadline
) {

	unsigned int working = 0;

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; idx < http_cerver->n_pools; idx++) {
		const HttpPool *pool = http_cerver->pools[idx];

		if (pool->owns_thpool) working += cerver_http_pool_drain (pool->thpool, run_queued, deadline);

		else if (pool->external && http_external_queue_drain (pool->external, run_queued, deadline)) {
			working += 1;
		}
	}

	return working;

}

void cerver_http_pools_reject_external (struct _HttpCerver *http_cerver) {

	const u64 passed = event_clock_milliseconds ();

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; idx < http_cerver->n_pools; idx++) {
		const HttpPool *pool = http_cerver->pools[idx];

		if (pool->external) (void) http_external_queue_drain (pool->external, false, passed);
	}

}

void cerver_http_pools_end (struct _HttpCerver *http_cerver) {

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; idx < http_cerver->n_pools; idx++) {
		HttpPool *pool = http_cerver->pools[idx];

		if (pool->owns_thpool) thpool_destroy (pool->thpool);

		// like the threads of a thpool, the ones that use the loops and the cerver are waited for
		else if (pool->external) (void) http_external_queue_drain (pool->external, false, 0);

		pool->thpool = NULL;
		pool->owns_thpool = false;
	}

	// the cerver releases its thpool
	if (http_cerver->n_pools) http_cerver->pools[HTTP_POOL_DEFAULT_INDEX]->thpool = NULL;

}

unsigned int cerver_http_pools_working (const struct _HttpCerver *http_cerver) {

	unsigned int working = 0;

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; idx < http_cerver->n_pools; idx++) {
		const HttpPool *pool = http_cerver->pools[idx];

		if (pool->owns_thpool) working += thpool_get_num_threads_working (pool->thpool);
		else if (pool->external) working += http_external_queue_taking (pool->external);
	}

	return working;

}

unsigned int cerver_http_pools_queued (const struct _HttpCerver *http_cerver) {

	unsigned int queued = 0;

	for (unsigned int idx = HTTP_POOL_DEFAULT_INDEX + 1; idx < http_cerver->n_pools; idx++) {
		const HttpPool *pool = http_cerver->pools[idx];

		if (pool->owns_thpool) queued += thpool_get_queued (pool->thpool);
		else if (pool->external) queued += http_external_queue_count (pool->external);
	}

	return queued;

}

#pragma endregion

#pragma region health

// the path of a route that the cerver answers by itself
static void cerver_http_set_own_route (String **route, const char *path) {

	str_delete (*route);

	*route = path ? str_new (path) : NULL;

}

void cerver_http_set_health_route (
	HttpCerver *http_cerver, const char *path
) {

	if (http_cerver) cerver_http_set_own_route (&http_cerver->health_route, path);

}

void cerver_http_set_ready_route (
	HttpCerver *http_cerver, const char *path
) {

	if (http_cerver) cerver_http_set_own_route (&http_cerver->ready_route, path);

}

// a pool can take a request when its queue has a place and no request waits for one
// a pool without threads (a named one without an event loop) takes none: it is not counted
static bool cerver_http_pool_is_ready (const HttpPool *pool) {

	const bool full = pool->external ?
		http_external_queue_is_full (pool->external) : (pool->thpool && thpool_is_full (pool->thpool));

	return (!pool->external && !pool->thpool)
		|| (!full && !event_loop_group_lane_parked (pool->http_cerver->cerver, pool->index));

}

bool cerver_http_is_ready (const HttpCerver *http_cerver) {

	bool ready = false;

	if (http_cerver && !cerver_is_stopping (http_cerver->cerver)) {
		ready = true;

		for (unsigned int idx = 0; (idx < http_cerver->n_pools) && ready; idx++) {
			ready = cerver_http_pool_is_ready (http_cerver->pools[idx]);
		}
	}

	return ready;

}

#pragma endregion
