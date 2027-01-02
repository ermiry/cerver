#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include <netinet/in.h>
#include <linux/tcp.h>
#include <linux/version.h>
#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/connection/connection.h"
#include "cerver/network/internal.h"
#include "cerver/threads/thpool.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/limits.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/core/types.h"

#include "cerver/utils/log.h"

#define HTTP_PRESSURE_MILLISECONDS_PER_SECOND		1000
#define HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND	1000000
#define HTTP_PRESSURE_MICROSECONDS_PER_MILLISECOND	1000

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

// what a thread of a pool keeps of the response that it sends, to be compared with the ones of the other threads while
// it waits for its client. The others read it only while it is in the list, with the mutex: nothing of a connection is
// kept
typedef struct HttpPressureWatch {

	// the next one of the ones that wait, of every pool
	struct HttpPressureWatch *next;
	bool listed;

	HttpPressureResponse response;

	// what its client took is known, so it can be the one that ends
	bool judged;

	// when its first wait started, in milliseconds
	u64 started;

	// the last time that it was looked at: a client that reads a little wakes up its thread again and again
	u64 looked;

	// a response that went on for a while before its first wait had a client that took it: that long, and no more than two
	// windows, is added to the time before it can end
	u64 patience;

	// two round trips to its client and a part more, when its connection was measured the first time: what it takes is not
	// known before it. Atomic, its thread writes it also while it is in the list
	u64 far;
	bool far_known;

	// requests waited for a thread in its last look
	bool busy;

	// it was with the ones that wait when its last wait ended: its next one goes back with them as it starts
	bool returns;

	// another thread of its pool found it the worst one: its own thread looks at it again, with what its client took until
	// then, and ends it if it still has to. Written with the mutex and read without it, atomic
	bool ends;

	// its client closed the window of its stream, so what it takes is counted for the stream and not for its connection
	bool own;

	// what its client had taken when what is counted last changed, that is added to what it takes since then, all that it
	// took so far, and what had left the stream then
	u64 counted;
	u64 total;
	u64 left;

	// what its client had taken when it is counted from, and what it took since then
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

	// its client had room until the response settled, so what it did not take can be on its way: a network that is slow, or
	// that sends it again, is not a client that does not read. It is never asked again after that
	bool room;

	// what the buffers of its client took by themselves when the response started is not what it reads: one that has
	// no room a moment after the first wait is counted from there, once. What it had taken then, and when its speed is
	// counted from
	bool settled;
	u64 discount;
	u64 rated;

	// what its client took of its response pays for the time that it is silent after it: until when, the bytes that did not
	// pay yet, when it was looked at last, and what was known to be taken then
	u64 paid;
	u64 unpaid;
	u64 paid_looked;
	u64 taken_last;
	// what the client had not confirmed in the first look of the responses before this one, that does not pay for it
	u64 behind;

	// the responses of its connection that waited then, that share what the silence costs
	u64 shares;

	// of a stream: what arrived of all the ones of its connection and what did not yet, as it was looked at, only of its
	// thread; and until when they paid, when that time is also the one of this response, with the mutex
	u64 carrier_arrived;
	u64 carrier_here;
	u64 carrier_left_paid;
	u64 lent;

} HttpPressureWatch;

// a response that ended, or that was told to look at itself, to count the ones of a pool a moment ago: whose it is only
// tells one from another, it is never used
typedef struct HttpPressureMark {

	const Thpool *thpool;
	u64 when;
	const void *who;

} HttpPressureMark;

typedef struct HttpPressureMarks {

	HttpPressureMark marks[HTTP_PRESSURE_RECENT];
	unsigned int next;

} HttpPressureMarks;

static pthread_mutex_t http_pressure_mutex = PTHREAD_MUTEX_INITIALIZER;

// the threads that wait for their clients now, of every pool of the process
static HttpPressureWatch *http_pressure_waiting = NULL;

static HttpPressureMarks http_pressure_ended;
static HttpPressureMarks http_pressure_told;

static __thread HttpPressureWatch http_pressure_of_thread;

// when the last wait of the thread ended, 0 before the first one
static __thread u64 http_pressure_waited_until = 0;

