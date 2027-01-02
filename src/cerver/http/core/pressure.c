#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include <netinet/in.h>
#include <linux/tcp.h>
#include <sys/socket.h>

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

void cerver_http_set_send_pressure_min_rate (HttpCerver *http_cerver, const u64 min_rate) {

	if (http_cerver) {
		__atomic_store_n (&http_cerver->pressure.min_rate, min_rate ? min_rate : HTTP_PRESSURE_MIN_RATE, __ATOMIC_RELAXED);
	}

}

u64 cerver_http_get_send_pressure_min_rate (const HttpCerver *http_cerver) {

	return http_cerver ? __atomic_load_n (&http_cerver->pressure.min_rate, __ATOMIC_RELAXED) : 0;

}

u64 cerver_http_get_send_pressure_cuts (const HttpCerver *http_cerver) {

	return http_cerver ? __atomic_load_n (&http_cerver->pressure.cuts, __ATOMIC_RELAXED) : 0;

}

#pragma endregion

#pragma region types

// what a thread of a pool keeps of the response that it sends, to be compared with the ones of the other threads while it
// waits for its client. The others read it only while it is in the list, with the mutex: nothing of a connection is kept
typedef struct HttpPressureWatch {

	// the next one of the ones that wait, of every pool
	struct HttpPressureWatch *next;
	bool listed;

	HttpPressureResponse response;

	// what its client took is known, so it can be the one that ends
	bool judged;

	// when its first wait started, in milliseconds, 0 before it
	u64 started;

	// a response that went on for a while before its first wait had a client that took it: that long, and no more than two
	// windows, is added to the time before it can end
	u64 patience;

	// requests waited for a thread after the part before this one of its wait
	bool busy;

	// what its client had taken when its first wait started, and what it took since then
	bool measured;
	u64 first;
	u64 confirmed;

	// the same since the window of time that goes on started, and in the one before it and how long it was: a client that
	// took the start of its response fast and then stopped is as slow as it is now
	u64 window_started;
	u64 window_first;
	u64 previous_confirmed;
	u64 previous_time;
	bool has_previous;

} HttpPressureWatch;

// a response that ended, to count the ones that a pool ended a moment ago
typedef struct HttpPressureCut {

	const Thpool *thpool;
	u64 when;

} HttpPressureCut;

static pthread_mutex_t http_pressure_mutex = PTHREAD_MUTEX_INITIALIZER;

// the threads that wait for their clients now, of every pool of the process
static HttpPressureWatch *http_pressure_waiting = NULL;

static HttpPressureCut http_pressure_recent[HTTP_PRESSURE_RECENT];
static unsigned int http_pressure_recent_next = 0;

static __thread HttpPressureWatch http_pressure_of_thread;

u64 http_pressure_now (void) {

	struct timespec now = CERVER_ZERO_INITIALIZER;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * HTTP_PRESSURE_MILLISECONDS_PER_SECOND)
		+ ((u64) now.tv_nsec / HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND);

}

#pragma endregion

#pragma region rate

// the bytes that a client took of its connection so far: the ones that its kernel confirmed. The ones that the socket took
// are not the same, as it takes the next ones only when it has much room, long after its client read them
static bool http_pressure_taken (const HttpPressureResponse *response, u64 *taken) {

	bool known = false;

	if (response->sock_fd < 0) {
		*taken = (u64) __atomic_load_n (response->taken, __ATOMIC_SEQ_CST);
		known = true;
	}

	else {
		struct tcp_info info;
		(void) memset (&info, 0, sizeof (struct tcp_info));
		socklen_t size = sizeof (struct tcp_info);

		known = !getsockopt (response->sock_fd, IPPROTO_TCP, TCP_INFO, &info, &size)
			&& (size >= (offsetof (struct tcp_info, tcpi_bytes_acked) + sizeof (info.tcpi_bytes_acked)));

		if (known) *taken = (u64) info.tcpi_bytes_acked;
	}

	return known;

}

// with the mutex: what the client of a response took since its first wait
static void http_pressure_count (HttpPressureWatch *watch, const u64 now, const u64 confirmed) {

	// a window that ended is the one before the next
	if ((now - watch->window_started) >= HTTP_PRESSURE_WINDOW) {
		watch->previous_confirmed = watch->confirmed - watch->window_first;
		watch->previous_time = now - watch->window_started;
		watch->has_previous = true;

		watch->window_first = watch->confirmed;
		watch->window_started = now;
	}

	if (confirmed > watch->confirmed) watch->confirmed = confirmed;

}

