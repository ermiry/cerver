#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <poll.h>
#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/events/internal.h"

#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/works.h"
#include "cerver/http/events.h"
#include "cerver/http/events/internal.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/stream.h"
#include "cerver/http/websockets/text.h"

// how often a thread that waits for the client looks at its stream
#define HTTP_EVENTS_WAIT_TICK					100

#define HTTP_EVENTS_MILLISECONDS_PER_SECOND		1000

static const char http_events_last_id_header[] = "Last-Event-ID";

// the headers of every stream: nginx does not keep the events with the last one
static const char *const http_events_headers[][2] = {
	{ "Content-Type", "text/event-stream" },
	{ "Cache-Control", "no-store" },
	{ "X-Accel-Buffering", "no" }
};

static const size_t http_events_n_headers = sizeof (http_events_headers) / sizeof (http_events_headers[0]);

// the ones of a response with a length
static const char *const http_events_headers_skipped[] = { "Content-Length", "Transfer-Encoding" };

static const size_t http_events_n_headers_skipped =
	sizeof (http_events_headers_skipped) / sizeof (http_events_headers_skipped[0]);

#pragma region references

HttpEventStream *http_event_stream_reference (HttpEventStream *stream) {

	if (stream) (void) __atomic_add_fetch (&stream->references, 1, __ATOMIC_RELAXED);

	return stream;

}

static void http_event_stream_delete (HttpEventStream *stream) {

	http_event_queue_clear (&stream->queue);
	http_event_queue_clear (&stream->held);
	http_event_message_release (stream->refused);

	free (stream->last_id);

	(void) pthread_cond_destroy (&stream->cond);
	(void) pthread_mutex_destroy (&stream->mutex);

	http_events_registry_release (stream->registry);

	free (stream);

}

void http_event_stream_release (HttpEventStream *stream) {

	if (stream && !__atomic_sub_fetch (&stream->references, 1, __ATOMIC_ACQ_REL)) http_event_stream_delete (stream);

}

static void http_event_stream_cond_init (pthread_cond_t *cond) {

	pthread_condattr_t attributes;

	(void) pthread_condattr_init (&attributes);
	(void) pthread_condattr_setclock (&attributes, CLOCK_MONOTONIC);

	(void) pthread_cond_init (cond, &attributes);

	(void) pthread_condattr_destroy (&attributes);

}

#pragma endregion

#pragma region open

static u32 http_events_send_timeout (const HttpCerver *http_cerver) {

	u32 timeout = CERVER_DEFAULT_SEND_TIMEOUT * HTTP_EVENTS_MILLISECONDS_PER_SECOND;

	if (http_cerver->send_timeout) timeout = http_cerver->send_timeout;
	else if (http_cerver->cerver->send_timeout) {
		timeout = (u32) http_cerver->cerver->send_timeout * HTTP_EVENTS_MILLISECONDS_PER_SECOND;
	}

	return timeout;

}

// returns 0 on success, 1 without memory; an id that is not valid is the same as none
static u8 http_event_stream_last_id_set (HttpEventStream *stream) {

	const char *last_id = http_request_get_custom_header (stream->http_receive->request, http_events_last_id_header);

	const size_t length = last_id ? strnlen (last_id, HTTP_EVENTS_LAST_ID_MAX_LENGTH + 1) : 0;
	const bool valid = length && (length <= HTTP_EVENTS_LAST_ID_MAX_LENGTH) && http_web_socket_text_check (last_id, length);

	if (valid) stream->last_id = strndup (last_id, length);

	return (valid && !stream->last_id) ? 1 : 0;

}

static HttpEventStream *http_event_stream_create (HttpReceive *http_receive) {

	HttpEventStream *stream = (HttpEventStream *) calloc (1, sizeof (HttpEventStream));
	if (stream) {
		stream->references = 1;

		(void) pthread_mutex_init (&stream->mutex, NULL);
		http_event_stream_cond_init (&stream->cond);

		stream->http_cerver = http_receive->http_cerver;
		stream->http_receive = http_receive;
		stream->registry = http_events_registry_retain (http_receive->http_cerver->events);
		stream->send_timeout = http_events_send_timeout (http_receive->http_cerver);

		stream->timer.owner = stream;
		stream->timer.owner_type = EVENT_TIMER_OWNER_EVENTS;

		const bool prepared = http_receive->http2 ?
			http2_loop_events_prepare (stream) : http_connection_events_prepare (stream);

		if (!prepared || http_event_stream_last_id_set (stream)) {
			http_event_stream_delete (stream);
			stream = NULL;
		}

		else http_events_loop_init (stream);
	}

	return stream;

}

