#include <stdbool.h>
#include <string.h>
#include <time.h>

#include <stddef.h>

#include <pthread.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <linux/tcp.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/handler/handler.h"
#include "cerver/network/internal.h"
#include "cerver/threads/thpool.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/limits.h"
#include "cerver/http/core/pressure.h"

#include "cerver/utils/log.h"

#define HTTP_PRESSURE_MILLISECONDS_PER_SECOND		1000
#define HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND	1000000

#pragma region types

// what a thread of a pool keeps of the response that it sends, to be compared with the ones of the other threads
// while it waits for its client. It is of its thread, and the others read it only while it is in the list, with
// the mutex: nothing of a connection, that can be recycled, is kept
typedef struct HttpPressureWatch {

	// the first member: the waits get it as their watch
	SocketWaitWatch base;

	// the ones that wait now, of every pool
	struct HttpPressureWatch *next;
	bool listed;

	// the response, only to tell it from the next one of its thread
	const HttpReceive *owner;

	HttpCerver *http_cerver;
	Thpool *thpool;

	// the address of its client, without its port
	bool has_address;
	u8 address[sizeof (struct in6_addr)];
	size_t address_size;

	// what its client took is known, so it can be the one that ends: a thread that waits for the socket that
	// another one writes is only counted
	bool judged;

	// when its first wait started and when the one that goes on did, in milliseconds; 0 before and between them
	u64 started;
	u64 wait_started;

	// requests waited for a thread in the part before this one of its wait
	bool busy;

	// what its client had taken when its first wait started, and what it took since then, also while its thread
	// sent: the bytes that its kernel confirmed, or the ones of its stream that left
	bool measured;
	u64 first;
	u64 confirmed;

	// the same since the window of time that goes on started, and in the one before it and how long it was: a
	// client that took the start of its response fast and then stopped is as slow as it is now
	u64 window_started;
	u64 window_first;
	u64 previous_confirmed;
	u64 previous_time;
	bool has_previous;

} HttpPressureWatch;

// what is told apart for each HTTP cerver
typedef struct HttpPressureCerver {

	const HttpCerver *http_cerver;

	bool relief;

	u64 cuts;

	// the last line of the log, and the cuts since it
	u64 logged;
	u64 unlogged;

} HttpPressureCerver;

// a response that ended, to count the ones that a pool ended a moment ago
typedef struct HttpPressureCut {

	const Thpool *thpool;
	u64 when;

} HttpPressureCut;

#pragma endregion

#pragma region state

static pthread_mutex_t http_pressure_mutex = PTHREAD_MUTEX_INITIALIZER;

static HttpPressureWatch *http_pressure_waiting = NULL;

static HttpPressureCerver http_pressure_cervers[HTTP_PRESSURE_CERVERS];

static HttpPressureCut http_pressure_recent[HTTP_PRESSURE_RECENT];
static unsigned int http_pressure_recent_next = 0;

// of each thread: the one of the waits for the socket of its response, the one of the waits of a stream for
// something else, and the one of its wait for the socket that another thread writes
static __thread HttpPressureWatch http_pressure_watch_of_thread;
static __thread HttpPressureWatch http_pressure_stream_of_thread;
static __thread HttpPressureWatch http_pressure_blocked_of_thread;

static u64 http_pressure_now (void) {

	struct timespec now = CERVER_ZERO_INITIALIZER;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * HTTP_PRESSURE_MILLISECONDS_PER_SECOND)
		+ ((u64) now.tv_nsec / HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND);

}