// with the mutex: the bytes per second that the client of a response takes, the least of what it did since its first wait
// and of what it did lately. The first one is not moved by a client that takes a few bytes once in a while to look alive,
// the second one by a client that was fast and stopped
static u64 http_pressure_rate (const HttpPressureWatch *watch, const u64 now) {

	const u64 age = (now > watch->started) ? (now - watch->started) : 1;
	const u64 whole = (watch->confirmed * HTTP_PRESSURE_MILLISECONDS_PER_SECOND) / age;

	if (!watch->has_previous) return whole;

	const u64 lately = (now > watch->window_started) ? (now - watch->window_started) : 0;
	const u64 time = watch->previous_time + lately;

	const u64 recent = (
		(watch->previous_confirmed + (watch->confirmed - watch->window_first)) * HTTP_PRESSURE_MILLISECONDS_PER_SECOND
	) / (time ? time : 1);

	return (recent < whole) ? recent : whole;

}

#pragma endregion

#pragma region choice

// with the mutex
static void http_pressure_list_add (HttpPressureWatch *watch) {

	if (!watch->listed) {
		watch->next = http_pressure_waiting;
		http_pressure_waiting = watch;
		watch->listed = true;
	}

}

static void http_pressure_list_remove (HttpPressureWatch *watch) {

	if (watch->listed) {
		HttpPressureWatch **link = &http_pressure_waiting;
		while (*link && (*link != watch)) link = &(*link)->next;

		if (*link) *link = watch->next;

		watch->next = NULL;
		watch->listed = false;
	}

}

static unsigned int http_pressure_waiting_count (const Thpool *thpool) {

	unsigned int count = 0;
	for (const HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
		if (other->response.thpool == thpool) count += 1;
	}

	return count;

}

// with the mutex: a response that can be the one that ends
static bool http_pressure_is_judged (const HttpPressureWatch *watch, const u64 now, const u64 grace) {

	return watch->judged && (now >= watch->started) && ((now - watch->started) >= (grace + watch->patience));

}

// with the mutex: the only response of a pool that can end now, the one whose client takes the least, when that is less
// than the minimum of its cerver, and the one that waited the longest among the ones that are as slow. A client that takes
// more than that keeps its thread, however many requests wait: a pool with more of them than threads serves them in turns
static const HttpPressureWatch *http_pressure_worst (const HttpPressureWatch *watch, const u64 now, const u64 grace) {

	const HttpPressureWatch *slowest = NULL;
	u64 slowest_rate = 0;

	for (const HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
		if ((other->response.thpool == watch->response.thpool) && http_pressure_is_judged (other, now, grace)) {
			const u64 rate = http_pressure_rate (other, now);

			if (!slowest || (rate < slowest_rate) || ((rate == slowest_rate) && (other->started < slowest->started))) {
				slowest = other;
				slowest_rate = rate;
			}
		}
	}

	const u64 min_rate = cerver_http_get_send_pressure_min_rate (watch->response.http_cerver);

	return (slowest && (slowest_rate < min_rate)) ? slowest : NULL;

}

// with the mutex: the responses that a pool ended a moment ago, whose threads may not have taken a request yet
static unsigned int http_pressure_recent_count (const Thpool *thpool, const u64 now) {

	unsigned int count = 0;
	for (unsigned int idx = 0; idx < HTTP_PRESSURE_RECENT; idx++) {
		const HttpPressureCut *cut = &http_pressure_recent[idx];

		if ((cut->thpool == thpool) && cut->when && (now >= cut->when) && ((now - cut->when) < HTTP_PRESSURE_PART)) {
			count += 1;
		}
	}

	return count;

}

// with the mutex: a response that ends is counted
static void http_pressure_cut (HttpPressureWatch *watch, const u64 now) {

	const Thpool *thpool = watch->response.thpool;
	HttpPressure *pressure = &watch->response.http_cerver->pressure;

	http_pressure_list_remove (watch);

	http_pressure_recent[http_pressure_recent_next].thpool = thpool;
	http_pressure_recent[http_pressure_recent_next].when = now;
	http_pressure_recent_next = (http_pressure_recent_next + 1) % HTTP_PRESSURE_RECENT;

	(void) __atomic_add_fetch (&pressure->cuts, 1, __ATOMIC_RELAXED);
	(void) __atomic_add_fetch (&pressure->unlogged, 1, __ATOMIC_RELAXED);

	(void) memcpy (pressure->pool, thpool->name, THPOOL_NAME_SIZE);

}

