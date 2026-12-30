#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/core/data.h"
#include "cerver/core/internal.h"
#include "cerver/events/internal.h"

#include "cerver/http/core/after.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/works.h"

#include "cerver/threads/thpool.h"

#include "cerver/utils/log.h"

#define HTTP_AFTER_POOL_NAME					"after"

// how often a cerver that stops looks at the works that are left
#define HTTP_AFTER_POLL_NANOSECONDS				10000000L

typedef struct HttpAfterPool {

	// only its first start takes it, never a work
	pthread_mutex_t mutex;

	// published with its threads running
	Thpool *thpool;

	unsigned int n_threads;
	unsigned int max_jobs;
	bool configured;
	// its cerver started, its values do not change anymore
	bool started;

	// the works that were taken and did not start: a job is a request, so the queue of the thpool always has a place
	unsigned int places;
	// the works that were taken and did not end
	unsigned int pending;
	// the time of the stop is over: the works that did not start only release their data
	bool discarding;

	size_t n_taken;
	size_t n_completed;
	size_t n_discarded;
	size_t n_rejected;

} HttpAfterPool;

#pragma region pool

struct HttpAfterPool *http_after_pool_create (void) {

	HttpAfterPool *pool = (HttpAfterPool *) calloc (1, sizeof (HttpAfterPool));
	if (pool) {
		(void) pthread_mutex_init (&pool->mutex, NULL);

		pool->n_threads = HTTP_AFTER_DEFAULT_THREADS;
		pool->max_jobs = HTTP_AFTER_DEFAULT_MAX_JOBS;
	}

	return pool;

}

static Thpool *http_after_pool_thpool (const HttpAfterPool *pool) {

	return __atomic_load_n (&pool->thpool, __ATOMIC_ACQUIRE);

}

static Thpool *http_after_thpool_create (const HttpAfterPool *pool, const struct _Cerver *cerver) {

	Thpool *thpool = thpool_create (pool->n_threads);
	if (thpool) {
		thpool_set_name (thpool, HTTP_AFTER_POOL_NAME);

		// the threads that started end with the thpool
		if (thpool_set_queue_size (thpool, pool->max_jobs) || thpool_init_of (thpool, cerver)) {
			thpool_destroy (thpool);
			thpool = NULL;
		}
	}

	return thpool;

}

// starts the threads once, when the cerver starts or with the first work
// returns 0 when they run, 1 on error
static unsigned int http_after_pool_start (HttpAfterPool *pool, const struct _Cerver *cerver) {

	if (!pool) return 1;

	if (http_after_pool_thpool (pool)) return 0;

	(void) pthread_mutex_lock (&pool->mutex);

	Thpool *thpool = pool->thpool;
	if (!thpool) {
		thpool = http_after_thpool_create (pool, cerver);

		__atomic_store_n (&pool->thpool, thpool, __ATOMIC_RELEASE);
	}

	(void) pthread_mutex_unlock (&pool->mutex);

	return thpool ? 0 : 1;

}

void http_cerver_set_after_pool (
	HttpCerver *http_cerver, const unsigned int n_threads, const unsigned int max_jobs
) {

	HttpAfterPool *pool = http_cerver ? http_cerver->after : NULL;
	if (pool && !__atomic_load_n (&pool->started, __ATOMIC_ACQUIRE)) {
		const unsigned int jobs = max_jobs ? max_jobs : HTTP_AFTER_DEFAULT_MAX_JOBS;

		pool->n_threads = n_threads ? n_threads : HTTP_AFTER_DEFAULT_THREADS;
		pool->max_jobs = (jobs < HTTP_AFTER_MAX_JOBS) ? jobs : HTTP_AFTER_MAX_JOBS;
		pool->configured = true;
	}

}

unsigned int http_cerver_after_start (HttpCerver *http_cerver) {

	HttpAfterPool *pool = http_cerver->after;

	if (pool) __atomic_store_n (&pool->started, true, __ATOMIC_RELEASE);

	// without its pool it would never take a work
	const unsigned int errors = (!pool || pool->configured) ? http_after_pool_start (pool, http_cerver->cerver) : 0;

	if (errors) {
		cerver_log_error (
			"Failed to start the threads of the works after the responses of cerver %s!",
			http_cerver->cerver->info->name
		);
	}

	return errors;

}

void http_cerver_after_end (HttpCerver *http_cerver) {

	HttpAfterPool *pool = http_cerver->after;
	if (pool) {
		__atomic_store_n (&pool->discarding, true, __ATOMIC_SEQ_CST);

		thpool_destroy (http_after_pool_thpool (pool));

		__atomic_store_n (&pool->thpool, NULL, __ATOMIC_RELEASE);
	}

}

