#include <stdbool.h>
#include <stddef.h>

#include <pthread.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/events/internal.h"

#include "cerver/http/core/deferred.h"
#include "cerver/http/events.h"
#include "cerver/http/events/internal.h"

// the most messages of a write
#define HTTP_EVENTS_WRITE_PARTS				(1 << 4)

// a client that has to connect again waits this many milliseconds, and up to as many more, so all of them do not come
// back together
#define HTTP_EVENTS_RETRY_MIN				1000
#define HTTP_EVENTS_RETRY_SPREAD			4000

#pragma region flush

static size_t http_events_message_size (const HttpEventStream *stream, const HttpEventMessage *message) {

	return stream->transport->chunked ? message->size : message->length;

}

// the first messages of the queue, without what already left of the first one
// returns how many parts, and their bytes in total
static int http_events_parts (const HttpEventStream *stream, struct iovec *parts, size_t *total) {

	int n_parts = 0;
	*total = 0;

	for (unsigned int idx = 0; (idx < stream->queue.count) && (n_parts < HTTP_EVENTS_WRITE_PARTS); idx++) {
		HttpEventMessage *message = http_event_queue_get (&stream->queue, idx);

		const size_t skip = idx ? 0 : stream->sent;

		parts[n_parts].iov_base = message->bytes + (stream->transport->chunked ? message->first : message->start) + skip;
		parts[n_parts].iov_len = http_events_message_size (stream, message) - skip;

		*total += parts[n_parts].iov_len;
		n_parts += 1;
	}

	return n_parts;

}

static void http_events_written (HttpEventStream *stream, const size_t written) {

	stream->sent += written;

	bool whole = true;
	while (whole && stream->queue.count) {
		const size_t size = http_events_message_size (stream, http_event_queue_get (&stream->queue, 0));

		whole = (stream->sent >= size);
		if (whole) {
			stream->sent -= size;
			http_event_queue_pop (&stream->queue);

			CERVER_STATS_ADD (stream->registry->n_sent, 1);
		}
	}

	// the held events are not over the limit anymore
	if (stream->queue.cost <= stream->registry->max_queue) stream->allowance = 0;

}

// the client took something: it has its whole time again
static void http_events_progress (HttpEventStream *stream) {

	const u64 now = stream->loop->clock ();

	stream->stalled_at = now + stream->send_timeout;
	stream->beat_at = now + stream->registry->heartbeat;

}

// one write; returns true when there is more and the transport still takes
static bool http_events_write (HttpEventStream *stream, bool *failed) {

	struct iovec parts[HTTP_EVENTS_WRITE_PARTS];
	size_t total = 0;
	const int n_parts = http_events_parts (stream, parts, &total);

	// the last chunk is only of HTTP/1.1
	const ssize_t written = total ? stream->transport->write (stream, parts, n_parts) : 0;

	if (written < 0) *failed = true;
	else {
		http_events_written (stream, (size_t) written);
		if (written > 0) http_events_progress (stream);
	}

	return (written > 0) && stream->queue.count;

}

void http_events_flush (HttpEventStream *stream) {

	if (stream->cut || stream->finished) return;

	bool failed = false;

	// what the transport keeps goes first; a slow client also takes it by parts
	ssize_t kept = stream->transport->flush (stream);
	if ((kept >= 0) && ((size_t) kept < stream->kept)) http_events_progress (stream);

	if (!kept && stream->queue.count) {
		while (http_events_write (stream, &failed));

		if (!failed) kept = stream->transport->flush (stream);
	}

	if (failed || (kept < 0)) {
		stream->cut = true;
		if (!stream->reason) stream->reason = HTTP_EVENTS_CLOSE_CLIENT;
	}

	stream->kept = (kept > 0) ? (size_t) kept : 0;

	const bool pending = !stream->cut && (stream->queue.count || (kept > 0));

	// one that waits from now has its time from now
	if (pending && !stream->pending) stream->stalled_at = stream->loop->clock () + stream->send_timeout;
	stream->pending = pending;

	if (!pending) (void) pthread_cond_broadcast (&stream->cond);

}

#pragma endregion

#pragma region complete

