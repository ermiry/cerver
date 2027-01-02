#include <stdbool.h>
#include <string.h>
#include <time.h>

#include <stddef.h>

#include <pthread.h>
#include <sys/socket.h>

#include <netinet/in.h>
#include <linux/tcp.h>
#include <linux/version.h>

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

#include "cerver/http/http2/connection.h"

#include "cerver/utils/log.h"

#define HTTP_PRESSURE_MILLISECONDS_PER_SECOND		1000
#define HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND	1000000
#define HTTP_PRESSURE_MICROSECONDS_PER_MILLISECOND	1000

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

	// the response, only to tell it from the next one of its thread: the receive of a connection that is kept is the
	// one of all its requests, so when its request started tells one from the other
	const HttpReceive *owner;
	double request_started;

	HttpCerver *http_cerver;
	Thpool *thpool;

	// the rest was set for its response: most of them never wait, so the one of a socket is set in its first wait
	bool ready;

	// what its client took is known, so it can be the one that ends: a thread that waits for the socket that
	// another one writes is only counted
	bool judged;

	// when the response started, when its first wait did and when the one that goes on did, in milliseconds; 0
	// before and between them
	u64 began;
	u64 started;
	u64 wait_started;

	// the last time that it was looked at: something else than the time can wake up a wait
	u64 looked;

	// a response that went on for a while before its first wait had a client that took it: that long, and no more
	// than two windows, is added to the time before it can end
	u64 patience;

	// two round trips to its client and a part more, when its connection was measured the first time: what it takes
	// is not known before it. Written by its thread, also while it is with the ones that wait, with atomic operations
	u64 far;

	// its connection told a round trip: only its thread uses it
	bool far_known;

	// requests waited for a thread in the part before this one of its wait
	bool busy;

	// it was with the ones that wait when its last wait ended: its next wait goes back with them as it starts
	bool returns;

	// another thread of its pool found it the worst one, with what it had when it was looked at last, and told
	// it: its own thread looks at it again the next time that it asks, with what its client took until then, and
	// ends it if it still has to. Written with the mutex and read without it, with atomic operations
	bool ends;

	// of a stream: its client closed its window, so what it takes is counted for the stream and not for its connection
	bool own;

	// what its client had taken when what is counted last changed, that is added to what it takes since then, all
	// that it took so far, and what had left the stream then
	u64 counted;
	u64 total;
	u64 left;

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

	// its client had room until the response settled, so what it did not confirm can be on its way: a network that is
	// slow, or that sends it again, is not a client that does not read. It is never asked again after that
	bool room;

	// what the kernel of its client took by itself when the response started is not what its client reads: a
	// client that has no room a moment after the first wait is counted from there, once. What it had taken then,
	// and when its speed is counted from
	bool settled;
	u64 discount;
	u64 rated;

	// what its client took of its response pays for the time that it is silent after it: until when, the bytes that
	// did not pay yet, and when it was looked at last. What its kernel had confirmed then, or what was delivered of
	// its response in HTTP/2, is only of its thread
	u64 paid;
	u64 unpaid;
	u64 paid_looked;
	u64 taken_last;

	// the responses of its connection that waited then, that share what the silence costs
	u64 shares;

	// of HTTP/2: its connection, that keeps what its client took of all its responses and until when it paid; what was
	// delivered of all of them, what waited in this machine, and the places of the bytes of this one between the
	// others, as it was looked at, only of its thread; and until when they paid when that time is also the one of this
	// response, with the mutex
	struct Http2Connection *http2;
	u64 delivered_all;
	u64 here;
	const HttpPressurePlaces *places;
	u64 lent;

} HttpPressureWatch;

// what is told apart for each HTTP cerver
typedef struct HttpPressureCerver {

	// written with the mutex and read without it, with atomic operations: each response asks for them
	const HttpCerver *http_cerver;
	bool relief;
	u64 min_rate;

	u64 cuts;

	// the last line of the log, the cuts since it, and the pool of the last one
	u64 logged;
	u64 unlogged;
	char pool[THPOOL_NAME_SIZE];

} HttpPressureCerver;

// a response that ended, to count the ones that a pool ended a moment ago
typedef struct HttpPressureCut {

	const Thpool *thpool;
	u64 when;

} HttpPressureCut;

// a response that was told to look at itself, to count the ones of a pool that may be about to end: whose it is
// only tells one from another, it is never used
typedef struct HttpPressureTold {

	const Thpool *thpool;
	u64 when;
	const void *who;

} HttpPressureTold;

#pragma endregion

#pragma region state

static pthread_mutex_t http_pressure_mutex = PTHREAD_MUTEX_INITIALIZER;

static HttpPressureWatch *http_pressure_waiting = NULL;

static HttpPressureCerver http_pressure_cervers[HTTP_PRESSURE_CERVERS];

// the places from the first one that had an HTTP cerver at some time: the ones after them never had one
static unsigned int http_pressure_cervers_used = 0;

static HttpPressureCut http_pressure_recent[HTTP_PRESSURE_RECENT];
static unsigned int http_pressure_recent_next = 0;

static HttpPressureTold http_pressure_told[HTTP_PRESSURE_RECENT];
static unsigned int http_pressure_told_next = 0;

// when the next line of the log about the responses that ended is due, in milliseconds; 0 with nothing to say. A
// thread says it when it holds nothing, and no send asks for the mutex before that time
static u64 http_pressure_log_due = 0;

// of each thread: the one of the waits for the socket of its response, the one of the waits of a stream for
// something else, and the one of its wait for the socket that another thread writes
static __thread HttpPressureWatch http_pressure_watch_of_thread;
static __thread HttpPressureWatch http_pressure_stream_of_thread;
static __thread HttpPressureWatch http_pressure_blocked_of_thread;

// of each thread: when its last wait for its client ended, of its socket or of its stream; 0 before the first one
static __thread u64 http_pressure_waited_until = 0;

// the response of its thread that ended to relieve its pool, if the last one did
static __thread const HttpReceive *http_pressure_cut_of_thread = NULL;
static __thread double http_pressure_cut_request_started = 0;

// the times come from the same variable: neither one is before the other
static bool http_pressure_is_of_request (
	const HttpReceive *owner, const double owner_started, const HttpReceive *http_receive, const double started
) {

	return (owner == http_receive) && !(owner_started < started) && !(owner_started > started);

}

// each thread that sends the pieces of a response has its own watch of it, with what its client took in its waits
static bool http_pressure_watches (const HttpPressureWatch *watch, const HttpReceive *http_receive) {

	return http_receive && http_pressure_is_of_request (
		watch->owner, watch->request_started, http_receive, http_receive->start_time
	);

}

