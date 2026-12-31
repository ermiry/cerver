#include <stdbool.h>
#include <string.h>
#include <time.h>

#include <linux/sockios.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#include <netinet/in.h>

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

	// when its first wait started, in milliseconds; 0 before it
	u64 started;

	// the bytes that its client confirmed while the thread waited, and the ones that its socket still had the last
	// time: a thread that waits sends nothing, so what leaves the socket is what its client took
	u64 confirmed;
	int queued;

	// the socket of the wait that goes on, asked once more when it ends
	int sock_fd;

	// the same in the last window of time and in the one before it: a client that took the start of its response
	// fast and then stopped is as slow as it is now
	u64 window_started;
	u64 window_confirmed;
	u64 previous_confirmed;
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

#pragma endregion

#pragma region state

static pthread_mutex_t http_pressure_mutex = PTHREAD_MUTEX_INITIALIZER;

static HttpPressureWatch *http_pressure_waiting = NULL;

static HttpPressureCerver http_pressure_cervers[HTTP_PRESSURE_CERVERS];

static __thread HttpPressureWatch http_pressure_watch_of_thread;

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

// the bytes per second that the client of a response confirms: the least of what it did since its first wait and
// of what it did lately. The first one is not moved by a client that takes a few bytes once in a while to look
// alive, the second one by a client that was fast and stopped
static u64 http_pressure_rate (const HttpPressureWatch *watch, const u64 now) {

	const u64 age = (now > watch->started) ? (now - watch->started) : 1;
	const u64 whole = (watch->confirmed * HTTP_PRESSURE_MILLISECONDS_PER_SECOND) / age;

	if (!watch->has_previous) return whole;

	const u64 lately = (now > watch->window_started) ? (now - watch->window_started) : 0;
	const u64 recent = ((watch->previous_confirmed + watch->window_confirmed) * HTTP_PRESSURE_MILLISECONDS_PER_SECOND)
		/ (HTTP_PRESSURE_WINDOW + lately);

	return (recent < whole) ? recent : whole;

}

static bool http_pressure_is_old (const HttpPressureWatch *watch, const u64 now, const u64 grace) {

	return (now - watch->started) >= grace;

}