// all of the response of the thread left the cerver after that wait, and the handler wrote more later
static __thread bool http_pressure_is_drained = false;

u64 http_pressure_least (const HttpCerver *http_cerver, const u64 milliseconds) {

	const u64 min_rate = cerver_http_get_send_pressure_min_rate (http_cerver);

	return (!milliseconds || (min_rate <= (UINT64_MAX / milliseconds))) ?
		((min_rate * milliseconds) / HTTP_PRESSURE_MILLISECONDS_PER_SECOND) : UINT64_MAX;

}

// a request is in the queue for an instant also when a thread is free
bool http_pressure_needs_thread (Thpool *thpool) {

	return thpool && (thpool_get_queued (thpool) > 0) && (thpool_get_num_threads_working (thpool) >= thpool->n_threads);

}

u64 http_pressure_now (void) {

	struct timespec now = CERVER_ZERO_INITIALIZER;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * HTTP_PRESSURE_MILLISECONDS_PER_SECOND)
		+ ((u64) now.tv_nsec / HTTP_PRESSURE_NANOSECONDS_PER_MILLISECOND);

}

// with the mutex
static void http_pressure_mark (HttpPressureMarks *marks, const HttpPressureWatch *watch, const u64 now) {

	HttpPressureMark *mark = &marks->marks[marks->next];
	mark->thpool = watch->response.thpool;
	mark->when = now;
	mark->who = watch;

	marks->next = (marks->next + 1) % HTTP_PRESSURE_RECENT;

}

static unsigned int http_pressure_marks_count (
	const HttpPressureMarks *marks, const Thpool *thpool, const u64 now, const u64 time
) {

	unsigned int count = 0;
	for (unsigned int idx = 0; idx < HTTP_PRESSURE_RECENT; idx++) {
		const HttpPressureMark *mark = &marks->marks[idx];

		if ((mark->thpool == thpool) && mark->when && (now >= mark->when) && ((now - mark->when) < time)) count += 1;
	}

	return count;

}

#pragma endregion

#pragma region rate

// the bytes that the peer of a socket confirmed so far, and whether it says now that it has no room for a segment
// more. The ones that the socket took are not the same, as it takes the next ones only when it has much room, long
// after its client read them. A kernel that does not tell the window is as one whose client always has room
bool http_pressure_acked (const int sock_fd, u64 *acked, bool *full, u64 *round_trip) {

	struct tcp_info info;
	(void) memset (&info, 0, sizeof (struct tcp_info));
	socklen_t size = sizeof (struct tcp_info);

	const bool known = !getsockopt (sock_fd, IPPROTO_TCP, TCP_INFO, &info, &size)
		&& (size >= (offsetof (struct tcp_info, tcpi_bytes_acked) + sizeof (info.tcpi_bytes_acked)));

	if (known) {
		*acked = (u64) info.tcpi_bytes_acked;
		*round_trip = (u64) info.tcpi_rtt;
	}

	#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)
	if (known && (size >= (offsetof (struct tcp_info, tcpi_snd_wnd) + sizeof (info.tcpi_snd_wnd)))) {
		*full = (info.tcpi_snd_wnd < info.tcpi_snd_mss);
	}
	#endif

	return known;

}

// the distance of a client, once: a measure of later is one that it can make longer. A connection without any has the
// longest one until then
static void http_pressure_far (HttpPressureWatch *watch, const u64 round_trip) {

	if (!watch->far_known) {
		u64 far = ((round_trip * 2) / HTTP_PRESSURE_MICROSECONDS_PER_MILLISECOND) + HTTP_PRESSURE_PART;
		if (!round_trip || (far > HTTP_PRESSURE_FAR_MOST)) far = HTTP_PRESSURE_FAR_MOST;

		__atomic_store_n (&watch->far, far, __ATOMIC_RELAXED);
		watch->far_known = (round_trip > 0);
	}

}

