#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/connection/connection.h"
#include "cerver/core/data.h"
#include "cerver/events/internal.h"
#include "cerver/handler/handler.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/status.h"
#include "cerver/http/routes/route.h"

#include "cerver/utils/internal.h"

// how often a thread that waits for a deferred request looks at its client, its deadline and its cerver
#define HTTP_DEFERRED_WAIT_TICK					(1u << 8)

static const char http_deferred_unavailable[] = HTTP_RESPONSE_SERVICE_UNAVAILABLE;

// the request whose handler runs in this thread
static __thread const HttpReceive *http_deferred_handled = NULL;

#pragma region state

// one exchange of an atomic value, false when it was not the expected one
static bool http_deferred_exchange (unsigned int *value, const unsigned int from, const unsigned int to) {

	unsigned int expected = from;

	return __atomic_compare_exchange_n (value, &expected, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);

}

void http_deferred_init (
	HttpDeferred *deferred, const HttpDeferredTransport *transport, void *owner
) {

	http_deferred_clear (deferred);

	deferred->transport = transport;
	deferred->owner = owner;

	deferred->wait_task.owner = owner;
	deferred->guard_task.owner = owner;
	deferred->complete_task.owner = owner;

}

void http_deferred_clear (HttpDeferred *deferred) {

	deferred->deadline = 0;
	deferred->guarded = false;
	deferred->attached = false;
	deferred->guard_deadline = 0;
	deferred->stats = NULL;
	deferred->guard_stopped = false;
	deferred->head = false;
	deferred->events = NULL;

	deferred->callback = NULL;
	deferred->args = NULL;
	deferred->delete_args = NULL;

	// no other thread has it: what gives it to one publishes these
	__atomic_store_n (&deferred->abandoned, false, __ATOMIC_RELAXED);
	__atomic_store_n (&deferred->open_ended, false, __ATOMIC_RELAXED);
	__atomic_store_n (&deferred->notice, HTTP_DEFERRED_NOTICE_NONE, __ATOMIC_RELAXED);
	__atomic_store_n (&deferred->output, HTTP_DEFERRED_OUTPUT_FREE, __ATOMIC_RELAXED);
	__atomic_store_n (&deferred->state, HTTP_DEFERRED_STATE_NONE, __ATOMIC_RELEASE);

}

HttpDeferredState http_deferred_get_state (const HttpDeferred *deferred) {

	return (HttpDeferredState) __atomic_load_n (&deferred->state, __ATOMIC_SEQ_CST);

}

bool http_deferred_is_completed (const HttpDeferred *deferred) {

	return http_deferred_get_state (deferred) == HTTP_DEFERRED_STATE_COMPLETED;

}

bool http_deferred_is_pending (const HttpDeferred *deferred) {

	const HttpDeferredState state = http_deferred_get_state (deferred);

	return (state == HTTP_DEFERRED_STATE_ASKED) || (state == HTTP_DEFERRED_STATE_WAITING);

}

struct iovec http_deferred_unavailable_part (const HttpDeferred *deferred) {

	const size_t body = deferred->head ? strlen (HTTP_RESPONSE_SERVICE_UNAVAILABLE_BODY) : 0;

	const struct iovec part = {
		(void *) http_deferred_unavailable, strlen (http_deferred_unavailable) - body
	};

	return part;

}

static void http_deferred_started (HttpCerver *http_cerver) {

	(void) __atomic_add_fetch (&http_cerver->n_deferred, 1, __ATOMIC_ACQ_REL);

	CERVER_STATS_ADD (http_cerver->n_deferred_requests, 1);

}

void http_deferred_ended (HttpCerver *http_cerver) {

	(void) __atomic_sub_fetch (&http_cerver->n_deferred, 1, __ATOMIC_ACQ_REL);

}

bool http_receive_is_deferred (const HttpReceive *http_receive) {

	const HttpDeferred *deferred = http_receive->deferred;

	return deferred && (http_deferred_get_state (deferred) != HTTP_DEFERRED_STATE_NONE);

}