// with the mutex: the slowest of the responses that wait, among the ones of a pool or of the address of a client that
// are old enough to be judged; the one that waited the longest among the ones that are as slow
static const HttpPressureWatch *http_pressure_slowest (
	const HttpPressureWatch *watch, const bool of_address, const u64 now, const u64 grace
) {

	const HttpPressureWatch *slowest = NULL;
	u64 slowest_rate = 0;

	for (const HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
		const bool counted = (other->thpool == watch->thpool)
			&& (!of_address || http_pressure_same_address (other, watch))
			&& http_pressure_is_old (other, now, grace);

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

// with the mutex: a cut of a response is counted, and said in the log once in a while
static void http_pressure_cut (const HttpPressureWatch *watch, const u64 now, const char *reason) {

	HttpPressureCerver *kept = http_pressure_cerver_get (watch->http_cerver, true);
	if (!kept) return;

	kept->cuts += 1;
	kept->unlogged += 1;

	if (!kept->logged || ((now - kept->logged) >= HTTP_PRESSURE_LOG_INTERVAL)) {
		cerver_log_with_date (
			LOG_TYPE_WARNING, LOG_TYPE_HTTP,
			"%llu responses ended before their send timeout to free threads of pool %s (%s) - "
			"their clients did not read - %llu in total",
			(unsigned long long) kept->unlogged, watch->thpool->name, reason, (unsigned long long) kept->cuts
		);

		kept->logged = now;
		kept->unlogged = 0;
	}

}

// with the mutex: what left the socket of a response since the last time is what its client confirmed
static void http_pressure_count (HttpPressureWatch *watch, const u64 now, const int queued) {

	if (!watch->started) {
		watch->started = now;
		watch->window_started = now;
	}

	// a window that ended is the one before the next
	if ((now - watch->window_started) >= HTTP_PRESSURE_WINDOW) {
		watch->previous_confirmed = watch->window_confirmed;
		watch->has_previous = true;

		watch->window_confirmed = 0;
		watch->window_started = now;
	}

	if ((watch->queued >= 0) && (queued >= 0) && (queued < watch->queued)) {
		watch->confirmed += (u64) (watch->queued - queued);
		watch->window_confirmed += (u64) (watch->queued - queued);
	}

	watch->queued = queued;

}

// before each part of a wait of the thread: true ends it
static bool http_pressure_tick (SocketWaitWatch *base, const int sock_fd) {

	HttpPressureWatch *watch = (HttpPressureWatch *) base;

	const u64 now = http_pressure_now ();

	// what left the socket since the last time
	int queued = -1;
	if (ioctl (sock_fd, SIOCOUTQ, &queued)) queued = -1;

	// the jobs that wait for a thread: the mutex of the pool is never taken with the one of the pressure
	const unsigned int threads = watch->thpool->n_threads;
	const unsigned int waiting_jobs = thpool_get_queued (watch->thpool);

	bool cut = false;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	watch->sock_fd = sock_fd;

	http_pressure_count (watch, now, queued);

	http_pressure_list_add (watch);

	if (http_pressure_relieves (watch->http_cerver)) {
		unsigned int of_pool = 0;
		unsigned int of_address = 0;
		for (const HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
			if (other->thpool == watch->thpool) {
				of_pool += 1;
				if (http_pressure_same_address (other, watch)) of_address += 1;
			}
		}

		// a pool with more jobs waiting than it can take soon judges its clients sooner
		const u64 grace = (waiting_jobs >= (threads * 2)) ? HTTP_PRESSURE_GRACE_HEAVY : HTTP_PRESSURE_GRACE;

		const unsigned int address_limit = (threads > 1) ? (threads / 2) : 1;
		const unsigned int pool_limit = (threads > 1) ? (threads - 1) : 1;

		// the clients of an address never keep more than half of the threads of a pool: the slowest of its responses
		// ends, whatever the rest of the pool does
		if ((threads > 1) && (of_address > address_limit)) {
			if (http_pressure_slowest (watch, true, now, grace) == watch) {
				cut = true;

				http_pressure_cut (watch, now, "one address");
			}
		}

		// requests wait for a thread, and all the threads but one wait for clients: the ones that confirm less than
		// the minimum end; with every thread waiting, the slowest one ends, however fast it is
		if (!cut && waiting_jobs && (of_pool >= pool_limit) && http_pressure_is_old (watch, now, grace)) {
			if (http_pressure_rate (watch, now) < HTTP_PRESSURE_MIN_RATE) {
				cut = true;

				http_pressure_cut (watch, now, "slow clients");
			}

			else if ((of_pool >= threads) && (http_pressure_slowest (watch, false, now, grace) == watch)) {
				cut = true;

				http_pressure_cut (watch, now, "no thread left");
			}
		}
	}

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	return cut;

}

// the wait of the thread ended: it sends again, or its response failed
static void http_pressure_leave (SocketWaitWatch *base) {

	HttpPressureWatch *watch = (HttpPressureWatch *) base;

	// a wait that ended before its next part: what its client confirmed in it counts too, or the one that reads
	// well, whose waits are short, would look as the one that does not read
	int queued = -1;
	if (ioctl (watch->sock_fd, SIOCOUTQ, &queued)) queued = -1;

	const u64 now = http_pressure_now ();

	(void) pthread_mutex_lock (&http_pressure_mutex);

	http_pressure_count (watch, now, queued);

	http_pressure_list_remove (watch);

	// what its socket has when it waits again is what it sends meanwhile
	watch->queued = -1;

	(void) pthread_mutex_unlock (&http_pressure_mutex);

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

void http_pressure_watch (
	const HttpReceive *http_receive, const struct timespec *deadline, const bool fresh
) {

	HttpPressureWatch *watch = &http_pressure_watch_of_thread;

	Thpool *thpool = http_receive ? http_pressure_pool (http_receive) : NULL;

	// a response without a pool, or without a socket to ask, is not watched
	if (
		!thpool || !deadline || !http_receive->http_cerver
		|| !http_receive->cr || !http_receive->cr->connection || !http_receive->cr->connection->socket
	) {
		socket_wait_watch_set (NULL);
		return;
	}

	// the same response goes on: what its client confirmed so far counts
	if (!fresh && (watch->owner == http_receive) && (watch->base.deadline == deadline)) {
		socket_wait_watch_set (&watch->base);
		return;
	}

	// a watch is never in the list between two waits
	watch->base.deadline = deadline;
	watch->base.tick = http_pressure_tick;
	watch->base.leave = http_pressure_leave;

	watch->owner = http_receive;
	watch->http_cerver = http_receive->http_cerver;
	watch->thpool = thpool;

	watch->started = 0;
	watch->confirmed = 0;
	watch->queued = -1;
	watch->sock_fd = -1;

	watch->window_started = 0;
	watch->window_confirmed = 0;
	watch->previous_confirmed = 0;
	watch->has_previous = false;

	http_pressure_address (watch, http_receive->cr->connection->socket->sock_fd);

	socket_wait_watch_set (&watch->base);

}

#pragma endregion