static bool http_events_header_is_ours (const char *name, const size_t length) {

	bool ours = false;

	for (size_t idx = 0; !ours && (idx < http_events_n_headers); idx++) {
		const char *header = http_events_headers[idx][0];
		ours = (strlen (header) == length) && !strncasecmp (header, name, length);
	}

	for (size_t idx = 0; !ours && (idx < http_events_n_headers_skipped); idx++) {
		const char *header = http_events_headers_skipped[idx];
		ours = (strlen (header) == length) && !strncasecmp (header, name, length);
	}

	return ours;

}

// returns 0 on success, 1 without memory or with a header that is not valid
static u8 http_events_headers_copy (HttpHeaders *headers, const HttpHeaders *from) {

	u8 retval = 0;

	for (unsigned int idx = 0; !retval && (idx < from->count); idx++) {
		const HttpHeaderField *field = http_headers_get (from, idx);

		size_t name_length = 0;
		const char *name = http_headers_field_name (from, field, &name_length);

		size_t value_length = 0;
		const char *value = http_headers_field_value (from, field, &value_length);

		if (!http_events_header_is_ours (name, name_length)) {
			retval = http_headers_add_with_name (headers, name, name_length, value, value_length);
		}
	}

	return retval;

}

static HttpResponse *http_events_response_create (const HttpResponse *more) {

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	if (response) {
		u8 failed = 0;
		for (size_t idx = 0; !failed && (idx < http_events_n_headers); idx++) {
			const char *name = http_events_headers[idx][0];
			const char *value = http_events_headers[idx][1];

			failed = http_headers_add_with_name (&response->headers, name, strlen (name), value, strlen (value));
		}

		if (!failed && more) failed = http_events_headers_copy (&response->headers, &more->headers);

		if (failed) {
			http_response_delete (response);
			response = NULL;
		}
	}

	return response;

}

// the client left, or the time of the request ended in another way
static void http_event_stream_abandoned (const HttpDeferredAbandon reason, void *stream_ptr) {

	(void) http_event_stream_end (
		(HttpEventStream *) stream_ptr,
		(reason == HTTP_DEFERRED_ABANDON_STOP) ? HTTP_EVENTS_CLOSE_STOP : HTTP_EVENTS_CLOSE_CLIENT
	);

}

static void http_event_stream_deferred_release (void *stream_ptr) {

	http_event_stream_release ((HttpEventStream *) stream_ptr);

}

// the headers leave and the request waits, with the reference of who opened the stream
static void http_event_stream_start (HttpEventStream *stream, HttpResponse *response) {

	HttpReceive *http_receive = stream->http_receive;

	// the connection of HTTP/1.1 ends with the stream
	if (!http_receive->http2) http_receive->keep_alive = false;

	const u8 failed = http_response_stream_begin (http_receive, response);

	(void) http_receive_defer_with (
		http_receive, http_event_stream_abandoned, stream, http_event_stream_deferred_release
	);

	http_deferred_events_set (http_receive->deferred, stream);

	// they do not wait for the stream to close, and they would keep their places
	http_receive_after_start (http_receive);

	(void) pthread_mutex_lock (&stream->mutex);

	if (failed) {
		stream->reason = HTTP_EVENTS_CLOSE_CLIENT;
		stream->cut = true;
	}

	// one that is cut later can not be told anything
	else {
		http_events_retry (stream);
		http_events_flush (stream);
	}

	stream->attached = stream->transport->early;

	(void) pthread_mutex_unlock (&stream->mutex);

	CERVER_STATS_ADD (stream->registry->n_opened, 1);

	if (stream->transport->early) http_events_loop_notify (stream);

}

static bool http_receive_can_have_events (const HttpReceive *http_receive) {

	return http_receive_can_defer (http_receive) && !http_receive_is_guarded (http_receive)
		&& http_receive->http_cerver->events && http_receive->request
		&& (http_receive->request->method != REQUEST_METHOD_HEAD) && !http_receive->head
		&& (http_receive->stream.state == HTTP_STREAM_STATE_NONE) && !http_receive->responded
		&& (http_receive->http2 || (http_receive->message.version == HTTP_PROTOCOL_VERSION_1_1));

}

HttpEventStream *http_event_stream_open_with (const HttpReceive *http_receive, const HttpResponse *response) {

	HttpEventStream *stream = NULL;

	if (http_receive_can_have_events (http_receive)) {
		HttpResponse *headers = http_events_response_create (response);
		if (headers) {
			stream = http_event_stream_create ((HttpReceive *) http_receive);

			if (stream && http_events_registry_add (stream->registry, stream)) {
				http_event_stream_delete (stream);
				stream = NULL;
			}

			if (stream) http_event_stream_start (stream, headers);

			http_response_delete (headers);
		}
	}

	return stream;

}