// the bytes that a client took of its whole connection so far
static bool http_pressure_taken (HttpPressureWatch *watch, u64 *taken, bool *full) {

	const HttpPressureResponse *response = &watch->response;

	bool known = true;
	u64 round_trip = 0;

	if (response->sock_fd < 0) {
		*taken = (u64) __atomic_load_n (response->taken, __ATOMIC_SEQ_CST);
		round_trip = __atomic_load_n (response->round_trip, __ATOMIC_RELAXED);
	}

	else known = http_pressure_acked (response->sock_fd, taken, full, &round_trip);

	if (known) http_pressure_far (watch, round_trip);

	return known;

}

// what left a connection and its client did not confirm yet
// returns false when it is not known
static bool http_pressure_here (const HttpPressureResponse *response, u64 *here) {

	// what goes from the first one to the second one meanwhile is counted twice, never missed
	const u64 kept = response->carrier_queued ? (u64) __atomic_load_n (response->carrier_queued, __ATOMIC_SEQ_CST) : 0;
	const int queued = socket_get_queued (response->sock_fd);

	*here = kept + ((queued > 0) ? (u64) queued : 0);

	return (queued >= 0);

}

// what arrived of a stream when some bytes of its connection did. Of what left it until one of its places, no more waits
// than what its connection sent until then and did not arrive: each place tells it without what is behind it, and never
// more than what arrived
static u64 http_pressure_places_arrived (const HttpPressurePlaces *places, const u64 arrived) {

	u64 most = 0;
	for (unsigned int idx = 0; idx < HTTP_PRESSURE_PLACES; idx++) {
		const u64 left = __atomic_load_n (&places->own[idx], __ATOMIC_ACQUIRE);
		const u64 all = __atomic_load_n (&places->all[idx], __ATOMIC_RELAXED);

		const u64 waits = (all > arrived) ? (all - arrived) : 0;
		const u64 own = (left > waits) ? (left - waits) : 0;

		if (own > most) most = own;
	}

	return most;

}

// what arrived of a stream, and of all the ones of its connection
static bool http_pressure_carrier_arrived (HttpPressureWatch *watch, u64 *own) {

	const HttpPressureResponse *response = &watch->response;
	HttpPressureCarrier *carrier = response->carrier;

	// before what waits: what leaves meanwhile makes it less, never more
	watch->carrier_left_paid = __atomic_load_n (&carrier->left_paid, __ATOMIC_ACQUIRE);

	bool known = true;

	if (response->arrived) {
		*own = __atomic_load_n (response->arrived, __ATOMIC_RELAXED);
		watch->carrier_arrived = __atomic_load_n (&carrier->arrived, __ATOMIC_RELAXED);
		watch->carrier_here = __atomic_load_n (&carrier->here, __ATOMIC_RELAXED);
	}

	else {
		const u64 left = __atomic_load_n (&carrier->left, __ATOMIC_SEQ_CST);

		u64 here = 0;
		known = http_pressure_here (response, &here);
		if (known) {
			watch->carrier_here = here;
			watch->carrier_arrived = (left > here) ? (left - here) : 0;

			const HttpPressurePlaces *places = __atomic_load_n (response->places, __ATOMIC_ACQUIRE);
			*own = places ? http_pressure_places_arrived (places, watch->carrier_arrived) : 0;
		}
	}

	return known;

}

// what the client of a response took since it was looked at last, to pay for its silence. In the first look, also what it
// took of the response before it waited, that can be all that it took: what it confirmed before it in the same connection
// does not pay
static void http_pressure_earns (HttpPressureWatch *watch, const u64 acked, const bool first) {

	const HttpPressureResponse *response = &watch->response;

	u64 arrived = acked;
	const bool known = response->carrier ? http_pressure_carrier_arrived (watch, &arrived) : true;

	if (first && !response->carrier) {
		const size_t all = __atomic_load_n (response->sent, __ATOMIC_SEQ_CST);
		const u64 sent = (all > response->before) ? (u64) (all - response->before) : 0;

		u64 here = 0;
		if (http_pressure_here (response, &here)) {
			if (sent > here) watch->unpaid = sent - here;

			else watch->behind = here - sent;
		}

		if (all < response->before) watch->behind += response->before - all;

		watch->taken_last = acked;
	}

	else if (known && (arrived > watch->taken_last)) {
		const u64 taken = arrived - watch->taken_last;
		const u64 behind = (taken < watch->behind) ? taken : watch->behind;

		watch->unpaid += taken - behind;
		watch->behind -= behind;
		watch->taken_last = arrived;
	}

}