static u64 http_pressure_now (void) {

	struct timespec now = CERVER_ZERO_INITIALIZER;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * HTTP_PRESSURE_MILLISECONDS_PER_SECOND)
		+ ((u64) now.tv_nsec / HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND);

}

// what is kept of an HTTP cerver, NULL when it has nothing. Without the mutex only what is atomic can be read: a cerver
// is only forgotten once nothing uses it, so its place does not change while it is asked for
static HttpPressureCerver *http_pressure_cerver_find (const HttpCerver *http_cerver) {

	const unsigned int used = __atomic_load_n (&http_pressure_cervers_used, __ATOMIC_ACQUIRE);

	for (unsigned int idx = 0; idx < used; idx++) {
		HttpPressureCerver *kept = &http_pressure_cervers[idx];
		if (__atomic_load_n (&kept->http_cerver, __ATOMIC_ACQUIRE) == http_cerver) return kept;
	}

	return NULL;

}

// with the mutex: what is kept of an HTTP cerver, that takes a place if it has none; NULL when all of them are taken
static HttpPressureCerver *http_pressure_cerver_get (const HttpCerver *http_cerver) {

	if (!http_cerver) return NULL;

	HttpPressureCerver *kept = http_pressure_cerver_find (http_cerver);

	for (unsigned int idx = 0; !kept && (idx < HTTP_PRESSURE_CERVERS); idx++) {
		if (!http_pressure_cervers[idx].http_cerver) {
			kept = &http_pressure_cervers[idx];

			kept->cuts = 0;
			kept->logged = 0;
			kept->unlogged = 0;
			kept->pool[0] = '\0';
			__atomic_store_n (&kept->relief, HTTP_PRESSURE_DEFAULT_RELIEF, __ATOMIC_RELAXED);
			__atomic_store_n (&kept->min_rate, HTTP_PRESSURE_MIN_RATE, __ATOMIC_RELAXED);

			// a thread that finds it has all of the above
			__atomic_store_n (&kept->http_cerver, http_cerver, __ATOMIC_RELEASE);
			if (idx >= http_pressure_cervers_used) {
				__atomic_store_n (&http_pressure_cervers_used, idx + 1, __ATOMIC_RELEASE);
			}
		}
	}

	return kept;

}

// an HTTP cerver without a place is as one that was never told anything
static bool http_pressure_relieves (const HttpCerver *http_cerver) {

	if (!http_cerver) return false;

	const HttpPressureCerver *kept = http_pressure_cerver_find (http_cerver);

	return kept ? __atomic_load_n (&kept->relief, __ATOMIC_RELAXED) : HTTP_PRESSURE_DEFAULT_RELIEF;

}

void http_pressure_forget (const HttpCerver *http_cerver) {

	if (!http_cerver) return;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	HttpPressureCerver *kept = http_pressure_cerver_find (http_cerver);
	if (kept) __atomic_store_n (&kept->http_cerver, NULL, __ATOMIC_RELEASE);

	(void) pthread_mutex_unlock (&http_pressure_mutex);

}

void http_cerver_set_send_pressure_relief (HttpCerver *http_cerver, const bool relief) {

	if (!http_cerver) return;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	HttpPressureCerver *kept = http_pressure_cerver_get (http_cerver);
	if (kept) __atomic_store_n (&kept->relief, relief, __ATOMIC_RELAXED);

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	if (!kept) {
		cerver_log_error (
			"The relief of the pools of an HTTP cerver was not changed - a process tells %d of them apart",
			HTTP_PRESSURE_CERVERS
		);
	}

}

bool http_cerver_get_send_pressure_relief (const HttpCerver *http_cerver) {

	return http_pressure_relieves (http_cerver);

}

static u64 http_pressure_min_rate (const HttpCerver *http_cerver) {

	if (!http_cerver) return 0;

	const HttpPressureCerver *kept = http_pressure_cerver_find (http_cerver);

	return kept ? __atomic_load_n (&kept->min_rate, __ATOMIC_RELAXED) : HTTP_PRESSURE_MIN_RATE;

}

void http_cerver_set_send_pressure_min_rate (HttpCerver *http_cerver, const u64 min_rate) {

	if (!http_cerver) return;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	HttpPressureCerver *kept = http_pressure_cerver_get (http_cerver);
	if (kept) __atomic_store_n (&kept->min_rate, min_rate ? min_rate : HTTP_PRESSURE_MIN_RATE, __ATOMIC_RELAXED);

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	if (!kept) {
		cerver_log_error (
			"The relief of the pools of an HTTP cerver was not changed - a process tells %d of them apart",
			HTTP_PRESSURE_CERVERS
		);
	}

}

u64 http_cerver_get_send_pressure_min_rate (const HttpCerver *http_cerver) {

	return http_pressure_min_rate (http_cerver);

}