void http_cerver_after_delete (HttpCerver *http_cerver) {

	HttpAfterPool *pool = http_cerver->after;
	if (pool) {
		(void) pthread_mutex_destroy (&pool->mutex);

		free (pool);

		http_cerver->after = NULL;
	}

}

#pragma endregion

#pragma region jobs

// takes the place of a work, that it has until it starts
static bool http_after_place_take (HttpAfterPool *pool) {

	unsigned int places = __atomic_load_n (&pool->places, __ATOMIC_RELAXED);

	bool taken = false;
	while (!taken && (places < pool->max_jobs)) {
		taken = __atomic_compare_exchange_n (
			&pool->places, &places, places + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED
		);
	}

	return taken;

}

static void http_after_place_leave (HttpAfterPool *pool) {

	(void) __atomic_sub_fetch (&pool->places, 1, __ATOMIC_SEQ_CST);

}

// the end of a work, the last thing that its thread does with the pool: the cerver waits for the count
static void http_after_job_end (HttpAfterJob *job) {

	HttpAfterPool *pool = job->pool;

	if (job->delete_data) job->delete_data (job->data);

	free (job);

	(void) __atomic_sub_fetch (&pool->pending, 1, __ATOMIC_SEQ_CST);

}

// a stop can end its time between two works of a request, or after its job entered the queue
static void http_after_job_run (HttpAfterJob *job) {

	HttpAfterPool *pool = job->pool;

	http_after_place_leave (pool);

	if (__atomic_load_n (&pool->discarding, __ATOMIC_SEQ_CST)) CERVER_STATS_ADD (pool->n_discarded, 1);

	else {
		job->work (job->data);

		CERVER_STATS_ADD (pool->n_completed, 1);
	}

	http_after_job_end (job);

}

static void http_after_jobs_run (void *jobs_ptr) {

	HttpAfterJob *job = (HttpAfterJob *) jobs_ptr;

	while (job) {
		HttpAfterJob *next = job->next;

		http_after_job_run (job);

		job = next;
	}

}

static void http_after_jobs_discard (void *jobs_ptr) {

	HttpAfterJob *job = (HttpAfterJob *) jobs_ptr;

	while (job) {
		HttpAfterJob *next = job->next;

		http_after_place_leave (job->pool);
		CERVER_STATS_ADD (job->pool->n_discarded, 1);

		http_after_job_end (job);

		job = next;
	}

}

void http_after_submit (HttpAfterJob *jobs) {

	// it is only rejected when the time of the stop is over
	if (jobs && thpool_add_work_with_reject (
		http_after_pool_thpool (jobs->pool), http_after_jobs_run, http_after_jobs_discard, jobs
	)) {
		http_after_jobs_discard (jobs);
	}

}

#pragma endregion

#pragma region receive

HttpAfterJob *http_receive_after_take (HttpReceive *http_receive) {

	HttpAfterJob *jobs = http_receive->after;

	http_receive->after = NULL;

	return jobs;

}

void http_receive_after_start (HttpReceive *http_receive) {

	http_receive->after_allowed = false;

	http_after_submit (http_receive_after_take (http_receive));

}

// where the next work of the request goes, NULL when it has all the ones that it can ask for
static HttpAfterJob **http_receive_after_end (HttpReceive *http_receive) {

	HttpAfterJob **end = &http_receive->after;

	unsigned int n_jobs = 0;
	while (*end) {
		end = &(*end)->next;
		n_jobs += 1;
	}

	return (n_jobs < HTTP_AFTER_MAX_JOBS_BY_REQUEST) ? end : NULL;

}

static bool http_receive_after_allowed (const HttpReceive *http_receive) {

	return http_receive && http_receive->after_allowed && !http_receive->web_socket
		&& http_receive->http_cerver->after;

}

static HttpAfterJob *http_after_job_create (HttpAfterPool *pool, const struct _Cerver *cerver) {

	HttpAfterJob *job = NULL;

	if (
		!__atomic_load_n (&pool->discarding, __ATOMIC_SEQ_CST)
		&& !http_after_pool_start (pool, cerver) && http_after_place_take (pool)
	) {
		job = (HttpAfterJob *) calloc (1, sizeof (HttpAfterJob));

		if (job) {
			job->pool = pool;

			(void) __atomic_add_fetch (&pool->pending, 1, __ATOMIC_SEQ_CST);
			CERVER_STATS_ADD (pool->n_taken, 1);
		}

		else http_after_place_leave (pool);
	}

	if (!job) CERVER_STATS_ADD (pool->n_rejected, 1);

	return job;

}