// what is counted changes: what its client took so far stays, with its times, and the rest is counted from here. The
// count of before ends with its own measure; of its whole connection, it is what left the stream at least
static void http_pressure_own_change (HttpPressureWatch *watch, const bool known, const u64 taken, const u64 left) {

	const u64 before = watch->own ? left : taken;

	if (watch->measured && (watch->own || known) && (before >= watch->first)) {
		u64 since = before - watch->first;
		if (!watch->own && (left >= watch->left) && ((left - watch->left) > since)) since = left - watch->left;

		watch->total = watch->counted + since;
	}

	watch->own = !watch->own;

	watch->counted = watch->total;
	watch->measured = watch->own || known;
	watch->first = watch->own ? left : taken;
	watch->left = left;

}

// what the client of a response took since its first wait, and whether it has no room for more
// returns false when it is not known
static bool http_pressure_measure (HttpPressureWatch *watch, u64 *confirmed, bool *closed) {

	const HttpPressureResponse *response = &watch->response;

	const unsigned int window = response->stream_window ?
		__atomic_load_n (response->stream_window, __ATOMIC_SEQ_CST) : (unsigned int) HTTP_PRESSURE_WINDOW_OPEN;
	const bool own = (window == HTTP_PRESSURE_WINDOW_STREAM);

	const u64 left = response->stream_taken ? (u64) __atomic_load_n (response->stream_taken, __ATOMIC_SEQ_CST) : 0;

	u64 taken = 0;
	bool full = false;
	// one that waits for its own window asks for its connection too: for its distance, and for what it took
	bool known = http_pressure_taken (watch, &taken, &full);
	if (known) http_pressure_earns (watch, taken, false);

	if (watch->own != own) http_pressure_own_change (watch, known, taken, left);

	if (own) {
		taken = left;
		known = true;
	}

	const bool measured = watch->measured && known && (taken >= watch->first);
	if (measured) watch->total = watch->counted + (taken - watch->first);

	*confirmed = watch->total;
	*closed = full || (window != HTTP_PRESSURE_WINDOW_OPEN);

	return measured;

}

static u64 http_pressure_paid_time (const HttpCerver *http_cerver, const u64 bytes) {

	const u64 min_rate = cerver_http_get_send_pressure_min_rate (http_cerver);
	const u64 times = (min_rate < (UINT64_MAX / HTTP_PRESSURE_PAID_TIMES)) ? (min_rate * HTTP_PRESSURE_PAID_TIMES) : UINT64_MAX;

	return (bytes * HTTP_PRESSURE_MILLISECONDS_PER_SECOND) / ((times > HTTP_PRESSURE_PAID_RATE) ? times : HTTP_PRESSURE_PAID_RATE);

}

// until when some bytes pay, after what was paid before and from the moment that they were taken in
static u64 http_pressure_paid_until (
	const HttpCerver *http_cerver, const u64 bytes, const u64 paid, const u64 since, const u64 now
) {

	if (!bytes) return paid;

	const u64 until = ((paid > since) ? paid : since) + http_pressure_paid_time (http_cerver, bytes);

	return (until < (now + HTTP_PRESSURE_PAID_MOST)) ? until : (now + HTTP_PRESSURE_PAID_MOST);

}