bool http_receive_is_abandoned (const HttpReceive *http_receive) {

	const HttpDeferred *deferred = http_receive->deferred;

	// a guarded request is abandoned by who takes its response, its state follows
	return deferred && (
		(http_deferred_get_state (deferred) == HTTP_DEFERRED_STATE_ABANDONED)
		|| __atomic_load_n (&deferred->abandoned, __ATOMIC_SEQ_CST)
		|| (deferred->guarded && (__atomic_load_n (&deferred->output, __ATOMIC_SEQ_CST) == HTTP_DEFERRED_OUTPUT_CERVER))
	);

}

bool http_deferred_output_claim (HttpDeferred *deferred, const HttpDeferredOutput output) {

	unsigned int expected = HTTP_DEFERRED_OUTPUT_FREE;

	// a guarded one can become free between two exchanges, nothing else changes back
	bool claimed = false;
	do {
		claimed = __atomic_compare_exchange_n (
			&deferred->output, &expected, (unsigned int) output, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
		);
	} while (!claimed && ((expected == HTTP_DEFERRED_OUTPUT_GUARDED) || (expected == HTTP_DEFERRED_OUTPUT_FREE)));

	return claimed || (expected == (unsigned int) output);

}

// only a stream of HTTP/1.0 has no chunks, and the one of a HEAD request has no body to cut
static bool http_deferred_is_open_ended (const HttpReceive *http_receive) {

	return (http_receive->stream.state == HTTP_STREAM_STATE_STARTED) && !http_receive->stream.chunked
		&& !http_receive->http2 && (http_receive->request->method != REQUEST_METHOD_HEAD);

}

void http_receive_deferred_open_ended (const HttpReceive *http_receive, const bool open_ended) {

	if (http_receive_is_deferred (http_receive)) {
		__atomic_store_n (
			&http_receive->deferred->open_ended,
			open_ended && http_deferred_is_open_ended (http_receive), __ATOMIC_SEQ_CST
		);
	}

}

// the close mutex keeps the fd of the connection while it is reset
// returns 0 on success, 1 when it could not be reset
u8 http_deferred_reset (Socket *socket) {

	(void) pthread_mutex_lock (&socket->close_mutex);

	const u8 retval = (socket->sock_fd >= 0) ? http_receive_connection_reset (socket->sock_fd) : 1;

	(void) pthread_mutex_unlock (&socket->close_mutex);

	return retval;

}

void http_deferred_connection_cut (Socket *socket) {

	(void) pthread_mutex_lock (&socket->close_mutex);

	if (socket->sock_fd >= 0) http_receive_connection_cut (socket);

	(void) pthread_mutex_unlock (&socket->close_mutex);

}

void http_deferred_cut (const HttpDeferred *deferred, Socket *socket) {

	const bool resets = __atomic_load_n (&deferred->open_ended, __ATOMIC_SEQ_CST);

	if (!resets || http_deferred_reset (socket)) (void) socket_shutdown (socket);

}

bool http_deferred_wait (HttpDeferred *deferred) {

	return http_deferred_exchange (&deferred->state, HTTP_DEFERRED_STATE_ASKED, HTTP_DEFERRED_STATE_WAITING);

}

bool http_deferred_abandon (HttpDeferred *deferred) {

	return http_deferred_exchange (&deferred->state, HTTP_DEFERRED_STATE_WAITING, HTTP_DEFERRED_STATE_ABANDONED);

}

#pragma endregion

#pragma region notice

static void http_deferred_args_delete (HttpDeferred *deferred) {

	if (deferred->delete_args) deferred->delete_args (deferred->args);

}

void http_deferred_notify (HttpDeferred *deferred, const HttpDeferredAbandon reason) {

	if (http_deferred_exchange (&deferred->notice, HTTP_DEFERRED_NOTICE_ARMED, HTTP_DEFERRED_NOTICE_RUNNING)) {
		if (deferred->callback) deferred->callback (reason, deferred->args);

		// the request was completed while the notice ran
		if (!http_deferred_exchange (&deferred->notice, HTTP_DEFERRED_NOTICE_RUNNING, HTTP_DEFERRED_NOTICE_RAN)) {
			http_deferred_args_delete (deferred);
		}
	}

}