HttpEventStream *http_event_stream_open (const HttpReceive *http_receive) {

	return http_event_stream_open_with (http_receive, NULL);

}

bool http_receive_has_events (const HttpReceive *http_receive) {

	return http_receive->deferred && http_deferred_has_events (http_receive->deferred);

}

const char *http_event_stream_get_last_id (const HttpEventStream *stream) {

	return stream ? stream->last_id : NULL;

}

#pragma endregion

#pragma region close

// called with the mutex of the stream
static bool http_event_stream_end_locked (HttpEventStream *stream, const HttpEventsClose reason) {

	const bool ends = !stream->reason;
	if (ends) {
		stream->reason = reason;

		(void) pthread_cond_broadcast (&stream->cond);
	}

	return ends;

}

// the loop closes it: one that it does not have yet is closed when its handler returns
// called with the mutex of the stream
static void http_event_stream_wake (HttpEventStream *stream) {

	if (stream->attached && !stream->finished) http_events_loop_notify (stream);

}

bool http_event_stream_end (HttpEventStream *stream, const HttpEventsClose reason) {

	(void) pthread_mutex_lock (&stream->mutex);

	const bool ends = http_event_stream_end_locked (stream, reason);
	if (ends) http_event_stream_wake (stream);

	(void) pthread_mutex_unlock (&stream->mutex);

	return ends;

}

void http_event_stream_close (HttpEventStream *stream) {

	if (stream) (void) http_event_stream_end (stream, HTTP_EVENTS_CLOSE_APPLICATION);

}

#pragma endregion

#pragma region send

// the live events go over the limit only with the ones that were held
// called with the mutex of the stream
static bool http_event_stream_fits (const HttpEventStream *stream, const HttpEventMessage *message) {

	const HttpEventQueue *queue = stream->ready ? &stream->queue : &stream->held;
	const size_t limit = stream->registry->max_queue + (stream->ready ? stream->allowance : 0);

	return (queue->cost + http_event_message_cost (message)) <= limit;

}

bool http_event_stream_take (HttpEventStream *stream, HttpEventMessage *message) {

	bool taken = false;

	(void) pthread_mutex_lock (&stream->mutex);

	if (!stream->reason) {
		// a burst can be faster than the loop: the client is slow only if it does not take what waits
		if (stream->ready && !http_event_stream_fits (stream, message)) {
			stream->burst = true;
			http_events_flush (stream);
			stream->burst = false;
		}

		if (!stream->reason && !http_event_stream_fits (stream, message)) {
			(void) http_event_stream_end_locked (stream, HTTP_EVENTS_CLOSE_SLOW);
		}

		if (!stream->reason) {
			if (http_event_queue_add (stream->ready ? &stream->queue : &stream->held, message)) {
				(void) http_event_stream_end_locked (stream, HTTP_EVENTS_CLOSE_ERROR);
			}

			else taken = true;
		}

		// until its handler returns, a stream that is ready has no loop that writes
		if (taken && stream->ready && !stream->attached) http_events_flush (stream);

		// the loop has nothing to do with an event that is held
		if (stream->ready || !taken) http_event_stream_wake (stream);
	}

	(void) pthread_mutex_unlock (&stream->mutex);

	return taken;

}

// what the client takes leaves now, the loop is asked for the rest
// called with the mutex of the stream
static void http_event_stream_write (HttpEventStream *stream) {

	http_events_flush (stream);

	if (stream->pending || stream->reason) http_event_stream_wake (stream);

}

// what the client missed has no holes: until the event that had no place is sent again, no other one is taken
// called with the mutex of the stream
static bool http_event_stream_refuses (const HttpEventStream *stream, const HttpEventMessage *message) {

	return !stream->ready && stream->refused && !http_event_message_is_equal (stream->refused, message);

}

// called with the mutex of the stream
static void http_event_stream_refused_set (HttpEventStream *stream, HttpEventMessage *message) {

	http_event_message_release (stream->refused);
	stream->refused = message ? http_event_message_retain (message) : NULL;

}