// what leaves the streams of a connection pays from the moment that it leaves, also when no thread waits: a response that
// waits later has what is left of that time, and what left long ago paid for a time that passed
void http_pressure_sent (
	const HttpCerver *http_cerver, HttpPressureCarrier *carrier, HttpPressurePlaces *places, const u64 own, const u64 bytes
) {

	const u64 left = __atomic_add_fetch (&carrier->left, bytes, __ATOMIC_SEQ_CST);

	if (places) {
		// the last place moves with the stream until it is far enough from the one before it
		const unsigned int before = (places->last + HTTP_PRESSURE_PLACES - 1) % HTTP_PRESSURE_PLACES;
		if ((places->own[places->last] - places->own[before]) >= HTTP_PRESSURE_PLACES_EACH) {
			places->last = (places->last + 1) % HTTP_PRESSURE_PLACES;
		}

		__atomic_store_n (&places->all[places->last], left, __ATOMIC_RELAXED);
		__atomic_store_n (&places->own[places->last], own, __ATOMIC_RELEASE);
	}

	if ((left - carrier->timed) >= HTTP_PRESSURE_SENT_LEAST) {
		const u64 now = http_pressure_now ();

		__atomic_store_n (
			&carrier->left_paid,
			http_pressure_paid_until (http_cerver, left - carrier->timed, carrier->left_paid, now, now), __ATOMIC_RELAXED
		);

		carrier->timed = left;
	}

}

// with the mutex: what a client took of all the responses of a connection pays once, whichever of them is looked at. It
// pays from the look before, when one of them waited then. When none did, its time is the one that ran since each byte
// left, without what was not confirmed yet
static void http_pressure_pays_carrier (HttpPressureWatch *watch, const u64 now) {

	const HttpCerver *http_cerver = watch->response.http_cerver;
	HttpPressureCarrier *carrier = watch->response.carrier;

	u64 bytes = 0;
	if (watch->carrier_arrived > carrier->taken) {
		bytes = watch->carrier_arrived - carrier->taken;
		carrier->taken = watch->carrier_arrived;
	}

	if ((now - carrier->looked) <= HTTP_PRESSURE_FOLLOWS) {
		carrier->paid = http_pressure_paid_until (http_cerver, bytes, carrier->paid, carrier->looked, now);
	}

	else {
		const u64 paid = watch->carrier_left_paid;
		const u64 waits = http_pressure_paid_time (http_cerver, watch->carrier_here);

		if ((paid > waits) && ((paid - waits) > carrier->paid)) carrier->paid = paid - waits;
	}

	carrier->looked = now;

}

// with the mutex: the responses of a connection that wait, with this one. A client that takes several of them at once
// takes each one that much slower, and all of them pay together what one would. The price of each one is never under the
// least speed of its cerver
static u64 http_pressure_shares (const HttpPressureWatch *watch) {

	const HttpPressureCarrier *carrier = watch->response.carrier;

	u64 shares = 1;
	for (
		const HttpPressureWatch *other = http_pressure_waiting;
		other && carrier && (shares < HTTP_PRESSURE_PAID_TIMES); other = other->next
	) {
		if ((other != watch) && (other->response.carrier == carrier)) shares += 1;
	}

	return shares;

}

// with the mutex: what a client took pays for its silence once, after what it paid before. One that uses what it takes at
// an even speed can say it in few and large steps, as the ones that give back half of a large window each time: between
// two of them it looks as one that stopped. It pays from the look before, when it was not taken yet: one that takes a
// little again and again is always behind, and is judged as soon as one that takes nothing
static void http_pressure_pays (HttpPressureWatch *watch, const u64 now) {

	// what is left of its time is worth more or less when the ones that share its cost change, never more than the most
	const u64 shares = http_pressure_shares (watch);
	if (watch->paid > now) {
		const u64 left = ((watch->paid - now) * shares) / watch->shares;
		watch->paid = now + ((left < HTTP_PRESSURE_PAID_MOST) ? left : HTTP_PRESSURE_PAID_MOST);
	}

	watch->shares = shares;

	watch->paid = http_pressure_paid_until (
		watch->response.http_cerver, watch->unpaid * shares, watch->paid, watch->paid_looked ? watch->paid_looked : now, now
	);

	watch->unpaid = 0;
	watch->paid_looked = now;

	// a stream with its window open waits for what its client does with the whole connection: the other responses can have
	// taken all of its window. One whose own window is closed only has the time of what it took
	if (watch->response.carrier) {
		http_pressure_pays_carrier (watch, now);

		watch->lent = watch->own ? 0 : watch->response.carrier->paid;
	}

}