void http_deferred_notice_close (HttpDeferred *deferred) {

	const unsigned int notice = __atomic_exchange_n (&deferred->notice, HTTP_DEFERRED_NOTICE_CLOSED, __ATOMIC_SEQ_CST);

	if ((notice == HTTP_DEFERRED_NOTICE_ARMED) || (notice == HTTP_DEFERRED_NOTICE_RAN)) {
		http_deferred_args_delete (deferred);
	}

}

void http_deferred_set_handled (const HttpReceive *http_receive) {

	http_deferred_handled = http_receive;

}

#pragma endregion

#pragma region public

// only the handler of an endpoint, in its thread and while it runs, for a request that is complete and is not an
// upgrade: nothing of the receive is read before that
bool http_receive_can_defer (const HttpReceive *http_receive) {

	return http_receive && (http_receive == http_deferred_handled) && http_receive->deferred
		&& !http_receive->web_socket && !http_receive->body_streaming
		&& (
			(http_deferred_get_state (http_receive->deferred) == HTTP_DEFERRED_STATE_NONE)
			|| (http_receive->deferred->guarded && !http_receive_is_abandoned (http_receive))
		);

}

// the request of the handler is deferred, a guarded one leaves the time of its endpoint: its loop does not answer it
// returns false when that time, or the one of a cerver that stops, already ended
static bool http_deferred_ask (HttpDeferred *deferred) {

	bool asked = true;

	if (deferred->guarded) {
		// a response that started is already out of that time
		asked = (
			http_deferred_exchange (&deferred->output, HTTP_DEFERRED_OUTPUT_GUARDED, HTTP_DEFERRED_OUTPUT_FREE)
			|| (__atomic_load_n (&deferred->output, __ATOMIC_SEQ_CST) == HTTP_DEFERRED_OUTPUT_WRITER)
		) && http_deferred_exchange (&deferred->state, HTTP_DEFERRED_STATE_WAITING, HTTP_DEFERRED_STATE_ASKED);

		if (asked) deferred->guarded = false;
	}

	else __atomic_store_n (&deferred->state, HTTP_DEFERRED_STATE_ASKED, __ATOMIC_SEQ_CST);

	return asked;

}

u8 http_receive_defer_with (
	const HttpReceive *http_receive,
	HttpDeferredAbandoned abandoned, void *args, void (*delete_args) (void *args)
) {

	u8 retval = 1;

	if (http_receive_can_defer (http_receive)) {
		HttpDeferred *deferred = http_receive->deferred;
		const u32 timeout = http_receive->http_cerver->deferred_timeout;

		const u64 deadline = timeout ? (deferred->transport->now (deferred) + timeout) : 0;

		// a response that already started is of who writes it: cerver does not answer in the middle of it
		if (!deferred->guarded) {
			deferred->head = http_response_is_head (http_receive);

			__atomic_store_n (
				&deferred->output,
				http_receive->responded ? HTTP_DEFERRED_OUTPUT_WRITER : HTTP_DEFERRED_OUTPUT_FREE, __ATOMIC_SEQ_CST
			);
		}

		if (http_deferred_ask (deferred)) {
			// no other thread looks at them until the handler returns, or gives the request to who completes it
			deferred->callback = abandoned;
			deferred->args = args;
			deferred->delete_args = delete_args;

			deferred->deadline = deadline;

			__atomic_store_n (&deferred->open_ended, http_deferred_is_open_ended (http_receive), __ATOMIC_SEQ_CST);

			__atomic_store_n (
				&deferred->notice,
				(abandoned || delete_args) ? HTTP_DEFERRED_NOTICE_ARMED : HTTP_DEFERRED_NOTICE_NONE, __ATOMIC_SEQ_CST
			);

			http_deferred_started (http_receive->http_cerver);

			retval = 0;
		}
	}

	return retval;

}

u8 http_receive_defer (const HttpReceive *http_receive) {

	return http_receive_defer_with (http_receive, NULL, NULL, NULL);

}

