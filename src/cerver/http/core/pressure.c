#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/threads/thpool.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/limits.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/core/types.h"

#include "cerver/utils/log.h"

#define HTTP_PRESSURE_MILLISECONDS_PER_SECOND		1000
#define HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND	1000000

#pragma region settings

void cerver_http_set_send_pressure_relief (HttpCerver *http_cerver, const bool relief) {

	if (http_cerver) __atomic_store_n (&http_cerver->pressure.relief, relief, __ATOMIC_RELAXED);

}

bool cerver_http_get_send_pressure_relief (const HttpCerver *http_cerver) {

	return http_cerver && __atomic_load_n (&http_cerver->pressure.relief, __ATOMIC_RELAXED);

}

u64 cerver_http_get_send_pressure_cuts (const HttpCerver *http_cerver) {

	return http_cerver ? __atomic_load_n (&http_cerver->pressure.cuts, __ATOMIC_RELAXED) : 0;

}

#pragma endregion

#pragma region rate

static pthread_mutex_t http_pressure_mutex = PTHREAD_MUTEX_INITIALIZER;

// the threads that wait for their clients now, of every pool of the process
static HttpPressureWait *http_pressure_waiting = NULL;

static u64 http_pressure_now (void) {

	struct timespec now = CERVER_ZERO_INITIALIZER;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * HTTP_PRESSURE_MILLISECONDS_PER_SECOND)
		+ ((u64) now.tv_nsec / HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND);

}

// with the mutex: what its client took since the last time
static void http_pressure_count (HttpPressureWait *wait, const u64 now) {

	// a window that ended is the one before the next
	if ((now - wait->window_started) >= HTTP_PRESSURE_WINDOW) {
		wait->previous_confirmed = wait->window_confirmed;
		wait->has_previous = true;

		wait->window_confirmed = 0;
		wait->window_started = now;
	}

	const size_t taken = __atomic_load_n (wait->taken, __ATOMIC_SEQ_CST);

	wait->confirmed += (u64) (taken - wait->last);
	wait->window_confirmed += (u64) (taken - wait->last);

	wait->last = taken;

}

// with the mutex: the bytes per second of a client, the least of the ones since the wait started and of the ones of the
// last windows: taking a few once in a while does not raise it, and neither does a fast start
static u64 http_pressure_rate (const HttpPressureWait *wait, const u64 now) {

	const u64 age = (now > wait->started) ? (now - wait->started) : 1;
	const u64 whole = (wait->confirmed * HTTP_PRESSURE_MILLISECONDS_PER_SECOND) / age;

	if (!wait->has_previous) return whole;

	const u64 lately = (now > wait->window_started) ? (now - wait->window_started) : 0;
	const u64 recent = ((wait->previous_confirmed + wait->window_confirmed) * HTTP_PRESSURE_MILLISECONDS_PER_SECOND)
		/ (HTTP_PRESSURE_WINDOW + lately);

	return (recent < whole) ? recent : whole;

}

static bool http_pressure_is_old (const HttpPressureWait *wait, const u64 now, const u64 grace) {

	return (now > wait->started) && ((now - wait->started) >= grace);

}

#pragma endregion

#pragma region choice

// with the mutex: the ones of a pool that wait, all of them or only the ones of the ip of a client
static unsigned int http_pressure_waiting_count (const Thpool *thpool, const char *ip) {

	unsigned int count = 0;
	for (const HttpPressureWait *other = http_pressure_waiting; other; other = other->next) {
		if ((other->thpool == thpool) && (!ip || (other->ip && !strcmp (other->ip, ip)))) count += 1;
	}

	return count;

}

// with the mutex: the slowest of the responses of a pool that are old enough, the one that waited the longest among the
// ones that are as slow. With crowded, only of the clients whose ip keeps more than half of the ones that wait
static const HttpPressureWait *http_pressure_slowest (
	const Thpool *thpool, const unsigned int of_pool, const bool crowded, const u64 now, const u64 grace
) {

	const HttpPressureWait *slowest = NULL;
	u64 slowest_rate = 0;

	for (const HttpPressureWait *other = http_pressure_waiting; other; other = other->next) {
		const bool counted = (other->thpool == thpool) && http_pressure_is_old (other, now, grace)
			&& (!crowded || (other->ip && ((http_pressure_waiting_count (thpool, other->ip) * 2) > of_pool)));

		if (counted) {
			const u64 rate = http_pressure_rate (other, now);

			if (!slowest || (rate < slowest_rate) || ((rate == slowest_rate) && (other->started < slowest->started))) {
				slowest = other;
				slowest_rate = rate;
			}
		}
	}

	return slowest;

}