// with the mutex: what is kept of an HTTP cerver, NULL when it has nothing and it is not created
static HttpPressureCerver *http_pressure_cerver_get (const HttpCerver *http_cerver, const bool create) {

	HttpPressureCerver *empty = NULL;

	for (unsigned int idx = 0; idx < HTTP_PRESSURE_CERVERS; idx++) {
		if (http_pressure_cervers[idx].http_cerver == http_cerver) return &http_pressure_cervers[idx];

		if (!empty && !http_pressure_cervers[idx].http_cerver) empty = &http_pressure_cervers[idx];
	}

	if (create && empty && http_cerver) {
		(void) memset (empty, 0, sizeof (HttpPressureCerver));
		empty->http_cerver = http_cerver;
		empty->relief = HTTP_PRESSURE_DEFAULT_RELIEF;

		return empty;
	}

	return NULL;

}

// with the mutex: an HTTP cerver without a place is as one that was never told anything
static bool http_pressure_relieves (const HttpCerver *http_cerver) {

	const HttpPressureCerver *kept = http_pressure_cerver_get (http_cerver, false);

	return kept ? kept->relief : HTTP_PRESSURE_DEFAULT_RELIEF;

}

void http_pressure_forget (const HttpCerver *http_cerver) {

	if (!http_cerver) return;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	HttpPressureCerver *kept = http_pressure_cerver_get (http_cerver, false);
	if (kept) (void) memset (kept, 0, sizeof (HttpPressureCerver));

	(void) pthread_mutex_unlock (&http_pressure_mutex);

}

void http_cerver_set_send_pressure_relief (HttpCerver *http_cerver, const bool relief) {

	if (!http_cerver) return;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	HttpPressureCerver *kept = http_pressure_cerver_get (http_cerver, true);
	if (kept) kept->relief = relief;

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	if (!kept) {
		cerver_log_error (
			"The relief of the pools of an HTTP cerver was not changed - a process tells %d of them apart",
			HTTP_PRESSURE_CERVERS
		);
	}

}

bool http_cerver_get_send_pressure_relief (const HttpCerver *http_cerver) {

	(void) pthread_mutex_lock (&http_pressure_mutex);
	const bool relief = http_cerver && http_pressure_relieves (http_cerver);
	(void) pthread_mutex_unlock (&http_pressure_mutex);

	return relief;

}

u64 http_cerver_get_send_pressure_cuts (const HttpCerver *http_cerver) {

	(void) pthread_mutex_lock (&http_pressure_mutex);

	const HttpPressureCerver *kept = http_pressure_cerver_get (http_cerver, false);
	const u64 cuts = kept ? kept->cuts : 0;

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	return cuts;

}

#pragma endregion

#pragma region waiting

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

static bool http_pressure_same_address (const HttpPressureWatch *first, const HttpPressureWatch *second) {

	return first->has_address && second->has_address
		&& (first->address_size == second->address_size)
		&& !memcmp (first->address, second->address, first->address_size);

}

// the bytes per second that the client of a response takes: the least of what it did since the first wait of the
// response and of what it did lately. The first one is not moved by a client that takes a few bytes once in a while
// to look alive, the second one by a client that was fast and stopped. What it took while the thread sent counts
// as what it took while the thread waited: a client that reads fast and stops for a moment is a fast one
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

// with the mutex: a response that can be the one that ends
static bool http_pressure_is_judged (const HttpPressureWatch *watch, const u64 now, const u64 grace) {

	return watch->judged && (now >= watch->started) && ((now - watch->started) >= grace);

}

// with the mutex: how many of the responses of a pool that wait are of the address of the client of one of them
static unsigned int http_pressure_of_address (const HttpPressureWatch *watch) {

	unsigned int count = 0;
	for (const HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
		if ((other->thpool == watch->thpool) && http_pressure_same_address (other, watch)) count += 1;
	}

	return count;

}