// the handler can return, and the request can be abandoned, between two exchanges: they are tried again while the
// request is deferred
static HttpDeferredCompletion http_deferred_complete_take (HttpDeferred *deferred) {

	HttpDeferredCompletion completion = HTTP_DEFERRED_COMPLETION_NONE;

	bool done = false;
	while (!done) {
		done = true;

		switch (http_deferred_get_state (deferred)) {
			case HTTP_DEFERRED_STATE_ASKED:
				if (http_deferred_exchange (&deferred->state, HTTP_DEFERRED_STATE_ASKED, HTTP_DEFERRED_STATE_COMPLETED)) {
					completion = HTTP_DEFERRED_COMPLETION_EARLY;
				}
				else done = false;
				break;

			case HTTP_DEFERRED_STATE_WAITING:
				if (http_deferred_exchange (&deferred->state, HTTP_DEFERRED_STATE_WAITING, HTTP_DEFERRED_STATE_COMPLETING)) {
					completion = HTTP_DEFERRED_COMPLETION_TAKEN;
				}
				else done = false;
				break;

			case HTTP_DEFERRED_STATE_ABANDONED:
				if (http_deferred_exchange (&deferred->state, HTTP_DEFERRED_STATE_ABANDONED, HTTP_DEFERRED_STATE_COMPLETING)) {
					completion = HTTP_DEFERRED_COMPLETION_LATE;
				}
				else done = false;
				break;

			default: break;
		}
	}

	return completion;

}

u8 http_receive_deferred_complete (const HttpReceive *http_receive) {

	u8 retval = 1;

	HttpDeferred *deferred = http_receive ? http_receive->deferred : NULL;
	if (deferred) {
		const HttpDeferredCompletion completion = http_deferred_complete_take (deferred);

		if ((completion == HTTP_DEFERRED_COMPLETION_TAKEN) || (completion == HTTP_DEFERRED_COMPLETION_LATE)) {
			if (completion == HTTP_DEFERRED_COMPLETION_LATE) {
				__atomic_store_n (&deferred->abandoned, true, __ATOMIC_SEQ_CST);
			}

			HttpCerver *http_cerver = http_receive->http_cerver;

			// the thpool already counts the job of a guarded request
			const bool guarded = deferred->guarded;

			// a handler can complete the request of another one, whose lines in the log have their own ids
			LogContext context;
			const HttpRequest *request = http_receive->request;
			cerver_log_context_replace (&context, request ? request->id : NULL, request ? request->trace_id : NULL);

			http_deferred_notice_close (deferred);

			deferred->transport->complete (deferred);

			cerver_log_context_restore (&context);

			if (!guarded) http_deferred_ended (http_cerver);
		}

		retval = ((completion == HTTP_DEFERRED_COMPLETION_EARLY) || (completion == HTTP_DEFERRED_COMPLETION_TAKEN)) ? 0 : 1;
	}

	return retval;

}

u8 http_receive_complete (const HttpReceive *http_receive) {

	const HttpDeferred *deferred = http_receive ? http_receive->deferred : NULL;

	return (deferred && !deferred->guarded && !http_deferred_has_events (deferred)) ?
		http_receive_deferred_complete (http_receive) : 1;

}

#pragma endregion

#pragma region guard

// a request that its loop still has is handled in the thread that would answer it
static bool http_receive_can_guard (const HttpReceive *http_receive) {

	return http_receive->endpoint && http_receive->endpoint->resolved.timeout_answer && http_receive->deadline
		&& http_receive->deferred && http_receive->deferred->transport->guard
		&& !(http_receive->connection && http_connection_is_loop_owned (http_receive->connection))
		&& !http_receive->web_socket && !http_receive->body_streaming && !http_receive->responded
		&& (http_deferred_get_state (http_receive->deferred) == HTTP_DEFERRED_STATE_NONE);

}

void http_receive_guard_start (const HttpReceive *http_receive) {

	if (http_receive_can_guard (http_receive)) {
		HttpDeferred *deferred = http_receive->deferred;

		deferred->guarded = true;
		deferred->attached = true;
		deferred->stats = http_receive->endpoint->stats;
		deferred->guard_deadline = http_receive->deadline;
		deferred->head = http_response_is_head (http_receive);

		__atomic_store_n (&deferred->output, HTTP_DEFERRED_OUTPUT_GUARDED, __ATOMIC_SEQ_CST);
		__atomic_store_n (&deferred->state, HTTP_DEFERRED_STATE_WAITING, __ATOMIC_SEQ_CST);

		deferred->transport->guard (deferred);
	}

}