// with the mutex: the one that ends when every thread of a pool waits and none is slow enough. The ip of a client is
// never a reason to end its response, as the ones behind a proxy share one: it only chooses among them
static const HttpPressureWait *http_pressure_chosen (
	const Thpool *thpool, const unsigned int of_pool, const u64 now, const u64 grace
) {

	const HttpPressureWait *chosen = http_pressure_slowest (thpool, of_pool, true, now, grace);

	return chosen ? chosen : http_pressure_slowest (thpool, of_pool, false, now, grace);

}

// with the mutex: a response that ends is counted, and said in the log once in a while
static void http_pressure_cut (const HttpPressureWait *wait, const u64 now, const char *reason) {

	HttpPressure *pressure = &wait->http_cerver->pressure;

	const u64 cuts = __atomic_add_fetch (&pressure->cuts, 1, __ATOMIC_RELAXED);
	pressure->unlogged += 1;

	if (!pressure->logged || ((now - pressure->logged) >= HTTP_PRESSURE_LOG_INTERVAL)) {
		cerver_log_with_date (
			LOG_TYPE_WARNING, LOG_TYPE_HTTP,
			"%lu responses ended before their send timeout to free threads of pool %s (%s) - "
			"their clients did not read - %lu in total",
			(unsigned long) pressure->unlogged, wait->thpool->name, reason, (unsigned long) cuts
		);

		pressure->logged = now;
		pressure->unlogged = 0;
	}

}

#pragma endregion

#pragma region wait

void http_pressure_enter (
	HttpPressureWait *wait, HttpCerver *http_cerver, Thpool *thpool, const char *ip, const size_t *taken
) {

	(void) memset (wait, 0, sizeof (HttpPressureWait));

	wait->http_cerver = http_cerver;
	wait->thpool = thpool;
	wait->ip = ip;

	wait->taken = taken;
	wait->last = __atomic_load_n (taken, __ATOMIC_SEQ_CST);

	wait->started = http_pressure_now ();
	wait->window_started = wait->started;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	wait->next = http_pressure_waiting;
	http_pressure_waiting = wait;

	(void) pthread_mutex_unlock (&http_pressure_mutex);

}

bool http_pressure_ends (HttpPressureWait *wait) {

	bool ends = false;

	// the mutex of the pool is never taken with the one of the pressure
	const unsigned int threads = wait->thpool->n_threads;
	const unsigned int waiting_jobs = thpool_get_queued (wait->thpool);

	(void) pthread_mutex_lock (&http_pressure_mutex);

	const u64 now = http_pressure_now ();

	http_pressure_count (wait, now);

	// a pool with more jobs waiting than it can take soon judges its clients sooner
	const u64 grace = (waiting_jobs >= (threads * 2)) ? HTTP_PRESSURE_GRACE_HEAVY : HTTP_PRESSURE_GRACE;

	const unsigned int of_pool = http_pressure_waiting_count (wait->thpool, NULL);
	const unsigned int most = (threads > 1) ? (threads - 1) : 1;

	if (waiting_jobs && (of_pool >= most) && http_pressure_is_old (wait, now, grace)) {
		if (http_pressure_rate (wait, now) < HTTP_PRESSURE_MIN_RATE) {
			ends = true;

			http_pressure_cut (wait, now, "slow clients");
		}

		else if ((of_pool >= threads) && (http_pressure_chosen (wait->thpool, of_pool, now, grace) == wait)) {
			ends = true;

			http_pressure_cut (wait, now, "no thread left");
		}
	}

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	return ends;

}

void http_pressure_leave (HttpPressureWait *wait) {

	(void) pthread_mutex_lock (&http_pressure_mutex);

	HttpPressureWait **link = &http_pressure_waiting;
	while (*link && (*link != wait)) link = &(*link)->next;

	if (*link) *link = wait->next;

	(void) pthread_mutex_unlock (&http_pressure_mutex);

}

#pragma endregion