// with the mutex: the slowest of the responses of a pool that wait, among the ones that can end and, with a
// number, among the ones of an address whose clients keep more than half of that many; the one that waited the
// longest among the ones that are as slow
static const HttpPressureWatch *http_pressure_slowest (
	const HttpPressureWatch *watch, const u64 now, const u64 grace, const unsigned int of_pool
) {

	const HttpPressureWatch *slowest = NULL;
	u64 slowest_rate = 0;

	for (const HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
		const bool counted = (other->thpool == watch->thpool)
			&& http_pressure_is_judged (other, now, grace)
			&& (!of_pool || ((http_pressure_of_address (other) * 2) > of_pool));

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

// with the mutex: the only response of a pool that can end now, the worst one: the slowest, when its client takes
// less than the minimum; with every thread waiting and none that slow, the slowest one of an address whose clients
// keep more than half of the threads, when there is one, and the slowest of all without it. The address of a
// client is never a reason to end its response: behind a proxy, and behind the same operator, the clients share
// one. It only chooses among responses when one of them has to end
static const HttpPressureWatch *http_pressure_worst (
	const HttpPressureWatch *watch, const u64 now, const u64 grace, const unsigned int of_pool, const bool every
) {

	const HttpPressureWatch *slowest = http_pressure_slowest (watch, now, grace, 0);

	if (!slowest || (http_pressure_rate (slowest, now) < HTTP_PRESSURE_MIN_RATE)) return slowest;

	if (!every) return NULL;

	const HttpPressureWatch *of_most = http_pressure_slowest (watch, now, grace, of_pool);

	return of_most ? of_most : slowest;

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

// with the mutex: what the client of a response took so far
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

// the first part of a wait of a response asks for nothing but the time: most waits end in it
// returns true when the wait just started
static bool http_pressure_wait_starts (HttpPressureWatch *watch) {

	if (watch->wait_started) return false;

	watch->wait_started = http_pressure_now ();
	watch->busy = false;

	return true;

}

// the first wait of a response: what its client takes is counted from here
static void http_pressure_starts (HttpPressureWatch *watch, const bool measured, const u64 first) {

	watch->started = watch->wait_started;
	watch->window_started = watch->wait_started;

	watch->measured = measured;
	watch->first = first;

}

// before each part of a wait of a thread, after the first one: the response waits with the others of its pool, and
// it ends when it is the worst of them and a request keeps waiting for a thread
// returns true to end the wait as one whose time passed
static bool http_pressure_part (HttpPressureWatch *watch, const bool measured, const u64 confirmed) {

	// the jobs that wait for a thread: the mutex of the pool is never taken with the one of the pressure
	const unsigned int threads = watch->thpool->n_threads;
	const unsigned int waiting_jobs = thpool_get_queued (watch->thpool);

	bool cut = false;

	bool log = false;
	u64 log_unlogged = 0;
	u64 log_cuts = 0;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	// with the mutex: no response in the list started after it
	const u64 now = http_pressure_now ();

	watch->judged = measured;
	if (measured) http_pressure_count (watch, now, confirmed);

	http_pressure_list_add (watch);

	// a request that waits in one part of a wait and is gone in the next one found a thread by itself
	const bool was_busy = watch->busy;
	watch->busy = (waiting_jobs > 0);

	if (watch->judged && was_busy && waiting_jobs && http_pressure_relieves (watch->http_cerver)) {
		unsigned int of_pool = 0;
		for (const HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
			if (other->thpool == watch->thpool) of_pool += 1;
		}

		// a pool with more jobs waiting than it can take soon judges its clients sooner
		const u64 grace = (waiting_jobs >= (threads * 2)) ? HTTP_PRESSURE_GRACE_HEAVY : HTTP_PRESSURE_GRACE;

		const unsigned int pool_limit = (threads > 1) ? (threads - 1) : 1;

		// all the threads but one wait, and more requests wait than responses ended a moment ago: one more ends,
		// the worst one, and the rest are looked at again without it
		if (
			(of_pool >= pool_limit)
			&& (waiting_jobs > http_pressure_recent_count (watch->thpool, now))
			&& (http_pressure_worst (watch, now, grace, of_pool, of_pool >= threads) == watch)
		) {
			cut = true;

			http_pressure_list_remove (watch);

			http_pressure_recent[http_pressure_recent_next] = (HttpPressureCut) { watch->thpool, now };
			http_pressure_recent_next = (http_pressure_recent_next + 1) % HTTP_PRESSURE_RECENT;

			HttpPressureCerver *kept = http_pressure_cerver_get (watch->http_cerver, true);
			if (kept) {
				kept->cuts += 1;
				kept->unlogged += 1;

				if (!kept->logged || ((now - kept->logged) >= HTTP_PRESSURE_LOG_INTERVAL)) {
					log = true;
					log_unlogged = kept->unlogged;
					log_cuts = kept->cuts;

					kept->logged = now;
					kept->unlogged = 0;
				}
			}
		}
	}

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	// a log that stops would stop every thread that waits
	if (log) {
		cerver_log_with_date (
			LOG_TYPE_WARNING, LOG_TYPE_HTTP,
			"%llu responses ended before their send timeout to free threads of pool %s - "
			"their clients did not read - %llu in total",
			(unsigned long long) log_unlogged, watch->thpool->name, (unsigned long long) log_cuts
		);
	}

	return cut;

}

// the bytes that the peer of a socket confirmed since it was connected
static bool http_pressure_acked (const int sock_fd, u64 *acked) {

	struct tcp_info info;
	(void) memset (&info, 0, sizeof (struct tcp_info));
	socklen_t size = sizeof (struct tcp_info);

	const bool known = !getsockopt (sock_fd, IPPROTO_TCP, TCP_INFO, &info, &size)
		&& (size >= (offsetof (struct tcp_info, tcpi_bytes_acked) + sizeof (info.tcpi_bytes_acked)));

	if (known) *acked = (u64) info.tcpi_bytes_acked;

	return known;

}

// before each part of a wait of the thread for its socket: true ends it
static bool http_pressure_tick (SocketWaitWatch *base, const int sock_fd) {

	HttpPressureWatch *watch = (HttpPressureWatch *) base;

	u64 acked = 0;

	if (http_pressure_wait_starts (watch)) {
		if (!watch->started) {
			const bool measured = http_pressure_acked (sock_fd, &acked);

			http_pressure_starts (watch, measured, acked);
		}

		return false;
	}

	const bool measured = watch->measured && http_pressure_acked (sock_fd, &acked) && (acked >= watch->first);

	return http_pressure_part (watch, measured, measured ? (acked - watch->first) : 0);

}

// the wait of the thread ended: it sends again, or its response failed
static void http_pressure_leave (SocketWaitWatch *base) {

	HttpPressureWatch *watch = (HttpPressureWatch *) base;

	// only its thread adds it and removes it
	if (watch->listed) {
		(void) pthread_mutex_lock (&http_pressure_mutex);
		http_pressure_list_remove (watch);
		(void) pthread_mutex_unlock (&http_pressure_mutex);
	}

	watch->wait_started = 0;
	watch->busy = false;

}

#pragma endregion

#pragma region watch

// the address of the client of a socket, without its port
static void http_pressure_address (HttpPressureWatch *watch, const int sock_fd) {

	watch->has_address = false;

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));
	socklen_t size = sizeof (struct sockaddr_storage);

	if (!getpeername (sock_fd, (struct sockaddr *) &address, &size)) {
		if (address.ss_family == AF_INET) {
			const struct sockaddr_in *ipv4 = (const struct sockaddr_in *) &address;
			watch->address_size = sizeof (struct in_addr);
			(void) memcpy (watch->address, &ipv4->sin_addr, watch->address_size);
			watch->has_address = true;
		}

		else if (address.ss_family == AF_INET6) {
			const struct sockaddr_in6 *ipv6 = (const struct sockaddr_in6 *) &address;
			watch->address_size = sizeof (struct in6_addr);
			(void) memcpy (watch->address, &ipv6->sin6_addr, watch->address_size);
			watch->has_address = true;
		}
	}

}

// the pool whose thread sends the responses of a request: the one of its endpoint with event loops, the one of its
// cerver without them
static Thpool *http_pressure_pool (const HttpReceive *http_receive) {

	const HttpConnection *connection = http_receive->connection;
	if (connection && connection->pool && connection->pool->thpool) return connection->pool->thpool;

	const Cerver *cerver = http_receive->cr ? http_receive->cr->cerver : NULL;

	return cerver ? cerver->thpool : NULL;

}

// what does not change in the waits of a response
// returns false for a response without a pool or without an HTTP cerver, that is not watched
static bool http_pressure_set (HttpPressureWatch *watch, const HttpReceive *http_receive) {

	Thpool *thpool = http_receive ? http_pressure_pool (http_receive) : NULL;
	if (!thpool || !http_receive->http_cerver) return false;

	watch->owner = http_receive;
	watch->http_cerver = http_receive->http_cerver;
	watch->thpool = thpool;

	watch->judged = false;

	watch->started = 0;
	watch->wait_started = 0;
	watch->busy = false;

	watch->measured = false;
	watch->first = 0;
	watch->confirmed = 0;

	watch->window_started = 0;
	watch->window_first = 0;
	watch->previous_confirmed = 0;
	watch->previous_time = 0;
	watch->has_previous = false;

	watch->has_address = false;

	const bool has_socket = http_receive->cr && http_receive->cr->connection && http_receive->cr->connection->socket;
	if (has_socket) http_pressure_address (watch, http_receive->cr->connection->socket->sock_fd);

	return true;

}

void http_pressure_watch (
	const HttpReceive *http_receive, const struct timespec *deadline, const bool starts
) {

	HttpPressureWatch *watch = &http_pressure_watch_of_thread;

	// the same response goes on: what its client took so far counts
	if (!starts && http_receive && deadline && (watch->owner == http_receive) && (watch->base.deadline == deadline)) {
		socket_wait_watch_set (&watch->base);
		return;
	}

	// the waits of the response before are not the ones of this one
	http_pressure_stream_of_thread.owner = NULL;

	// a watch is never in the list between two waits
	watch->owner = NULL;

	if (
		!deadline || !http_receive || !http_receive->cr || !http_receive->cr->connection
		|| !http_receive->cr->connection->socket || !http_pressure_set (watch, http_receive)
	) {
		socket_wait_watch_set (NULL);
		return;
	}

	watch->base.deadline = deadline;
	watch->base.tick = http_pressure_tick;
	watch->base.leave = http_pressure_leave;

	socket_wait_watch_set (&watch->base);

}

bool http_pressure_stream_wait (const HttpReceive *http_receive, const u64 sent) {

	HttpPressureWatch *watch = &http_pressure_stream_of_thread;

	if (!http_receive) return false;

	if ((watch->owner != http_receive) && !http_pressure_set (watch, http_receive)) {
		watch->owner = NULL;
		return false;
	}

	if (http_pressure_wait_starts (watch)) {
		if (!watch->started || (sent < watch->first)) http_pressure_starts (watch, true, sent);

		return false;
	}

	return http_pressure_part (watch, true, sent - watch->first);

}

void http_pressure_stream_leave (void) {

	HttpPressureWatch *watch = &http_pressure_stream_of_thread;

	if (watch->owner) http_pressure_leave (&watch->base);

}

void http_pressure_blocked (const HttpReceive *http_receive, const bool blocked) {

	HttpPressureWatch *watch = &http_pressure_blocked_of_thread;

	if (blocked) {
		if (http_pressure_set (watch, http_receive)) {
			(void) pthread_mutex_lock (&http_pressure_mutex);

			watch->started = http_pressure_now ();
			http_pressure_list_add (watch);

			(void) pthread_mutex_unlock (&http_pressure_mutex);
		}
	}

	else http_pressure_leave (&watch->base);

}

#pragma endregion