u64 http_cerver_get_send_pressure_cuts (const HttpCerver *http_cerver) {

	(void) pthread_mutex_lock (&http_pressure_mutex);

	const HttpPressureCerver *kept = http_cerver ? http_pressure_cerver_find (http_cerver) : NULL;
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

// the bytes per second that the client of a response takes: the least of what it did since the first wait of the
// response and of what it did lately. The first one is not moved by a client that takes a few bytes once in a while
// to look alive, the second one by a client that was fast and stopped. What it took while the thread sent counts
// as what it took while the thread waited: a client that reads fast and stops for a moment is a fast one
static u64 http_pressure_rate (const HttpPressureWatch *watch, const u64 now) {

	const u64 age = (now > watch->rated) ? (now - watch->rated) : 1;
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

	// one that is counted again from after its first wait is watched for as long as a window: a client that reads
	// less than its buffer holds in that time shows nothing until its kernel has room again
	const bool observed = (watch->rated == watch->started)
		|| ((now >= watch->rated) && ((now - watch->rated) >= HTTP_PRESSURE_OBSERVED));

	// the time of its distance is not one more: a response that went on for a while has its patience already
	// one that had room has the most of them, the time that one without room is watched for: its first round trip was
	// measured before its network had anything to take
	const u64 patient = grace + watch->patience;
	const u64 far = watch->room ? HTTP_PRESSURE_FAR_MOST : __atomic_load_n (&watch->far, __ATOMIC_RELAXED);
	const u64 least = (far > patient) ? far : patient;

	return watch->judged && (now >= watch->started) && ((now - watch->started) >= least) && observed
		&& (now >= watch->paid) && (now >= watch->lent);

}

// with the mutex: the only response of a pool that can end now, the worst one: the one whose client takes the least,
// when that is less than the minimum of its cerver, and the one that waited the longest among the ones that are
// as slow. A client that takes more than that keeps its thread, however many requests wait: it does nothing wrong,
// and a pool with more of them than threads serves them in turns
static HttpPressureWatch *http_pressure_worst (const HttpPressureWatch *watch, const u64 now, const u64 grace) {

	HttpPressureWatch *slowest = NULL;
	u64 slowest_rate = 0;

	for (HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
		// one that was already told to end is not the next one
		if (
			(other->thpool == watch->thpool) && !__atomic_load_n (&other->ends, __ATOMIC_RELAXED)
			&& http_pressure_is_judged (other, now, grace)
		) {
			const u64 rate = http_pressure_rate (other, now);

			if (!slowest || (rate < slowest_rate) || ((rate == slowest_rate) && (other->started < slowest->started))) {
				slowest = other;
				slowest_rate = rate;
			}
		}
	}

	return (slowest && (slowest_rate < http_pressure_min_rate (watch->http_cerver))) ? slowest : NULL;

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

// with the mutex: the responses of a pool that were told a moment ago and did not answer yet: one of them can be
// between two of its waits, so they are not counted with the ones that wait
static unsigned int http_pressure_told_count (const Thpool *thpool, const u64 now) {

	unsigned int count = 0;
	for (unsigned int idx = 0; idx < HTTP_PRESSURE_RECENT; idx++) {
		const HttpPressureTold *told = &http_pressure_told[idx];

		if ((told->thpool == thpool) && told->when && (now >= told->when) && ((now - told->when) < HTTP_PRESSURE_FOLLOWS)) {
			count += 1;
		}
	}

	return count;

}

// with the mutex: the worst response of a pool is told to look at itself again
static void http_pressure_tell (HttpPressureWatch *watch, const u64 now) {

	http_pressure_told[http_pressure_told_next] = (HttpPressureTold) { watch->thpool, now, watch };
	http_pressure_told_next = (http_pressure_told_next + 1) % HTTP_PRESSURE_RECENT;

	__atomic_store_n (&watch->ends, true, __ATOMIC_RELAXED);

}

// with the mutex: a response answered what it was told, or it will not
static void http_pressure_untold (HttpPressureWatch *watch) {

	if (__atomic_load_n (&watch->ends, __ATOMIC_RELAXED)) {
		for (unsigned int idx = 0; idx < HTTP_PRESSURE_RECENT; idx++) {
			if (http_pressure_told[idx].who == watch) (void) memset (&http_pressure_told[idx], 0, sizeof (HttpPressureTold));
		}

		__atomic_store_n (&watch->ends, false, __ATOMIC_RELAXED);
	}

}

// with the mutex: a response ends to free its thread
static void http_pressure_ended (HttpPressureWatch *watch, const u64 now) {

	http_pressure_cut_of_thread = watch->owner;
	http_pressure_cut_request_started = watch->request_started;

	http_pressure_untold (watch);

	http_pressure_list_remove (watch);

	http_pressure_recent[http_pressure_recent_next] = (HttpPressureCut) { watch->thpool, now };
	http_pressure_recent_next = (http_pressure_recent_next + 1) % HTTP_PRESSURE_RECENT;

	HttpPressureCerver *kept = http_pressure_cerver_get (watch->http_cerver);
	if (kept) {
		kept->cuts += 1;
		kept->unlogged += 1;

		(void) memcpy (kept->pool, watch->thpool->name, THPOOL_NAME_SIZE);
		kept->pool[THPOOL_NAME_SIZE - 1] = '\0';

		// its thread can hold the mutex of a connection here: the log is of the next one that holds nothing
		const u64 due = kept->logged ? (kept->logged + HTTP_PRESSURE_LOG_INTERVAL) : now;
		const u64 current = __atomic_load_n (&http_pressure_log_due, __ATOMIC_RELAXED);
		if (!current || (due < current)) __atomic_store_n (&http_pressure_log_due, due, __ATOMIC_RELAXED);
	}

}

// what waits in this machine of a connection: above its socket, and in it until its client confirms it
// returns false when it is not known
static bool http_pressure_here (const int sock_fd, const u64 kept, u64 *here) {

	const int queued = socket_get_queued (sock_fd);

	*here = kept + ((queued > 0) ? (u64) queued : 0);

	return (queued >= 0);

}

// what arrived of a stream when some bytes of its connection did. Of what left it until one of its places, no more
// waits than what its connection sent until then and did not arrive: each place tells it without what is behind it,
// and never more than what arrived
static u64 http_pressure_places_arrived (const HttpPressurePlaces *places, const u64 arrived) {

	u64 most = 0;
	for (unsigned int idx = 0; idx < HTTP_PRESSURE_PLACES; idx++) {
		const u64 waits = (places->all[idx] > arrived) ? (places->all[idx] - arrived) : 0;
		const u64 own = (places->own[idx] > waits) ? (places->own[idx] - waits) : 0;

		if (own > most) most = own;
	}

	return most;

}

// what the client of a stream took since it was looked at last, and of all the ones of its connection: what left them
// and is not in this machine any more. A thread that waits for the socket holds it, so nothing waits behind its stream
static void http_pressure_earns_delivered (
	HttpPressureWatch *watch, const int sock_fd, const u64 left, const u64 kept
) {

	const u64 left_all = __atomic_load_n (&watch->http2->responses_left, __ATOMIC_RELAXED);

	u64 here = 0;
	if (http_pressure_here (sock_fd, kept, &here)) {
		const u64 arrived = (left_all > here) ? (left_all - here) : 0;

		u64 delivered = (left > here) ? (left - here) : 0;
		if (watch->places) delivered = http_pressure_places_arrived (watch->places, arrived);

		if (delivered > watch->taken_last) {
			watch->unpaid += delivered - watch->taken_last;
			watch->taken_last = delivered;
		}

		watch->delivered_all = arrived;
		watch->here = here;
	}

}

// what the client of a response took since it was looked at last, to pay for its silence
static void http_pressure_earns (
	HttpPressureWatch *watch, const int sock_fd, const u64 acked, const u64 left, const u64 kept
) {

	if (watch->http2) http_pressure_earns_delivered (watch, sock_fd, left, kept);

	else if (acked > watch->taken_last) {
		watch->unpaid += acked - watch->taken_last;
		watch->taken_last = acked;
	}

}

// the first look: what its client took of the response before it waited pays too, it can be all that it took. What it
// confirmed before it in the same connection does not
static void http_pressure_earns_first (
	HttpPressureWatch *watch, const int sock_fd, const u64 acked, const u64 left, const u64 kept
) {

	if (watch->http2) http_pressure_earns_delivered (watch, sock_fd, left, kept);

	else {
		watch->taken_last = acked;

		u64 here = 0;
		if (http_pressure_here (sock_fd, kept, &here) && (left > here)) watch->unpaid = left - here;
	}

}

// the bytes that pay for a second of silence in a cerver
static u64 http_pressure_paid_rate (const HttpCerver *http_cerver) {

	const u64 min_rate = http_pressure_min_rate (http_cerver);
	const u64 rate = (min_rate < (UINT64_MAX / HTTP_PRESSURE_PAID_TIMES)) ? (min_rate * HTTP_PRESSURE_PAID_TIMES) : UINT64_MAX;

	return (rate > HTTP_PRESSURE_PAID_RATE) ? rate : HTTP_PRESSURE_PAID_RATE;

}

static u64 http_pressure_paid_time (const HttpCerver *http_cerver, const u64 bytes) {

	return (bytes * HTTP_PRESSURE_MILLISECONDS_PER_SECOND) / http_pressure_paid_rate (http_cerver);

}

// until when some bytes pay, after what was paid before and from the moment that they were taken in
static u64 http_pressure_paid_until (
	const HttpCerver *http_cerver, const u64 bytes, const u64 paid, const u64 since, const u64 now
) {

	if (!bytes) return paid;

	const u64 from = (paid > since) ? paid : since;
	const u64 until = from + http_pressure_paid_time (http_cerver, bytes);

	return (until < (now + HTTP_PRESSURE_PAID_MOST)) ? until : (now + HTTP_PRESSURE_PAID_MOST);

}

// what leaves the streams of a connection pays from the moment that it leaves, also when no thread waits: a response that
// waits later has what is left of that time, and what left long ago paid for a time that passed. The threads of two
// streams can be here at once: the bytes are of the one that takes them
void http_pressure_sent (
	const HttpCerver *http_cerver, Http2Connection *connection, HttpPressurePlaces *places,
	const u64 own, const u64 bytes
) {

	const u64 left = __atomic_add_fetch (&connection->responses_left, bytes, __ATOMIC_RELAXED);

	// the last place moves with the stream until it is far enough from the one before it
	const unsigned int before = (places->last + HTTP_PRESSURE_PLACES - 1) % HTTP_PRESSURE_PLACES;
	if ((places->own[places->last] - places->own[before]) >= HTTP_PRESSURE_PLACES_EACH) {
		places->last = (places->last + 1) % HTTP_PRESSURE_PLACES;
	}

	places->all[places->last] = left;
	places->own[places->last] = own;

	u64 timed = __atomic_load_n (&connection->responses_timed, __ATOMIC_RELAXED);
	if (
		(left >= timed) && ((left - timed) >= HTTP_PRESSURE_SENT_LEAST)
		&& __atomic_compare_exchange_n (
			&connection->responses_timed, &timed, left, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED
		)
	) {
		const u64 now = http_pressure_now ();
		const u64 paid = __atomic_load_n (&connection->responses_paid, __ATOMIC_RELAXED);

		__atomic_store_n (
			&connection->responses_paid,
			http_pressure_paid_until (http_cerver, left - timed, paid, now, now), __ATOMIC_RELAXED
		);
	}

}

// with the mutex: what a client took of all the responses of a connection of HTTP/2 pays once, whichever of them is
// looked at. It pays from the look before, when one of them waited then. When none did, its time is the one that ran
// since each byte left, without what still waits in this machine
static void http_pressure_pays_connection (HttpPressureWatch *watch, const u64 now) {

	Http2Connection *connection = watch->http2;

	u64 bytes = 0;
	if (watch->delivered_all > connection->pressure_taken) {
		bytes = watch->delivered_all - connection->pressure_taken;
		connection->pressure_taken = watch->delivered_all;
	}

	if ((now - connection->pressure_looked) <= HTTP_PRESSURE_FOLLOWS) {
		connection->pressure_paid = http_pressure_paid_until (
			watch->http_cerver, bytes, connection->pressure_paid, connection->pressure_looked, now
		);
	}

	else {
		const u64 paid = __atomic_load_n (&connection->responses_paid, __ATOMIC_RELAXED);
		const u64 waits = http_pressure_paid_time (watch->http_cerver, watch->here);

		if ((paid > waits) && ((paid - waits) > connection->pressure_paid)) connection->pressure_paid = paid - waits;
	}

	connection->pressure_looked = now;

}

// with the mutex: the responses of a connection of HTTP/2 that wait, with this one. A client that takes several of them
// at once takes each one that much slower, and all of them pay together what one would. The price of each one is
// never under the least speed of its cerver
static u64 http_pressure_shares (const HttpPressureWatch *watch) {

	u64 shares = 1;
	for (
		const HttpPressureWatch *other = http_pressure_waiting;
		other && watch->http2 && (shares < HTTP_PRESSURE_PAID_TIMES); other = other->next
	) {
		if ((other != watch) && (other->http2 == watch->http2)) shares += 1;
	}

	return shares;

}

// with the mutex: what a client took pays for its silence once, after what it paid before
// a client that uses what it takes at an even speed can say it in few and large steps, as one of HTTP/2 that gives
// back half of a large window each time: between two of them it looks as one that stopped, for as long as it takes to
// use a step. It pays from the look before, when it was not taken yet: one that takes a little again and again is
// always behind, and is judged as soon as one that takes nothing
static void http_pressure_pays (HttpPressureWatch *watch, const u64 now) {

	// what is left of its time is worth more or less when the ones that share its cost change, never more than the most
	const u64 shares = http_pressure_shares (watch);
	if (watch->paid > now) {
		const u64 left = ((watch->paid - now) * shares) / watch->shares;
		watch->paid = now + ((left < HTTP_PRESSURE_PAID_MOST) ? left : HTTP_PRESSURE_PAID_MOST);
	}

	watch->shares = shares;

	watch->paid = http_pressure_paid_until (
		watch->http_cerver, watch->unpaid * shares, watch->paid, watch->paid_looked ? watch->paid_looked : now, now
	);

	watch->unpaid = 0;
	watch->paid_looked = now;

	// a stream with its window open waits for what its client does with the whole connection: the other responses can
	// have taken all of its window. One whose own window is closed only has the time of what it took
	if (watch->http2) {
		http_pressure_pays_connection (watch, now);

		watch->lent = watch->own ? 0 : watch->http2->pressure_paid;
	}

}

// with the mutex: what the client of a response took so far
static void http_pressure_count (
	HttpPressureWatch *watch, const u64 now, const u64 confirmed, const bool closed
) {

	http_pressure_pays (watch, now);

	// the first look after the response settled: a client without room then was given what was counted so far
	// without reading it, by its kernel or by the window that its stream started with, and what it takes is
	// counted from here. All of it can have been taken before the first wait, by the kernel of the client of a
	// socket or with the window that a stream started with, so nothing was counted since: it is watched from here
	// all the same. Only a stream that was given nothing is counted as it was, its window started closed
	const u64 far = __atomic_load_n (&watch->far, __ATOMIC_RELAXED);
	const u64 settles = (far > HTTP_PRESSURE_SETTLE) ? far : HTTP_PRESSURE_SETTLE;
	if (!watch->settled) watch->room = !closed;
	if (!watch->settled && (now >= watch->started) && ((now - watch->started) >= settles)) {
		watch->settled = true;

		if (closed && (confirmed || !watch->own || watch->left)) {
			watch->discount = confirmed;
			watch->rated = now;

			watch->confirmed = 0;

			watch->window_started = now;
			watch->window_first = 0;
			watch->previous_confirmed = 0;
			watch->previous_time = 0;
			watch->has_previous = false;

			return;
		}
	}

	const u64 taken = (confirmed > watch->discount) ? (confirmed - watch->discount) : 0;

	// a window that ended is the one before the next
	if ((now - watch->window_started) >= HTTP_PRESSURE_WINDOW) {
		watch->previous_confirmed = watch->confirmed - watch->window_first;
		watch->previous_time = now - watch->window_started;
		watch->has_previous = true;

		watch->window_first = watch->confirmed;
		watch->window_started = now;
	}

	if (taken > watch->confirmed) watch->confirmed = taken;

}

// a wait of a response starts: when it was looked at last, and whether a request waited then, are of the response
// and not of each of its waits, or a client that wakes up its thread again and again would never be looked at twice
// returns true when the wait just started
static bool http_pressure_wait_starts (HttpPressureWatch *watch) {

	if (watch->wait_started) return false;

	watch->wait_started = http_pressure_now ();

	return true;

}

// the time between two waits of a thread, when it is more than a part, is not of its client: the handler of its
// response took it, or its client took all that there was. Its response started that much later, for the waits of
// its socket and for the ones of its stream: a client that goes from ones to the others makes no time of its own.
// The wait for the socket that another thread writes is a wait as the others: what the client takes of its whole
// connection goes on in it
static void http_pressure_pause_ends (const HttpReceive *http_receive, const u64 now) {

	const u64 until = http_pressure_waited_until;

	if (until && (now > until) && ((now - until) > HTTP_PRESSURE_PART)) {
		const u64 pause = now - until;

		HttpPressureWatch *of_thread[] = { &http_pressure_watch_of_thread, &http_pressure_stream_of_thread };
		for (unsigned int idx = 0; idx < (sizeof (of_thread) / sizeof (of_thread[0])); idx++) {
			HttpPressureWatch *other = of_thread[idx];

			// a watch is not with the ones that wait between two waits: nobody else reads it now. The one of a
			// first wait did not start yet
			if (http_pressure_watches (other, http_receive) && other->started) {
				other->started += pause;
				other->rated += pause;
				other->window_started += pause;
				if (other->paid) other->paid += pause;
				if (other->paid_looked) other->paid_looked += pause;
			}
		}
	}

	// the pause is taken once, whichever of the waits of the thread comes after it
	http_pressure_waited_until = now;

}

// as a wait starts, also the first one of its watch: the other one of its thread can have waited before the pause
static void http_pressure_wait_resumes (const HttpPressureWatch *watch) {

	http_pressure_pause_ends (watch->owner, watch->wait_started);

}

// a wait that just started is with the ones of its pool again when the one before it was, a moment ago: the waits
// of a client that wakes up its thread many times in a second are one for the others, that count the threads that
// wait. A response that was never looked at does not take the mutex
static void http_pressure_wait_returns (HttpPressureWatch *watch) {

	if (
		watch->returns && (watch->wait_started >= watch->looked)
		&& ((watch->wait_started - watch->looked) <= HTTP_PRESSURE_FOLLOWS)
	) {
		(void) pthread_mutex_lock (&http_pressure_mutex);
		http_pressure_list_add (watch);
		(void) pthread_mutex_unlock (&http_pressure_mutex);
	}

	watch->returns = false;

}

// a wait that just started asks for nothing but the time when its response was looked at a moment ago: most waits
// end before the next look
static bool http_pressure_looked_lately (const HttpPressureWatch *watch) {

	return (watch->wait_started >= watch->looked) && ((watch->wait_started - watch->looked) < HTTP_PRESSURE_PART);

}

// the first wait of a response: what its client takes is counted from here
static void http_pressure_starts (HttpPressureWatch *watch, const bool measured, const u64 first) {

	watch->started = watch->wait_started;
	watch->window_started = watch->wait_started;

	const u64 before = (watch->started > watch->began) ? (watch->started - watch->began) : 0;
	watch->patience = (before < (HTTP_PRESSURE_WINDOW * 2)) ? before : (HTTP_PRESSURE_WINDOW * 2);

	watch->measured = measured;
	watch->first = first;

	// its first look is a part after its first wait started
	watch->looked = watch->started;
	watch->busy = false;

	watch->room = false;
	watch->settled = false;
	watch->discount = 0;
	watch->rated = watch->started;

}

// before each part of a wait of a thread, after the first one: the response waits with the others of its pool, and
// it ends when it is the worst of them and a request keeps waiting for a thread
// returns true to end the wait as one whose time passed
static bool http_pressure_part (
	HttpPressureWatch *watch, const bool measured, const u64 confirmed, const bool closed
) {

	// a wait that something else than the time wakes up is looked at once in each part of it: two looks are never
	// closer than that, or a request that waited for an instant would seem one that keeps waiting
	const u64 looks = http_pressure_now ();
	if ((looks - watch->looked) < HTTP_PRESSURE_PART) return false;

	// the look before this one is too old to say that a request kept waiting since then
	const bool follows = ((looks - watch->looked) <= HTTP_PRESSURE_FOLLOWS);

	watch->looked = looks;

	// the jobs that wait for a thread: the mutex of the pool is never taken with the one of the pressure. The idle
	// connections that a thread gave back a moment ago are not requests that wait: a free thread goes around them
	const unsigned int threads = watch->thpool->n_threads;
	const unsigned int waiting_jobs = thpool_get_queued_waiting (
		watch->thpool, HTTP_PRESSURE_RETURNED, HTTP_PRESSURE_RETURNED_EACH, HTTP_PRESSURE_RETURNED_MOST
	);

	bool cut = false;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	// with the mutex: no response in the list started after it
	const u64 now = http_pressure_now ();

	watch->judged = measured;
	if (measured) http_pressure_count (watch, now, confirmed, closed);

	http_pressure_list_add (watch);

	// a request that waits in one part of a wait and is gone in the next one found a thread by itself
	const bool was_busy = watch->busy && follows;
	watch->busy = (waiting_jobs > 0);

	if (watch->judged && was_busy && waiting_jobs && http_pressure_relieves (watch->http_cerver)) {
		unsigned int of_pool = 0;
		for (const HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
			if (other->thpool == watch->thpool) of_pool += 1;
		}

		// a pool with more jobs waiting than it can take soon judges its clients sooner
		const u64 grace = (waiting_jobs >= (threads * 2)) ? HTTP_PRESSURE_GRACE_HEAVY : HTTP_PRESSURE_GRACE;

		const unsigned int pool_limit = (threads > 1) ? (threads - 1) : 1;

		// all the threads but one wait, and more requests wait than responses ended a moment ago or can be about
		// to: one more ends, the worst one, and the rest are looked at again without it. The one that looks is
		// seldom the worst: a thread looks when its wait starts, right after its client took something. The worst
		// one is told, and its own thread looks at it again within a part of its wait
		if (
			(of_pool >= pool_limit)
			&& (waiting_jobs > (http_pressure_recent_count (watch->thpool, now) + http_pressure_told_count (watch->thpool, now)))
		) {
			HttpPressureWatch *worst = http_pressure_worst (watch, now, grace);

			if (worst == watch) {
				cut = true;

				http_pressure_ended (watch, now);
			}

			else if (worst) http_pressure_tell (worst, now);
		}
	}

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	return cut;

}

// a response that another thread found the worst one looks at itself, in its own thread: what the other one saw
// was what it had when it was looked at last, and its client can have taken more since then, or the request that
// waited can have found a thread. It ends only if a request still waits, its client can be judged, and it still
// takes less than the least; it does not have to be the worst one any more
// returns true to end its wait as one whose time passed
static bool http_pressure_review (
	HttpPressureWatch *watch, const bool measured, const u64 confirmed, const bool closed
) {

	// the mutex of the pool is never taken with the one of the pressure
	const unsigned int threads = watch->thpool->n_threads;
	const unsigned int waiting_jobs = thpool_get_queued_waiting (
		watch->thpool, HTTP_PRESSURE_RETURNED, HTTP_PRESSURE_RETURNED_EACH, HTTP_PRESSURE_RETURNED_MOST
	);

	bool cut = false;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	const u64 now = http_pressure_now ();

	watch->judged = measured;
	if (measured) http_pressure_count (watch, now, confirmed, closed);

	http_pressure_untold (watch);

	const u64 grace = (waiting_jobs >= (threads * 2)) ? HTTP_PRESSURE_GRACE_HEAVY : HTTP_PRESSURE_GRACE;

	if (
		waiting_jobs && http_pressure_relieves (watch->http_cerver) && http_pressure_is_judged (watch, now, grace)
		&& (http_pressure_rate (watch, now) < http_pressure_min_rate (watch->http_cerver))
	) {
		cut = true;

		http_pressure_ended (watch, now);
	}

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	return cut;

}

// the lines of the log about the responses that ended, one for each cerver once in a while: its thread holds
// nothing here, and a log that stops does not stop the threads that wait
static void http_pressure_log (void) {

	typedef struct { u64 unlogged; u64 cuts; char pool[THPOOL_NAME_SIZE]; } Line;

	Line lines[HTTP_PRESSURE_LOG_LINES];
	unsigned int n_lines = 0;

	(void) pthread_mutex_lock (&http_pressure_mutex);

	const u64 now = http_pressure_now ();

	// the first of the lines that are left: no send asks about them before it
	u64 next = 0;
	for (unsigned int idx = 0; idx < HTTP_PRESSURE_CERVERS; idx++) {
		HttpPressureCerver *kept = &http_pressure_cervers[idx];

		if (kept->http_cerver && kept->unlogged) {
			const bool due = !kept->logged || ((now - kept->logged) >= HTTP_PRESSURE_LOG_INTERVAL);

			if (due && (n_lines < HTTP_PRESSURE_LOG_LINES)) {
				lines[n_lines].unlogged = kept->unlogged;
				lines[n_lines].cuts = kept->cuts;
				(void) memcpy (lines[n_lines].pool, kept->pool, THPOOL_NAME_SIZE);
				n_lines += 1;

				kept->logged = now;
				kept->unlogged = 0;
			}

			else {
				const u64 line = due ? now : (kept->logged + HTTP_PRESSURE_LOG_INTERVAL);
				if (!next || (line < next)) next = line;
			}
		}
	}

	__atomic_store_n (&http_pressure_log_due, next, __ATOMIC_RELAXED);

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	for (unsigned int idx = 0; idx < n_lines; idx++) {
		cerver_log_with_date (
			LOG_TYPE_WARNING, LOG_TYPE_HTTP,
			"%llu responses ended before their send timeout to free threads of pool %s - "
			"their clients did not read - %llu in total",
			(unsigned long long) lines[idx].unlogged, lines[idx].pool, (unsigned long long) lines[idx].cuts
		);
	}

}

// the distance of a client, once: a measure of later is one that it can make longer. A connection has none until its
// client confirms something when the answer of its start was sent twice, that is what happens with one that is far
// away: it is the longest one until then
static void http_pressure_far (HttpPressureWatch *watch, const u32 round_trip) {

	if (!watch->far_known) {
		u64 far = (((u64) round_trip * 2) / HTTP_PRESSURE_MICROSECONDS_PER_MILLISECOND) + HTTP_PRESSURE_PART;
		if (!round_trip || (far > HTTP_PRESSURE_FAR_MOST)) far = HTTP_PRESSURE_FAR_MOST;

		__atomic_store_n (&watch->far, far, __ATOMIC_RELAXED);
		watch->far_known = (round_trip > 0);
	}

}

// the bytes that the peer of a socket confirmed since it was connected, and whether it says now that it has no room
// for a segment more: a kernel that does not tell its window is one whose client always has room
static bool http_pressure_watch_acked (HttpPressureWatch *watch, const int sock_fd, u64 *acked, bool *closed) {

	struct tcp_info info;
	(void) memset (&info, 0, sizeof (struct tcp_info));
	socklen_t size = sizeof (struct tcp_info);

	const bool known = !getsockopt (sock_fd, IPPROTO_TCP, TCP_INFO, &info, &size)
		&& (size >= (offsetof (struct tcp_info, tcpi_bytes_acked) + sizeof (info.tcpi_bytes_acked)));

	if (known) {
		*acked = (u64) info.tcpi_bytes_acked;

		if (watch) http_pressure_far (watch, info.tcpi_rtt);
	}

	*closed = false;

	#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)
	if (known && (size >= (offsetof (struct tcp_info, tcpi_snd_wnd) + sizeof (info.tcpi_snd_wnd)))) {
		*closed = (info.tcpi_snd_wnd < info.tcpi_snd_mss);
	}
	#endif

	return known;

}

bool http_pressure_acked (const int sock_fd, u64 *acked, bool *closed) {

	return http_pressure_watch_acked (NULL, sock_fd, acked, closed);

}

// before each part of a wait of the thread for its socket: true ends it
static bool http_pressure_tick (SocketWaitWatch *base, const int sock_fd) {

	HttpPressureWatch *watch = (HttpPressureWatch *) base;

	u64 acked = 0;
	bool closed = false;

	const bool starts = http_pressure_wait_starts (watch);

	if (starts) {
		http_pressure_wait_resumes (watch);

		if (!watch->started) {
			const bool measured = http_pressure_watch_acked (watch, sock_fd, &acked, &closed);

			http_pressure_starts (watch, measured, acked);
			if (measured) {
				http_pressure_earns_first (watch, sock_fd, acked, base->written, base->kept);
			}

			return false;
		}

		http_pressure_wait_returns (watch);
	}

	// one that was told looks at itself again with what its client took until now
	const bool told = __atomic_load_n (&watch->ends, __ATOMIC_RELAXED);

	if (!told && starts && http_pressure_looked_lately (watch)) return false;

	const bool measured = watch->measured && http_pressure_watch_acked (watch, sock_fd, &acked, &closed)
		&& (acked >= watch->first);

	const u64 confirmed = measured ? (acked - watch->first) : 0;

	if (measured) {
		http_pressure_earns (watch, sock_fd, acked, base->written, base->kept);
	}

	return told ? http_pressure_review (watch, measured, confirmed, closed)
		: http_pressure_part (watch, measured, confirmed, closed);

}

// the wait of the thread ended: it sends again, or its response failed
static void http_pressure_leave (SocketWaitWatch *base) {

	HttpPressureWatch *watch = (HttpPressureWatch *) base;

	// only its thread adds it and removes it
	watch->returns = watch->listed;

	if (watch->listed) {
		(void) pthread_mutex_lock (&http_pressure_mutex);
		http_pressure_list_remove (watch);
		(void) pthread_mutex_unlock (&http_pressure_mutex);
	}

	// when it was looked at and what was seen stay for its next wait
	watch->wait_started = 0;

	// any wait of the thread, also the one for the socket that another thread writes
	http_pressure_waited_until = http_pressure_now ();

}

#pragma endregion

#pragma region watch

// the pool whose thread sends the responses of a request: the one of its endpoint with event loops, the one of its
// cerver without them
static Thpool *http_pressure_pool (const HttpReceive *http_receive) {

	// the receive of a stream of HTTP/2 has no connection of its own: its job runs in the pool that its loop chose
	// for it, the one of its endpoint. Without event loops it has none, and it is the one of the cerver
	const struct HttpPool *of_stream = http_receive->http2 ? http_receive->http2->pool : NULL;
	if (of_stream && of_stream->thpool) return of_stream->thpool;

	const HttpConnection *connection = http_receive->connection;
	if (connection && connection->pool && connection->pool->thpool) return connection->pool->thpool;

	const Cerver *cerver = http_receive->cr ? http_receive->cr->cerver : NULL;

	return cerver ? cerver->thpool : NULL;

}

// what does not change in the waits of a response
// returns false for a response without a pool or without an HTTP cerver, that is not watched
static bool http_pressure_set (HttpPressureWatch *watch, const HttpReceive *http_receive, const u64 began) {

	Thpool *thpool = http_receive ? http_pressure_pool (http_receive) : NULL;
	if (!thpool || !http_receive->http_cerver) return false;

	// a thread of the application, or of another pool, that sends a response that was deferred is not one that the
	// pool of its connection gets back: its wait is not counted with the ones of that pool, and it is never ended
	if (!thpool_is_of_thread (thpool)) return false;

	watch->owner = http_receive;
	watch->request_started = http_receive->start_time;
	watch->http_cerver = http_receive->http_cerver;
	watch->thpool = thpool;

	watch->judged = false;

	watch->began = began;
	watch->started = 0;
	watch->wait_started = 0;
	watch->looked = 0;
	watch->patience = 0;
	__atomic_store_n (&watch->far, 0, __ATOMIC_RELAXED);
	watch->far_known = false;
	watch->busy = false;
	watch->returns = false;
	__atomic_store_n (&watch->ends, false, __ATOMIC_RELAXED);
	watch->own = false;
	watch->counted = 0;
	watch->total = 0;
	watch->left = 0;

	watch->measured = false;
	watch->first = 0;
	watch->confirmed = 0;

	watch->window_started = 0;
	watch->window_first = 0;
	watch->previous_confirmed = 0;
	watch->previous_time = 0;
	watch->has_previous = false;

	watch->room = false;
	watch->settled = false;
	watch->discount = 0;
	watch->rated = 0;

	watch->paid = 0;
	watch->unpaid = 0;
	watch->paid_looked = 0;
	watch->taken_last = 0;
	watch->shares = 1;

	watch->http2 = http_receive->http2 ? http_receive->http2->connection : NULL;
	watch->delivered_all = 0;
	watch->here = 0;
	watch->lent = 0;

	watch->places = NULL;

	return true;

}

// before each part of a wait of the thread for its socket, also the first one of its response: true ends it
static bool http_pressure_socket_tick (SocketWaitWatch *base, const int sock_fd) {

	HttpPressureWatch *watch = (HttpPressureWatch *) base;

	if (!watch->ready) {
		// its deadline is the one of this wait, so its response is still the one that the thread sends
		if (watch->owner) watch->ready = http_pressure_set (watch, watch->owner, watch->began);

		// a thread that is not of the pool of the response waits as one that nobody watches
		if (!watch->ready) {
			watch->owner = NULL;
			watch->base.deadline = NULL;
			return false;
		}
	}

	return http_pressure_tick (base, sock_fd);

}

// when a response started, in milliseconds: its deadline was just set, that long after it
static u64 http_pressure_began (const struct timespec *deadline, const u32 timeout) {

	return ((u64) deadline->tv_sec * HTTP_PRESSURE_MILLISECONDS_PER_SECOND)
		+ ((u64) deadline->tv_nsec / HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND) - timeout;

}

void http_pressure_watch (
	const HttpReceive *http_receive, const struct timespec *deadline, const u32 timeout, const bool starts
) {

	HttpPressureWatch *watch = &http_pressure_watch_of_thread;

	const u64 due = __atomic_load_n (&http_pressure_log_due, __ATOMIC_RELAXED);
	if (due && (http_pressure_now () >= due)) http_pressure_log ();

	// the same response goes on: what its client took so far counts
	if (!starts && deadline && http_pressure_watches (watch, http_receive) && (watch->base.deadline == deadline)) {
		socket_wait_watch_set (&watch->base);
		return;
	}

	// the waits of the response before are not the ones of this one, and it did not end as that one did
	http_pressure_stream_of_thread.owner = NULL;
	http_pressure_cut_of_thread = NULL;

	// a watch is never in the list between two waits
	watch->owner = NULL;
	watch->ready = false;

	if (
		!deadline || !http_receive || !http_receive->cr || !http_receive->cr->connection
		|| !http_receive->cr->connection->socket
	) {
		socket_wait_watch_set (NULL);
		return;
	}

	// what the other waits of the thread ask of a response that did not wait for its socket yet
	watch->owner = http_receive;
	watch->request_started = http_receive->start_time;
	watch->began = starts ? http_pressure_began (deadline, timeout) : http_pressure_now ();
	watch->started = 0;

	watch->base.deadline = deadline;
	watch->base.tick = http_pressure_socket_tick;
	watch->base.leave = http_pressure_leave;
	watch->base.written = 0;
	watch->base.kept = 0;

	socket_wait_watch_set (&watch->base);

}

bool http_pressure_stream_wait (
	const HttpReceive *http_receive, const bool own, const bool closed, const u64 sent, const u64 kept,
	const HttpPressurePlaces *places
) {

	HttpPressureWatch *watch = &http_pressure_stream_of_thread;

	if (!http_receive) return false;

	if (!http_pressure_watches (watch, http_receive)) {
		if (!http_pressure_set (watch, http_receive, http_pressure_now ())) {
			watch->owner = NULL;
			return false;
		}

		watch->own = own;

		// its response started when its sends did, not in its first wait for something that is not its socket
		const HttpPressureWatch *sends = &http_pressure_watch_of_thread;
		if (http_pressure_watches (sends, http_receive)) watch->began = sends->began;
	}

	// with its window open, what the client takes of its whole connection: a stream that waits for its turn behind
	// the other ones of a client that reads them is not one of a client that does not read
	const bool has_socket = http_receive->cr && http_receive->cr->connection && http_receive->cr->connection->socket;
	const int sock_fd = has_socket ? http_receive->cr->connection->socket->sock_fd : -1;

	// what the kernel of the client confirmed is also what closes the count of before, when the window of the
	// stream just closed
	u64 acked = 0;
	bool full = false;
	const bool confirmed = (!own || !watch->own) && http_pressure_watch_acked (watch, sock_fd, &acked, &full);

	const u64 taken = own ? sent : acked;
	const bool known = own || confirmed;

	watch->places = places;

	const bool starts = http_pressure_wait_starts (watch);

	if (starts) http_pressure_wait_resumes (watch);

	if (!watch->started) {
		http_pressure_starts (watch, known, taken);
		watch->left = sent;

		// what its client took of the stream before its first wait pays too: with its window it can be all of it
		u64 before = acked;
		if (confirmed || http_pressure_watch_acked (watch, sock_fd, &before, &full)) {
			http_pressure_earns_first (watch, sock_fd, before, sent, kept);
		}

		return false;
	}

	// what is counted changed: what its client took so far stays, with its times, and the rest is counted from
	// here. A client that changes it again and again does not start its response again. Only its thread reads these
	if (watch->own != own) {
		// the count of before ends here with its own measure, that no look had since what left last: of its
		// whole connection, it is what left the stream at least
		const u64 before = watch->own ? sent : acked;
		if (watch->measured && (watch->own || confirmed) && (before >= watch->first)) {
			u64 since = before - watch->first;
			if (!watch->own && (sent >= watch->left) && ((sent - watch->left) > since)) since = sent - watch->left;

			watch->total = watch->counted + since;
		}

		watch->own = own;

		watch->counted = watch->total;
		watch->measured = known;
		watch->first = taken;
		watch->left = sent;
	}

	if (starts) http_pressure_wait_returns (watch);

	// one that was told looks at itself again with what its client took until now
	const bool told = __atomic_load_n (&watch->ends, __ATOMIC_RELAXED);

	if (!told && starts && http_pressure_looked_lately (watch)) return false;

	// one that waits for its own window asks for its connection too: for its distance, and for what it took
	u64 of_connection = acked;
	bool of_connection_full = false;
	if (confirmed || http_pressure_watch_acked (watch, sock_fd, &of_connection, &of_connection_full)) {
		http_pressure_earns (watch, sock_fd, of_connection, sent, kept);
	}

	const bool measured = watch->measured && known && (taken >= watch->first);

	if (measured) watch->total = watch->counted + (taken - watch->first);

	if (told) return http_pressure_review (watch, measured, measured ? watch->total : 0, closed || full);

	// no room in the windows of HTTP/2, or in the socket of a client that opens them and does not read: what was
	// counted until a moment after the first wait can be the window that every stream starts with, that its
	// client gave without reading, as what a kernel takes by itself
	return http_pressure_part (watch, measured, measured ? watch->total : 0, closed || full);

}

void http_pressure_stream_leave (void) {

	HttpPressureWatch *watch = &http_pressure_stream_of_thread;

	if (watch->owner) http_pressure_leave (&watch->base);

}

bool http_pressure_was_cut (const HttpReceive *http_receive) {

	return http_receive && http_pressure_is_of_request (
		http_pressure_cut_of_thread, http_pressure_cut_request_started, http_receive, http_receive->start_time
	);

}

// the thread of another pool, or of the application, is not one that the pool of the request gets back
bool http_pressure_needs_thread (const HttpReceive *http_receive) {

	Thpool *thpool = http_receive ? http_pressure_pool (http_receive) : NULL;

	return thpool && thpool_is_of_thread (thpool) && thpool_get_queued_waiting (
		thpool, HTTP_PRESSURE_RETURNED, HTTP_PRESSURE_RETURNED_EACH, HTTP_PRESSURE_RETURNED_MOST
	);

}

void http_pressure_blocked (const HttpReceive *http_receive, const bool blocked) {

	HttpPressureWatch *watch = &http_pressure_blocked_of_thread;

	if (blocked) {
		// what its handler took before this wait is not of its client, the wait itself is
		http_pressure_pause_ends (http_receive, http_pressure_now ());

		if (http_pressure_set (watch, http_receive, http_pressure_now ())) {
			(void) pthread_mutex_lock (&http_pressure_mutex);

			watch->started = http_pressure_now ();
			http_pressure_list_add (watch);

			(void) pthread_mutex_unlock (&http_pressure_mutex);
		}
	}

	else http_pressure_leave (&watch->base);

}

#pragma endregion