bool http_deferred_guard_expired (HttpDeferred *deferred) {

	// the handler can return as soon as the response is taken
	HttpRouteStats *stats = deferred->stats;

	// a response that started is not cut, and one that was deferred has another time
	const bool answers = http_deferred_exchange (
		&deferred->output, HTTP_DEFERRED_OUTPUT_GUARDED, HTTP_DEFERRED_OUTPUT_CERVER
	);
	if (answers) {
		// it fails when the handler has just returned, that sees who has the response
		(void) http_deferred_abandon (deferred);

		http_route_stats_timed_out (stats);
	}

	return answers;

}

bool http_receive_is_guarded (const HttpReceive *http_receive) {

	return http_receive->deferred && http_receive->deferred->guarded;

}

void http_receive_guard_end (const HttpReceive *http_receive) {

	// its loop does not answer it anymore, if it has not done it
	const bool claimed = http_deferred_output_claim (http_receive->deferred, HTTP_DEFERRED_OUTPUT_WRITER);
	if (!claimed && !http_receive->deferred->guard_stopped) {
		http_route_stats_timed_out_end (http_receive->deferred->stats);
	}

	(void) http_receive_deferred_complete (http_receive);

}

#pragma endregion

#pragma region events

void http_deferred_events_set (HttpDeferred *deferred, struct HttpEventStream *events) {

	deferred->deadline = 0;
	deferred->events = events;

	__atomic_store_n (&deferred->output, HTTP_DEFERRED_OUTPUT_EVENTS, __ATOMIC_SEQ_CST);

}

bool http_deferred_has_events (const HttpDeferred *deferred) {

	return deferred->events != NULL;

}

#pragma endregion

#pragma region waiter

static u64 http_deferred_waiter_now (const HttpDeferred *deferred) {

	(void) deferred;

	return event_clock_milliseconds ();

}

// the thread that waits ends the request
static void http_deferred_waiter_complete (HttpDeferred *deferred) {

	HttpDeferredWaiter *waiter = (HttpDeferredWaiter *) deferred->owner;

	(void) pthread_mutex_lock (&waiter->mutex);

	waiter->completed = true;
	(void) pthread_cond_signal (&waiter->cond);

	(void) pthread_mutex_unlock (&waiter->mutex);

}

static const HttpDeferredTransport http_deferred_waiter_transport = {
	http_deferred_waiter_now, http_deferred_waiter_complete, NULL
};

void http_deferred_waiter_begin (HttpDeferredWaiter *waiter, HttpReceive *http_receive) {

	http_deferred_init (&waiter->deferred, &http_deferred_waiter_transport, waiter);

	waiter->completed = false;

	http_receive->deferred = &waiter->deferred;

}

static bool http_deferred_waiter_answer (const HttpDeferred *deferred, Socket *socket, const u32 timeout) {

	struct iovec part = http_deferred_unavailable_part (deferred);

	struct timespec deadline = { 0, 0 };
	socket_deadline_create_milliseconds (&deadline, timeout);

	size_t sent = 0;
	int error = 0;
	const u8 failed = socket_send_vector_until (socket, &part, 1, 0, &deadline, &sent, &error);

	socket_end_writes (socket);

	return !failed;

}

// the client of an abandoned request is answered, or cut in the middle of the response that a thread writes
static void http_deferred_waiter_abandoned (
	const HttpDeferred *deferred, const HttpReceive *http_receive, const bool answers, const bool stops
) {

	HttpCerver *http_cerver = http_receive->http_cerver;
	Socket *socket = http_receive->cr->connection->socket;

	CERVER_STATS_ADD (http_cerver->n_deferred_abandoned, 1);

	bool answered = false;
	if (http_receive->http2) answered = http2_stream_abandoned (http_receive->http2, answers);
	else if (answers) {
		answered = http_deferred_waiter_answer (
			deferred, socket, stops ? HTTP_DEFERRED_STOP_MILLISECONDS : http_response_send_timeout (http_receive)
		);
	}
	else http_deferred_cut (deferred, socket);

	if (answered) CERVER_STATS_ADD (http_cerver->n_responses_by_status[HTTP_STATUS_SERVICE_UNAVAILABLE], 1);

}