// called with the mutex of the stream
static HttpEventSend http_event_stream_send_message (HttpEventStream *stream, HttpEventMessage *message) {

	HttpEventSend result = HTTP_EVENT_SEND_CLOSED;

	const size_t cost = http_event_message_cost (message);
	const size_t limit = stream->registry->max_queue + stream->allowance;

	if (!stream->reason && ((stream->queue.cost + cost) > limit)) http_event_stream_write (stream);

	if (!stream->reason) {
		if (http_event_stream_refuses (stream, message)) result = HTTP_EVENT_SEND_FULL;

		else if ((stream->queue.cost + cost) > limit) {
			result = HTTP_EVENT_SEND_FULL;
			http_event_stream_refused_set (stream, message);
		}

		else if (http_event_queue_add (&stream->queue, message)) {
			(void) http_event_stream_end_locked (stream, HTTP_EVENTS_CLOSE_ERROR);
			http_event_stream_wake (stream);
		}

		else {
			result = HTTP_EVENT_SEND_TAKEN;
			http_event_stream_refused_set (stream, NULL);
			http_event_stream_write (stream);
		}
	}

	return result;

}

// a handler that takes too long before it is ready is seen here, its loop does not have it yet
// called with the mutex of the stream
static void http_event_stream_ready_check (HttpEventStream *stream) {

	if (!stream->ready && !stream->reason && (stream->loop->clock () >= stream->ready_at)) {
		(void) http_event_stream_end_locked (stream, HTTP_EVENTS_CLOSE_NOT_READY);
		http_event_stream_wake (stream);
	}

}

HttpEventSend http_event_stream_send (HttpEventStream *stream, const HttpEvent *event) {

	HttpEventSend result = HTTP_EVENT_SEND_INVALID;

	if (stream && event && http_event_is_valid (event)) {
		HttpEventMessage *message = http_event_message_create (event);

		if (!message) {
			(void) http_event_stream_end (stream, HTTP_EVENTS_CLOSE_ERROR);
			result = HTTP_EVENT_SEND_CLOSED;
		}

		else if (http_event_message_cost (message) > stream->registry->max_queue) result = HTTP_EVENT_SEND_TOO_LARGE;

		else {
			(void) pthread_mutex_lock (&stream->mutex);

			http_event_stream_ready_check (stream);
			result = http_event_stream_send_message (stream, message);

			(void) pthread_mutex_unlock (&stream->mutex);
		}

		http_event_message_release (message);
	}

	return result;

}

u8 http_event_stream_ready (HttpEventStream *stream) {

	u8 retval = 1;

	if (stream) {
		(void) pthread_mutex_lock (&stream->mutex);

		http_event_stream_ready_check (stream);

		if (!stream->reason && !stream->ready && !stream->refused) {
			const size_t held = stream->held.cost;

			if (http_event_queue_move (&stream->held, &stream->queue)) {
				(void) http_event_stream_end_locked (stream, HTTP_EVENTS_CLOSE_ERROR);
				http_event_stream_wake (stream);
			}

			else {
				stream->allowance = held;
				stream->ready = true;

				http_event_stream_write (stream);

				retval = 0;
			}
		}

		(void) pthread_mutex_unlock (&stream->mutex);
	}

	return retval;

}

#pragma endregion

#pragma region wait

// waits for the client a part of the time: without the loop, this thread writes when its socket can take more
// called with the mutex of the stream, that is not held while it waits
static void http_event_stream_wait_part (HttpEventStream *stream, const u64 until) {

	const int fd = stream->attached ? -1 : stream->transport->fd (stream);

	if (fd >= 0) {
		const u64 now = event_clock_milliseconds ();
		struct pollfd source = { .fd = fd, .events = POLLOUT, .revents = 0 };

		(void) pthread_mutex_unlock (&stream->mutex);
		(void) poll (&source, 1, (until > now) ? (int) (until - now) : 0);
		(void) pthread_mutex_lock (&stream->mutex);

		if (!stream->finished) http_event_stream_write (stream);
	}

	else {
		struct timespec deadline = { 0, 0 };
		(void) event_clock_deadline_timespec (until, &deadline);

		(void) pthread_cond_timedwait (&stream->cond, &stream->mutex, &deadline);
	}

}

u8 http_event_stream_wait (HttpEventStream *stream, const u32 timeout) {

	u8 retval = 1;

	if (stream) {
		const u64 end = event_clock_milliseconds () + timeout;

		(void) pthread_mutex_lock (&stream->mutex);

		http_event_stream_ready_check (stream);
		if (!stream->reason) http_event_stream_write (stream);

		u64 now = event_clock_milliseconds ();
		while (!stream->reason && stream->pending && (now < end)) {
			const u64 tick = now + HTTP_EVENTS_WAIT_TICK;
			http_event_stream_wait_part (stream, (tick < end) ? tick : end);

			http_event_stream_ready_check (stream);
			now = event_clock_milliseconds ();
		}

		retval = (!stream->reason && !stream->pending) ? 0 : 1;

		(void) pthread_mutex_unlock (&stream->mutex);
	}

	return retval;

}

#pragma endregion