static void http_events_complete (void *stream_ptr) {

	HttpEventStream *stream = (HttpEventStream *) stream_ptr;

	http_receive_deferred_complete (stream->http_receive);

	http_event_stream_release (stream);

}

// the job left the queue of its pool: a request that is parked for that pool can take its place
static void http_events_complete_job (void *stream_ptr) {

	const HttpEventStream *stream = (const HttpEventStream *) stream_ptr;

	event_loop_space (stream->loop, stream->lane);

	http_events_complete (stream_ptr);

}

// the request ends in its pool, because what follows it is of the application; a loop that stops ends it, because its
// pools do not take jobs anymore
// returns false when the pool has no place now
static bool http_events_complete_give (HttpEventStream *stream) {

	EventLoop *loop = stream->loop;
	EventDispatcher *dispatcher = loop->lanes[stream->lane].dispatcher;

	bool given = true;

	(void) http_event_stream_reference (stream);

	if (!dispatcher || !dispatcher->submit_work || __atomic_load_n (&loop->stopping, __ATOMIC_ACQUIRE)) {
		http_events_complete (stream);
	}

	else if (dispatcher->submit_work (dispatcher, http_events_complete_job, http_events_complete, stream)) {
		http_event_stream_release (stream);
		given = false;
	}

	return given;

}

static void http_events_timer_set (HttpEventStream *stream, const u64 deadline) {

	EventTimer *timer = &stream->timer;

	// one that expires before its deadline is armed again
	if (!timer->armed || (deadline < timer->deadline)) event_wheel_add (&stream->loop->wheel, timer, deadline);

}

// the stream closed; it is tried again when its pool is full
static void http_events_finish (HttpEventStream *stream) {

	if (!stream->completed) {
		// the timer is not used after its request was given: the loop can end
		event_wheel_remove (&stream->loop->wheel, &stream->timer);

		stream->completed = true;

		if (!http_events_complete_give (stream)) {
			stream->completed = false;
			http_events_timer_set (stream, stream->loop->now + EVENT_WHEEL_TICK);
		}
	}

}

#pragma endregion

#pragma region update

// a number without order for each stream
static u64 http_events_mix (const HttpEventStream *stream) {

	u64 value = (u64) (size_t) stream ^ (stream->loop->clock () << 20);
	value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
	value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;

	return value ^ (value >> 31);

}

void http_events_retry (HttpEventStream *stream) {

	HttpEventMessage *retry = http_event_message_retry (
		HTTP_EVENTS_RETRY_MIN + (unsigned int) (http_events_mix (stream) % HTTP_EVENTS_RETRY_SPREAD)
	);

	// without memory the client connects again in its own time
	if (retry) (void) http_event_queue_add (&stream->queue, retry);
	http_event_message_release (retry);

}

void http_events_loop_init (HttpEventStream *stream) {

	const HttpEventsRegistry *registry = stream->registry;
	const u64 now = stream->loop->clock ();

	const u64 spread = registry->max_age / 10;

	stream->age_at = now + registry->max_age - (spread ? (http_events_mix (stream) % spread) : 0);
	stream->beat_at = now + registry->heartbeat;
	stream->ready_at = now + HTTP_EVENTS_READY_TIMEOUT;
	stream->stalled_at = now + stream->send_timeout;

}

static HttpEventsClose http_events_expired (const HttpEventStream *stream, const u64 now) {

	HttpEventsClose reason = HTTP_EVENTS_CLOSE_NONE;

	if (stream->pending && (now >= stream->stalled_at)) reason = HTTP_EVENTS_CLOSE_SLOW;
	else if (!stream->ready && (now >= stream->ready_at)) reason = HTTP_EVENTS_CLOSE_NOT_READY;
	else if (now >= stream->age_at) reason = HTTP_EVENTS_CLOSE_AGE;

	return reason;

}