u8 http_receive_after (
	const HttpReceive *http_receive,
	HttpAfterWork work, HttpAfterDelete delete_data, void *data
) {

	u8 retval = 1;

	if (work && http_receive_after_allowed (http_receive)) {
		HttpAfterJob **end = http_receive_after_end ((HttpReceive *) http_receive);

		HttpAfterJob *job = end ? http_after_job_create (
			http_receive->http_cerver->after, http_receive->http_cerver->cerver
		) : NULL;
		if (job) {
			job->work = work;
			job->delete_data = delete_data;
			job->data = data;

			*end = job;

			retval = 0;
		}
	}

	return retval;

}

#pragma endregion

#pragma region stop

unsigned int http_cerver_after_pending (const HttpCerver *http_cerver) {

	return (http_cerver && http_cerver->after) ? __atomic_load_n (&http_cerver->after->pending, __ATOMIC_SEQ_CST) : 0;

}

static void http_after_sleep (void) {

	const struct timespec interval = { 0, HTTP_AFTER_POLL_NANOSECONDS };

	(void) nanosleep (&interval, NULL);

}

// waits until none is left or the time comes
static void http_after_wait (const HttpCerver *http_cerver, const u64 deadline) {

	while (
		http_cerver_after_pending (http_cerver)
		&& ((deadline == EVENT_LOOP_GROUP_NO_DEADLINE) || (event_clock_milliseconds () < deadline))
	) {
		http_after_sleep ();
	}

}

// the works that did not start are discarded, and the ones that come later too
static void http_after_pool_discard (HttpAfterPool *pool) {

	__atomic_store_n (&pool->discarding, true, __ATOMIC_SEQ_CST);

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	(void) thpool_drain_until (http_after_pool_thpool (pool), true, &now);

}

// the grace has two parts, and in the last one the sends to the clients that do not read are cancelled
static bool http_after_is_last (const HttpCerver *http_cerver) {

	return __atomic_load_n (&http_cerver->cerver->drain_expired, __ATOMIC_ACQUIRE);

}

// the works have all the first part of the grace: the other steps have the last one
static void http_after_expire (const HttpCerver *http_cerver, const u64 deadline) {

	if (!__atomic_load_n (&http_cerver->after->discarding, __ATOMIC_SEQ_CST)) {
		http_after_wait (
			http_cerver, http_after_is_last (http_cerver) ? event_loop_group_quiet_deadline (deadline) : deadline
		);

		if (http_cerver_after_pending (http_cerver)) http_after_pool_discard (http_cerver->after);
	}

}

bool http_cerver_after_drain (const HttpCerver *http_cerver, const u64 deadline) {

	u64 end = deadline;

	if (http_cerver && http_cerver->after && http_cerver_drain_is_expired (http_cerver)) {
		http_after_expire (http_cerver, deadline);

		if (http_after_is_last (http_cerver)) {
			// a request that ends after its cerver stopped does not leave works
			__atomic_store_n (&http_cerver->after->discarding, true, __ATOMIC_SEQ_CST);

			// the ones that run have their time to end, also when the other steps took all of it
			const u64 least = event_clock_milliseconds () + EVENT_LOOP_GROUP_REJECT_GRACE;
			if (end < least) end = least;
		}
	}

	http_after_wait (http_cerver, end);

	return !http_cerver_after_pending (http_cerver);

}

bool http_cerver_after_ended (const HttpCerver *http_cerver) {

	return http_cerver && http_cerver->after && CERVER_STATS_GET (http_cerver->after->n_taken)
		&& !http_cerver_after_pending (http_cerver);

}

void http_cerver_after_stats (
	const HttpCerver *http_cerver, HttpAfterStats *stats, ThpoolStats *thpool_stats
) {

	(void) memset (stats, 0, sizeof (HttpAfterStats));
	(void) memset (thpool_stats, 0, sizeof (ThpoolStats));

	const HttpAfterPool *pool = http_cerver->after;
	if (pool) {
		stats->pending = http_cerver_after_pending (http_cerver);
		stats->taken = CERVER_STATS_GET (pool->n_taken);
		stats->completed = CERVER_STATS_GET (pool->n_completed);
		stats->discarded = CERVER_STATS_GET (pool->n_discarded);
		stats->rejected = CERVER_STATS_GET (pool->n_rejected);

		thpool_get_stats (http_after_pool_thpool (pool), thpool_stats);
	}

}

#pragma endregion