// with the mutex: a client without room a moment after its first wait was given what was counted so far without
// reading it, by its kernel or by the window that its stream started with: what it takes is counted from here
// returns true when it is
static bool http_pressure_settles (
	HttpPressureWatch *watch, const u64 now, const u64 confirmed, const bool closed
) {

	bool settles = false;

	const u64 far = __atomic_load_n (&watch->far, __ATOMIC_RELAXED);
	const u64 time = (far > HTTP_PRESSURE_SETTLE) ? far : HTTP_PRESSURE_SETTLE;

	if (!watch->settled) watch->room = !closed;

	if (!watch->settled && (now >= watch->started) && ((now - watch->started) >= time)) {
		watch->settled = true;

		// all of it can be from before the first wait, by its kernel or with the window of its stream: nothing was counted
		// then. Only a stream that was given nothing is counted as it was, as its window started closed
		settles = closed && (confirmed || !watch->own || watch->left);
	}

	if (settles) {
		watch->discount = confirmed;
		watch->rated = now;

		watch->confirmed = 0;

		watch->window_started = now;
		watch->window_first = 0;
		watch->previous_confirmed = 0;
		watch->previous_time = 0;
		watch->has_previous = false;
	}

	return settles;

}

// with the mutex: what the client of a response took so far
static void http_pressure_count (
	HttpPressureWatch *watch, const u64 now, const u64 confirmed, const bool closed
) {

	http_pressure_pays (watch, now);

	if (http_pressure_settles (watch, now, confirmed, closed)) return;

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

// with the mutex: the bytes per second that the client of a response takes, the least of what it did since it is
// counted and of what it did lately. The first one is not moved by a client that takes a few bytes once in a while to
// look alive, the second one by a client that was fast and stopped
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

// with the mutex: a response that can be the one that ends. One that is counted again from after its first wait is
// watched for as long as a window: a client that reads less than its buffer holds in that time shows nothing until it
// has room again
static bool http_pressure_is_judged (const HttpPressureWatch *watch, const u64 now, const u64 grace) {

	const bool observed = (watch->rated == watch->started)
		|| ((now >= watch->rated) && ((now - watch->rated) >= HTTP_PRESSURE_OBSERVED));

	// the time of its distance is not one more: a response that went on for a while has its patience already. One that had
	// room has the most of them: its first round trip was measured before its network had anything to take
	const u64 patient = grace + watch->patience;
	const u64 far = watch->room ? HTTP_PRESSURE_FAR_MOST : __atomic_load_n (&watch->far, __ATOMIC_RELAXED);
	const u64 least = (far > patient) ? far : patient;

	return watch->judged && observed && (now >= watch->started) && ((now - watch->started) >= least)
		&& (now >= watch->paid) && (now >= watch->lent);

}

// with the mutex: the only response of a pool that can end now, the one whose client takes the least, when that is
// less than the minimum of its cerver, and the one that waited the longest among the ones that are as slow. A client
// that takes more than that keeps its thread, however many requests wait: a pool with more of them than threads serves
// them in turns
static HttpPressureWatch *http_pressure_worst (const HttpPressureWatch *watch, const u64 now, const u64 grace) {

	HttpPressureWatch *slowest = NULL;
	u64 slowest_rate = 0;

	for (HttpPressureWatch *other = http_pressure_waiting; other; other = other->next) {
		// one that was already told is not the next one
		if (
			(other->response.thpool == watch->response.thpool) && !__atomic_load_n (&other->ends, __ATOMIC_RELAXED)
			&& http_pressure_is_judged (other, now, grace)
		) {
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

// with the mutex: a response answers what it was told
static void http_pressure_untold (HttpPressureWatch *watch) {

	if (__atomic_load_n (&watch->ends, __ATOMIC_RELAXED)) {
		for (unsigned int idx = 0; idx < HTTP_PRESSURE_RECENT; idx++) {
			if (http_pressure_told.marks[idx].who == watch) http_pressure_told.marks[idx].when = 0;
		}

		__atomic_store_n (&watch->ends, false, __ATOMIC_RELAXED);
	}

}

// with the mutex: a response that ends is counted
static void http_pressure_cut (HttpPressureWatch *watch, const u64 now) {

	HttpPressure *pressure = &watch->response.http_cerver->pressure;

	http_pressure_list_remove (watch);

	http_pressure_mark (&http_pressure_ended, watch, now);

	(void) __atomic_add_fetch (&pressure->cuts, 1, __ATOMIC_RELAXED);
	(void) __atomic_add_fetch (&pressure->unlogged, 1, __ATOMIC_RELAXED);

	(void) memcpy (pressure->pool, watch->response.thpool->name, THPOOL_NAME_SIZE);

}

// with the mutex: all the threads of a pool but one wait, and more requests wait than responses ended a moment ago or
// can be about to: one more ends, the worst one, and the rest are looked at again without it. The one that looks is
// seldom the worst, as a thread looks when its wait starts, right after its client took something: the worst one is
// told
// returns true when it is the one that looks
static bool http_pressure_choose (
	HttpPressureWatch *watch, const u64 now, const u64 grace, const unsigned int waiting_jobs
) {

	const Thpool *thpool = watch->response.thpool;
	const unsigned int most = (thpool->n_threads > 1) ? (thpool->n_threads - 1) : 1;

	const unsigned int ending = http_pressure_marks_count (&http_pressure_ended, thpool, now, HTTP_PRESSURE_PART)
		+ http_pressure_marks_count (&http_pressure_told, thpool, now, HTTP_PRESSURE_FOLLOWS);

	HttpPressureWatch *worst = ((http_pressure_waiting_count (thpool) >= most) && (waiting_jobs > ending)) ?
		http_pressure_worst (watch, now, grace) : NULL;

	if (worst && (worst != watch)) {
		http_pressure_mark (&http_pressure_told, worst, now);

		__atomic_store_n (&worst->ends, true, __ATOMIC_RELAXED);
	}

	return worst == watch;

}

#pragma endregion

#pragma region wait

// with the mutex: what another thread saw was what this response had when it was looked at last. It ends only if a
// request still waits and its client still takes less than the least: it does not have to be the worst one any more
static bool http_pressure_review (
	HttpPressureWatch *watch, const u64 now, const u64 grace, const unsigned int waiting_jobs
) {

	http_pressure_untold (watch);

	return waiting_jobs && http_pressure_is_judged (watch, now, grace)
		&& (http_pressure_rate (watch, now) < cerver_http_get_send_pressure_min_rate (watch->response.http_cerver));

}

// looks at the response of the thread that calls: it waits with the others of its pool from here
// returns true when it has to end
static bool http_pressure_look (HttpPressureWatch *watch, const bool told) {

	const HttpPressureResponse *response = &watch->response;

	u64 confirmed = 0;
	bool closed = false;
	const bool measured = http_pressure_measure (watch, &confirmed, &closed);

	// the mutex of the pool is never taken with the one of the pressure. The event loops only give requests to the pools:
	// an idle connection is not one that waits
	const unsigned int waiting_jobs = thpool_get_queued (response->thpool);

	// a pool with more jobs waiting than it can take soon judges its clients sooner
	const u64 grace = (waiting_jobs >= (response->thpool->n_threads * 2)) ? HTTP_PRESSURE_GRACE_HEAVY : HTTP_PRESSURE_GRACE;

	const bool relieves = cerver_http_get_send_pressure_relief (response->http_cerver);

	(void) pthread_mutex_lock (&http_pressure_mutex);

	// with the mutex: no response in the list started after it
	const u64 now = http_pressure_now ();

	watch->judged = measured;
	if (measured) http_pressure_count (watch, now, confirmed, closed);

	bool ends = false;

	if (told) ends = http_pressure_review (watch, now, grace, waiting_jobs) && relieves;

	else {
		http_pressure_list_add (watch);

		// a request that waits in one look and is gone in the next one found a thread by itself, and a look that is too old
		// says nothing of what happened since then
		const bool was_busy = watch->busy && ((now - watch->looked) <= HTTP_PRESSURE_FOLLOWS);
		watch->busy = (waiting_jobs > 0);
		watch->looked = now;

		ends = measured && was_busy && waiting_jobs && relieves && http_pressure_choose (watch, now, grace, waiting_jobs);
	}

	if (ends) http_pressure_cut (watch, now);

	(void) pthread_mutex_unlock (&http_pressure_mutex);

	return ends;

}

// the first wait of a response: what its client takes is counted from here
static void http_pressure_starts (HttpPressureWatch *watch, const HttpPressureResponse *response, const u64 now) {

	(void) memset (watch, 0, sizeof (HttpPressureWatch));
	watch->response = *response;

	watch->started = now;
	watch->window_started = now;
	watch->rated = now;
	watch->looked = now;

	const u64 before = (now > response->began) ? (now - response->began) : 0;
	watch->patience = (before < (HTTP_PRESSURE_WINDOW * 2)) ? before : (HTTP_PRESSURE_WINDOW * 2);

	watch->own = response->stream_window
		&& (__atomic_load_n (response->stream_window, __ATOMIC_SEQ_CST) == HTTP_PRESSURE_WINDOW_STREAM);
	watch->left = response->stream_taken ? (u64) __atomic_load_n (response->stream_taken, __ATOMIC_SEQ_CST) : 0;

	bool full = false;
	const bool known = http_pressure_taken (watch, &watch->first, &full);
	watch->measured = watch->own || known;

	watch->shares = 1;
	if (known) http_pressure_earns (watch, watch->first, true);

	if (watch->own) watch->first = watch->left;

}

// the time between two waits of a response, when it is more than a part, is not of its client if nothing was left to
// send in it: its handler took the rest. The response started that much later. A client that had more to take meanwhile
// and did not is as slow as in a wait
static void http_pressure_pause_ends (HttpPressureWatch *watch, const u64 now) {

	const u64 until = http_pressure_waited_until;

	if (http_pressure_is_drained && until && (now > until) && ((now - until) > HTTP_PRESSURE_PART)) {
		const u64 pause = now - until;

		// a watch is never in the list between two waits: nobody else reads it now
		watch->started += pause;
		watch->rated += pause;
		watch->window_started += pause;
		if (watch->paid) watch->paid += pause;
		if (watch->paid_looked) watch->paid_looked += pause;
	}

}

void http_pressure_drained (void) { http_pressure_is_drained = true; }

bool http_pressure_enter (const HttpPressureResponse *response) {

	HttpPressureWatch *watch = &http_pressure_of_thread;

	const u64 now = http_pressure_now ();

	if ((watch->response.owner != response->owner) || (watch->response.began != response->began)) {
		http_pressure_starts (watch, response, now);

		return false;
	}

	http_pressure_pause_ends (watch, now);

	// the waits of a client that wakes up its thread many times in a second are one for the others, that count the threads
	// that wait. A response that was never looked at does not take the mutex
	if (watch->returns && ((now - watch->looked) <= HTTP_PRESSURE_FOLLOWS)) {
		(void) pthread_mutex_lock (&http_pressure_mutex);
		http_pressure_list_add (watch);
		(void) pthread_mutex_unlock (&http_pressure_mutex);
	}

	watch->returns = false;

	return http_pressure_ends ();

}

bool http_pressure_ends (void) {

	HttpPressureWatch *watch = &http_pressure_of_thread;

	const bool told = __atomic_load_n (&watch->ends, __ATOMIC_RELAXED);

	// two looks are never closer than a part, or a request that waited for an instant would seem one that keeps waiting
	const bool looks = told || ((http_pressure_now () - watch->looked) >= HTTP_PRESSURE_PART);

	return looks && http_pressure_look (watch, told);

}

void http_pressure_leave (void) {

	HttpPressureWatch *watch = &http_pressure_of_thread;

	// only its thread adds it and removes it
	watch->returns = watch->listed;

	if (watch->listed) {
		(void) pthread_mutex_lock (&http_pressure_mutex);
		http_pressure_list_remove (watch);
		(void) pthread_mutex_unlock (&http_pressure_mutex);
	}

	http_pressure_waited_until = http_pressure_now ();
	http_pressure_is_drained = false;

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