// what is in the queue leaves before the end; a client that is slow or gone is cut, and so is one that missed
// something: it asks for it when it connects again
static void http_events_close_begin (HttpEventStream *stream, const u64 now) {

	stream->closing = true;
	stream->end_at = now + HTTP_EVENTS_CLOSE_TIMEOUT;

	http_event_queue_clear (&stream->held);

	const bool ends = (stream->reason == HTTP_EVENTS_CLOSE_AGE)
		|| (stream->reason == HTTP_EVENTS_CLOSE_STOP) || (stream->reason == HTTP_EVENTS_CLOSE_APPLICATION);

	if (ends && !stream->cut) {
		if (stream->reason != HTTP_EVENTS_CLOSE_APPLICATION) http_events_retry (stream);

		if (stream->transport->chunked && http_event_queue_add (&stream->queue, stream->registry->last)) stream->cut = true;
	}

	else stream->cut = true;

}

static u64 http_events_next (const HttpEventStream *stream) {

	u64 next = stream->end_at;

	if (!stream->closing) {
		next = stream->age_at;

		if (!stream->ready && (stream->ready_at < next)) next = stream->ready_at;

		const u64 waits = stream->pending ? stream->stalled_at : stream->beat_at;
		if (waits < next) next = waits;
	}

	return next;

}

// called with the mutex of the stream; returns true when its response ended
static bool http_events_step (HttpEventStream *stream) {

	const u64 now = stream->loop->now;

	// the client can take now what it did not take before: its time is checked after it
	http_events_flush (stream);

	if (!stream->reason) stream->reason = http_events_expired (stream, now);

	if (!stream->reason && !stream->pending && (now >= stream->beat_at)) {
		if (http_event_queue_add (&stream->queue, stream->registry->beat)) stream->beat_at = now + stream->registry->heartbeat;
		else http_events_flush (stream);
	}

	if (stream->reason && !stream->closing) {
		http_events_close_begin (stream, now);
		http_events_flush (stream);
	}

	if (stream->closing && stream->pending && (now >= stream->end_at)) stream->cut = true;

	return stream->closing && (stream->cut || !stream->pending);

}

static void http_events_ended (HttpEventStream *stream) {

	stream->finished = true;
	stream->pending = false;

	stream->transport->end (stream, stream->cut);

	http_event_queue_clear (&stream->queue);
	stream->sent = 0;

	(void) pthread_cond_broadcast (&stream->cond);

	CERVER_STATS_ADD (stream->registry->n_closed[stream->reason], 1);

}

// after anything that happened to the stream
static void http_events_update (HttpEventStream *stream) {

	bool ended = false;

	(void) pthread_mutex_lock (&stream->mutex);

	const bool finished = stream->finished;

	if (!finished && stream->attached) {
		ended = http_events_step (stream);

		if (ended) http_events_ended (stream);
		else {
			stream->transport->watch (stream, stream->pending);
			http_events_timer_set (stream, http_events_next (stream));
		}
	}

	(void) pthread_mutex_unlock (&stream->mutex);

	if (ended) http_events_registry_remove (stream->registry, stream);
	if (ended || finished) http_events_finish (stream);

}

static void http_events_task_run (EventTask *task) {

	HttpEventStream *stream = (HttpEventStream *) task->owner;

	__atomic_store_n (&stream->notified, false, __ATOMIC_SEQ_CST);

	http_events_update (stream);

	http_event_stream_release (stream);

}

void http_events_loop_notify (HttpEventStream *stream) {

	if (!__atomic_exchange_n (&stream->notified, true, __ATOMIC_SEQ_CST)) {
		(void) http_event_stream_reference (stream);

		stream->task.owner = stream;
		stream->task.run = http_events_task_run;

		event_loop_task_push (stream->loop, &stream->task);
	}

}

void http_events_loop_attached (HttpEventStream *stream) {

	(void) http_event_stream_reference (stream);

	(void) pthread_mutex_lock (&stream->mutex);
	stream->attached = true;
	(void) pthread_mutex_unlock (&stream->mutex);

	http_events_update (stream);

	http_event_stream_release (stream);

}

void http_events_loop_writable (HttpEventStream *stream) {

	(void) http_event_stream_reference (stream);

	http_events_update (stream);

	http_event_stream_release (stream);

}

void http_events_loop_timeout (HttpEventStream *stream) {

	http_events_loop_writable (stream);

}

#pragma endregion