// what the time, the client and the cerver say of a request that waits
static void http_deferred_waiter_check (HttpDeferred *deferred, const HttpReceive *http_receive) {

	const bool stops = http_cerver_drain_is_expired (http_receive->http_cerver);
	const bool expired = deferred->deadline && (event_clock_milliseconds () >= deferred->deadline);

	// a client that left before its deadline can be seen in the same tick
	if (deferred->callback && http_deferred_is_pending (deferred) && http_receive_socket_is_gone (http_receive)) {
		http_deferred_notify (deferred, HTTP_DEFERRED_ABANDON_CLIENT);
	}

	if ((stops || expired) && http_deferred_abandon (deferred)) {
		// the one that is told can not start its response anymore
		const bool answers = http_deferred_output_claim (deferred, HTTP_DEFERRED_OUTPUT_CERVER);

		// a client that reads slowly can take the time of a response to get its answer: the notice does not wait for it
		http_deferred_notify (deferred, stops ? HTTP_DEFERRED_ABANDON_STOP : HTTP_DEFERRED_ABANDON_TIMEOUT);

		http_deferred_waiter_abandoned (deferred, http_receive, answers, stops);
	}

}

static u64 http_deferred_waiter_tick (const HttpDeferred *deferred) {

	const u64 tick = event_clock_milliseconds () + HTTP_DEFERRED_WAIT_TICK;

	return (http_deferred_is_pending (deferred) && deferred->deadline && (deferred->deadline < tick)) ?
		deferred->deadline : tick;

}

static void http_deferred_waiter_cond_init (pthread_cond_t *cond) {

	pthread_condattr_t attributes;

	(void) pthread_condattr_init (&attributes);
	(void) pthread_condattr_setclock (&attributes, CLOCK_MONOTONIC);

	(void) pthread_cond_init (cond, &attributes);

	(void) pthread_condattr_destroy (&attributes);

}

// the checks run without the mutex: they write to the client and call the application
static void http_deferred_waiter_wait (HttpDeferredWaiter *waiter, const HttpReceive *http_receive) {

	(void) pthread_mutex_lock (&waiter->mutex);

	while (!waiter->completed) {
		struct timespec until = { 0, 0 };
		(void) event_clock_deadline_timespec (http_deferred_waiter_tick (&waiter->deferred), &until);

		(void) pthread_cond_timedwait (&waiter->cond, &waiter->mutex, &until);

		if (!waiter->completed) {
			(void) pthread_mutex_unlock (&waiter->mutex);

			http_deferred_waiter_check (&waiter->deferred, http_receive);

			(void) pthread_mutex_lock (&waiter->mutex);
		}
	}

	(void) pthread_mutex_unlock (&waiter->mutex);

}

// waits for a request that was deferred
static void http_deferred_waiter_run (HttpDeferredWaiter *waiter, HttpReceive *http_receive) {

	HttpDeferred *deferred = &waiter->deferred;

	(void) pthread_mutex_init (&waiter->mutex, NULL);
	http_deferred_waiter_cond_init (&waiter->cond);

	if (http_deferred_wait (deferred)) {
		http_deferred_waiter_wait (waiter, http_receive);

		http_receive_dispatch_end (http_receive);
	}

	// it was completed before its handler returned
	else {
		http_deferred_notice_close (deferred);

		http_receive_dispatch_end (http_receive);

		http_deferred_ended (http_receive->http_cerver);
	}

	(void) pthread_cond_destroy (&waiter->cond);
	(void) pthread_mutex_destroy (&waiter->mutex);

}

void http_deferred_waiter_end (HttpDeferredWaiter *waiter, HttpReceive *http_receive) {

	if (http_receive_is_deferred (http_receive)) http_deferred_waiter_run (waiter, http_receive);

	http_receive->deferred = NULL;

}

#pragma endregion