#pragma endregion

#pragma region wait

void http_pressure_enter (const HttpPressureResponse *response) {

	HttpPressureWatch *watch = &http_pressure_of_thread;

	// a watch is never in the list between two waits
	if ((watch->response.owner != response->owner) || (watch->response.began != response->began)) {
		(void) memset (watch, 0, sizeof (HttpPressureWatch));
		watch->response = *response;

		watch->measured = http_pressure_taken (response, &watch->first);

		watch->started = http_pressure_now ();
		watch->window_started = watch->started;

		const u64 before = (watch->started > response->began) ? (watch->started - response->began) : 0;
		watch->patience = (before < (HTTP_PRESSURE_WINDOW * 2)) ? before : (HTTP_PRESSURE_WINDOW * 2);
	}

	watch->busy = false;

}

bool http_pressure_ends (void) {

	HttpPressureWatch *watch = &http_pressure_of_thread;
	const HttpPressureResponse *response = &watch->response;

	u64 taken = 0;
	const bool measured = watch->measured && http_pressure_taken (response, &taken) && (taken >= watch->first);

	// the mutex of the pool is never taken with the one of the pressure
	const unsigned int threads = response->thpool->n_threads;
	const unsigned int waiting_jobs = thpool_get_queued (response->thpool);

	bool ends = false;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	// with the mutex: no response in the list started after it
	const u64 now = http_pressure_now ();

	watch->judged = measured;
	if (measured) http_pressure_count (watch, now, taken - watch->first);

	http_pressure_list_add (watch);

	// a request that waits after one part of a wait and is gone after the next one found a thread by itself
	const bool was_busy = watch->busy;
	watch->busy = (waiting_jobs > 0);

	if (watch->judged && was_busy && waiting_jobs && cerver_http_get_send_pressure_relief (response->http_cerver)) {
		// a pool with more jobs waiting than it can take soon judges its clients sooner
		const u64 grace = (waiting_jobs >= (threads * 2)) ? HTTP_PRESSURE_GRACE_HEAVY : HTTP_PRESSURE_GRACE;

		const unsigned int most = (threads > 1) ? (threads - 1) : 1;

		// all the threads but one wait, and more requests wait than responses ended a moment ago: one more ends, the worst
		// one, and the rest are looked at again without it
		ends = (http_pressure_waiting_count (response->thpool) >= most)
			&& (waiting_jobs > http_pressure_recent_count (response->thpool, now))
			&& (http_pressure_worst (watch, now, grace) == watch);

		if (ends) http_pressure_cut (watch, now);
	}

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	return ends;

}

void http_pressure_leave (void) {

	HttpPressureWatch *watch = &http_pressure_of_thread;

	// only its thread adds it and removes it
	if (watch->listed) {
		(void) pthread_mutex_lock (&http_pressure_mutex);
		http_pressure_list_remove (watch);
		(void) pthread_mutex_unlock (&http_pressure_mutex);
	}

	watch->busy = false;

}

void http_pressure_log (HttpCerver *http_cerver) {

	HttpPressure *pressure = &http_cerver->pressure;

	u64 unlogged = 0;
	char pool[THPOOL_NAME_SIZE];

	if (__atomic_load_n (&pressure->unlogged, __ATOMIC_RELAXED)) {
		(void) pthread_mutex_lock (&http_pressure_mutex);

		const u64 now = http_pressure_now ();
		if (!pressure->logged || ((now - pressure->logged) >= HTTP_PRESSURE_LOG_INTERVAL)) {
			unlogged = __atomic_exchange_n (&pressure->unlogged, 0, __ATOMIC_RELAXED);
			(void) memcpy (pool, pressure->pool, THPOOL_NAME_SIZE);

			if (unlogged) pressure->logged = now;
		}

		(void) pthread_mutex_unlock (&http_pressure_mutex);
	}

	if (unlogged) {
		cerver_log_with_date (
			LOG_TYPE_WARNING, LOG_TYPE_HTTP,
			"%lu responses ended before their send timeout to free threads of pool %s - "
			"their clients did not read - %lu in total",
			(unsigned long) unlogged, pool, (unsigned long) cerver_http_get_send_pressure_cuts (http_cerver)
		);
	}

}

#pragma endregion
