/**
 * @file http/core/deferred.h
 * @internal
 * @brief A request whose handler deferred its response: who completes it, its deadline and its event loop race, and
 * its state decides who owns the request. Never installed.
 */

#ifndef _CERVER_HTTP_CORE_DEFERRED_H_
#define _CERVER_HTTP_CORE_DEFERRED_H_

#include <stdbool.h>

#include <pthread.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"

/**
 * @internal
 * @brief The milliseconds that the 503 of an abandoned request has to leave when its cerver stops.
 *
 * @since 2.2
 */
#define HTTP_DEFERRED_STOP_MILLISECONDS			1000

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Where a deferred request is; every change is one atomic exchange, and only who wins it touches the request.
 *
 * @since 2.2
 */
typedef enum HttpDeferredState {

	/** @internal @brief The response is not deferred: the request ends when its handler returns. */
	HTTP_DEFERRED_STATE_NONE			= 0,
	/** @internal @brief The handler deferred its response and it has not returned. */
	HTTP_DEFERRED_STATE_ASKED			= 1,
	/** @internal @brief The handler returned, the request waits without a thread. */
	HTTP_DEFERRED_STATE_WAITING			= 2,
	/** @internal @brief It was completed before its handler returned, whose thread ends the request. */
	HTTP_DEFERRED_STATE_COMPLETED		= 3,
	/** @internal @brief Nobody completed it in time: its client was answered or cut, its memory waits. */
	HTTP_DEFERRED_STATE_ABANDONED		= 4,
	/** @internal @brief The thread that completed it runs what follows its handler. */
	HTTP_DEFERRED_STATE_COMPLETING		= 5

} HttpDeferredState;

/**
 * @internal
 * @brief Who writes the response of a deferred request, the first one that takes it.
 *
 * @since 2.2
 */
typedef enum HttpDeferredOutput {

	/** @internal @brief Nobody started to write it. */
	HTTP_DEFERRED_OUTPUT_FREE			= 0,
	/** @internal @brief The application. */
	HTTP_DEFERRED_OUTPUT_WRITER			= 1,
	/** @internal @brief Cerver, that answered an abandoned request with 503. */
	HTTP_DEFERRED_OUTPUT_CERVER			= 2,
	/**
	 * @internal
	 * @brief A stream of live events (http_event_stream_open ()): no other response is written.
	 *
	 * @since 2.2
	 */
	HTTP_DEFERRED_OUTPUT_EVENTS			= 3,
	/**
	 * @internal
	 * @brief Nobody started to write it, and the time of its endpoint can still end it: the loop of a guarded request
	 * takes it from here for cerver, also when it stops, so a handler that defers it leaves that time with one exchange.
	 *
	 * @since 2.4
	 */
	HTTP_DEFERRED_OUTPUT_GUARDED		= 4

} HttpDeferredOutput;

/**
 * @internal
 * @brief The notice of an abandoned request: it runs once at most, and its data is released once, by the last one
 * that uses it.
 *
 * @since 2.2
 */
typedef enum HttpDeferredNotice {

	/** @internal @brief There is no notice, or it can not run anymore. */
	HTTP_DEFERRED_NOTICE_NONE			= 0,
	/** @internal @brief It has not run. */
	HTTP_DEFERRED_NOTICE_ARMED			= 1,
	/** @internal @brief It is running. */
	HTTP_DEFERRED_NOTICE_RUNNING		= 2,
	/** @internal @brief It ran, its data waits for who completes the request. */
	HTTP_DEFERRED_NOTICE_RAN			= 3,
	/** @internal @brief The request was completed while it runs: who runs it releases its data. */
	HTTP_DEFERRED_NOTICE_CLOSED			= 4

} HttpDeferredNotice;

/**
 * @internal
 * @brief How a call that completes a request ended.
 *
 * @since 2.2
 */
typedef enum HttpDeferredCompletion {

	/** @internal @brief The request was not deferred, or it was already completed. */
	HTTP_DEFERRED_COMPLETION_NONE		= 0,
	/** @internal @brief Its handler has not returned: the thread of the handler ends the request. */
	HTTP_DEFERRED_COMPLETION_EARLY		= 1,
	/** @internal @brief The caller ends the request. */
	HTTP_DEFERRED_COMPLETION_TAKEN		= 2,
	/** @internal @brief The caller ends the request, that was already abandoned. */
	HTTP_DEFERRED_COMPLETION_LATE		= 3

} HttpDeferredCompletion;

struct HttpDeferred;
struct HttpEventStream;

/**
 * @internal
 * @brief What depends on where a deferred request waits.
 *
 * @since 2.2
 */
typedef struct HttpDeferredTransport {

	/** @internal @brief The milliseconds of the clock of its deadline. */
	u64 (*now) (const struct HttpDeferred *deferred);
	/** @internal @brief Ends a request, in the thread that completed it. */
	void (*complete) (struct HttpDeferred *deferred);
	/**
	 * @internal
	 * @brief Gives the time of a request to its loop, in the thread that is going to run its handler; NULL without a
	 * loop that can answer it meanwhile.
	 *
	 * @since 2.4
	 */
	void (*guard) (struct HttpDeferred *deferred);

} HttpDeferredTransport;

/**
 * @internal
 * @brief The deferral of a request, in the memory of its connection, of its stream, or of the stack of the thread
 * that waits for it; a zeroed one is not deferred.
 *
 * @since 2.2
 */
typedef struct HttpDeferred {

	/** @internal @brief A HttpDeferredState, atomic. */
	unsigned int state;
	/** @internal @brief A HttpDeferredOutput, atomic. */
	unsigned int output;
	/** @internal @brief A HttpDeferredNotice, atomic. */
	unsigned int notice;
	/** @internal @brief The request was completed after it was abandoned; atomic. */
	bool abandoned;
	/** @internal @brief Its response is a stream that only ends with its connection; atomic. */
	bool open_ended;

	/**
	 * @internal
	 * @brief Cerver deferred the request, not its handler: its loop has the time of its endpoint while the handler runs
	 * (http_endpoint_set_timeout_answer ()), whose thread completes it when it returns. Only the thread of the handler
	 * reads it, until it defers its response: the loop has a mark of its own, and it only reads this one after it
	 * abandoned the request, when the handler can not defer it anymore.
	 *
	 * @since 2.4
	 */
	bool guarded;
	/**
	 * @internal
	 * @brief The loop already has the owner of the request, because it was guarded; of the thread of the handler.
	 *
	 * @since 2.4
	 */
	bool attached;
	/**
	 * @internal
	 * @brief When the time of the endpoint of a guarded request ends; of its loop, #deadline can change meanwhile.
	 *
	 * @since 2.4
	 */
	u64 guard_deadline;
	/**
	 * @internal
	 * @brief The stats of the endpoint of a guarded request: its loop can not read them from the receive, that the
	 * thread of the handler can reset meanwhile.
	 *
	 * @since 2.4
	 */
	struct _HttpRouteStats *stats;
	/**
	 * @internal
	 * @brief The client of a guarded request was answered, or cut, because its cerver stops: it is not one of the
	 * requests whose time ended. The loop writes it before it takes the output, that the thread of the handler reads first.
	 *
	 * @since 2.4
	 */
	bool guard_stopped;

	/** @internal @brief The request is a HEAD, written before another thread has the deferral. */
	bool head;

	/** @internal @brief When the wait ends, in the clock of its transport; 0 without a limit. */
	u64 deadline;

	/** @internal @brief The callback of the notice. */
	HttpDeferredAbandoned callback;
	/** @internal @brief Passed to #callback. */
	void *args;
	/** @internal @brief Releases #args. */
	void (*delete_args) (void *args);

	/** @internal @brief Tells the loop that the request waits. */
	EventTask wait_task;
	/**
	 * @internal
	 * @brief Tells the loop that the handler of the request runs, before #wait_task if it defers its response.
	 *
	 * @since 2.4
	 */
	EventTask guard_task;
	/** @internal @brief Tells the loop that the request was completed; both go through the same queue, in order. */
	EventTask complete_task;

	/**
	 * @internal
	 * @brief The live events that answer the request, that end it; NULL for any other response.
	 *
	 * @since 2.2
	 */
	struct HttpEventStream *events;

	/** @internal @brief Where it waits. */
	const HttpDeferredTransport *transport;
	/** @internal @brief The connection, the stream or the waiter of the request. */
	void *owner;

} HttpDeferred;

/**
 * @internal
 * @brief Prepares the deferral of the requests of an owner.
 *
 * @param[out] deferred the deferral
 * @param[in] transport where its requests wait
 * @param[in] owner the owner
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_init (
	HttpDeferred *deferred, const HttpDeferredTransport *transport, void *owner
);

/**
 * @internal
 * @brief The request ended, the next one of its owner is not deferred.
 *
 * @param[in,out] deferred the deferral, without another thread that uses it
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_clear (HttpDeferred *deferred);

/**
 * @internal
 * @brief Returns whether the request was completed before its handler returned: the thread of the handler ends it.
 *
 * @param[in] deferred the deferral
 * @since 2.2
 */
CERVER_HIDDEN bool http_deferred_is_completed (const HttpDeferred *deferred);

/**
 * @internal
 * @brief A deferred request ended; the last thing that its thread does with the cerver, that waits for it to end.
 *
 * @param[in,out] http_cerver the cerver of the request
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_ended (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Sets the request whose handler runs in this thread, the only one that can defer its response.
 *
 * @param[in] http_receive the receive, NULL for none
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_set_handled (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Returns whether the handler of the request can defer its response now.
 *
 * @param[in] http_receive the receive, it can be NULL
 * @since 2.2
 */
CERVER_HIDDEN bool http_receive_can_defer (const HttpReceive *http_receive);

/**
 * @internal
 * @brief The deferred request is answered with live events: it has no deadline of its own, nothing else is written and
 * the application does not complete it.
 *
 * @param[in,out] deferred the deferral, in the thread of the handler
 * @param[in] events the stream
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_events_set (HttpDeferred *deferred, struct HttpEventStream *events);

/** @internal @brief Returns whether the request is answered with live events. */
CERVER_HIDDEN bool http_deferred_has_events (const HttpDeferred *deferred);

/**
 * @internal
 * @brief Completes a deferred request like http_receive_complete (), also one that is answered with live events.
 *
 * @param[in] http_receive the receive
 * @return 0 when it was completed, 1 when it was not deferred, was already completed or was abandoned
 * @since 2.2
 */
CERVER_HIDDEN u8 http_receive_deferred_complete (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Leaves the time of a request to its loop before its middlewares and its handler run, when its endpoint answers
 * the ones whose time ended (http_endpoint_set_timeout_answer ()).
 *
 * The thread ends a request that is guarded (http_receive_is_guarded ()) with http_receive_guard_end (), in place of the
 * end of any other one.
 *
 * @param[in] http_receive the receive, in the thread that handles it
 * @since 2.4
 */
CERVER_HIDDEN void http_receive_guard_start (const HttpReceive *http_receive);

/**
 * @internal
 * @brief The time of a guarded request ended: takes its response to answer it with 503, if nobody started it.
 *
 * @param[in,out] deferred the deferral, in the thread of its loop
 * @return true when the caller answers it, false for a response that is not cut or a handler that has just returned
 * @since 2.4
 */
CERVER_HIDDEN bool http_deferred_guard_expired (HttpDeferred *deferred);

/** @internal @brief Returns whether the loop has the time of the request while its handler runs. */
CERVER_HIDDEN bool http_receive_is_guarded (const HttpReceive *http_receive);

/**
 * @internal
 * @brief The handler of a guarded request returned: its thread ends the request, that is of its loop after this.
 *
 * @param[in] http_receive the receive
 * @since 2.4
 */
CERVER_HIDDEN void http_receive_guard_end (const HttpReceive *http_receive);

/** @internal @brief Returns whether nobody completed the request nor gave up on it. */
CERVER_HIDDEN bool http_deferred_is_pending (const HttpDeferred *deferred);

/** @internal @brief The state of a deferral. */
CERVER_HIDDEN HttpDeferredState http_deferred_get_state (const HttpDeferred *deferred);

/**
 * @internal
 * @brief Returns whether the response of a request was deferred and its request has not ended.
 *
 * @param[in] http_receive the receive
 * @return false also for a receive that can not defer
 * @since 2.2
 */
CERVER_HIDDEN bool http_receive_is_deferred (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Returns whether nobody completed a deferred request in time.
 *
 * @param[in] http_receive the receive
 * @return false also for a receive that can not defer
 * @since 2.2
 */
CERVER_HIDDEN bool http_receive_is_abandoned (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Takes the response of a deferred request, to write it.
 *
 * @param[in,out] deferred the deferral
 * @param[in] output who writes it
 * @return true when it is of the caller, also when it already was
 * @since 2.2
 */
CERVER_HIDDEN bool http_deferred_output_claim (HttpDeferred *deferred, const HttpDeferredOutput output);

/**
 * @internal
 * @brief Sets whether the end of the connection is the end of the response of a request: a stream without chunks that
 * started and has not ended. Nothing is done with a request that is not deferred.
 *
 * @param[in] http_receive the receive
 * @param[in] open_ended whether it is
 * @since 2.2
 */
CERVER_HIDDEN void http_receive_deferred_open_ended (const HttpReceive *http_receive, const bool open_ended);

/**
 * @internal
 * @brief Returns the 503 of an abandoned request, without its body for a HEAD.
 *
 * @param[in] deferred the deferral
 * @since 2.2
 */
CERVER_HIDDEN struct iovec http_deferred_unavailable_part (const HttpDeferred *deferred);

/**
 * @internal
 * @brief Resets the connection of a request, whose socket stays open until its owner closes it.
 *
 * @param[in,out] socket the socket of the connection
 * @retval 0 the connection was reset
 * @retval 1 it was not, or its socket was closed
 * @since 2.2
 */
CERVER_HIDDEN u8 http_deferred_reset (Socket *socket);

/**
 * @internal
 * @brief Works like http_receive_connection_cut () when the owner of the socket is another thread.
 *
 * @param[in,out] socket the socket of the connection
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_connection_cut (Socket *socket);

/**
 * @internal
 * @brief Ends the connection in the middle of the response that a thread writes: it is reset when its client would
 * take the end of the connection as the one of the response.
 *
 * @param[in] deferred the deferral
 * @param[in,out] socket the socket of the connection
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_cut (const HttpDeferred *deferred, Socket *socket);

/**
 * @internal
 * @brief The handler returned: its request waits for who completes it.
 *
 * @param[in,out] deferred the deferral
 * @return false when it was already completed, the caller ends the request
 * @since 2.2
 */
CERVER_HIDDEN bool http_deferred_wait (HttpDeferred *deferred);

/**
 * @internal
 * @brief Gives up on a request that waits.
 *
 * @param[in,out] deferred the deferral
 * @return false when it does not wait: its handler has not returned, or it was completed
 * @since 2.2
 */
CERVER_HIDDEN bool http_deferred_abandon (HttpDeferred *deferred);

/**
 * @internal
 * @brief Runs the notice of a request, once at most.
 *
 * @param[in,out] deferred the deferral; the caller is who ends it, so its memory is valid after the callback
 * @param[in] reason why
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_notify (HttpDeferred *deferred, const HttpDeferredAbandon reason);

/**
 * @internal
 * @brief The request was completed: its notice does not start anymore and its data is released, here or by the
 * notice that is running.
 *
 * @param[in,out] deferred the deferral
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_notice_close (HttpDeferred *deferred);

/**
 * @internal
 * @brief The deferral of a request that is handled by a thread that is only of its connection or of its stream, in its
 * stack: without an event loop that has the request, the thread waits for who completes it and then ends it.
 *
 * @since 2.2
 */
typedef struct HttpDeferredWaiter {

	/** @internal @brief The deferral. */
	HttpDeferred deferred;

	/** @internal @brief Protects #completed; it is only initialized when the thread waits. */
	pthread_mutex_t mutex;
	/** @internal @brief The request was completed, in the monotonic clock. */
	pthread_cond_t cond;
	/** @internal @brief Who completed the request does not use it anymore. */
	bool completed;

} HttpDeferredWaiter;

/**
 * @internal
 * @brief The requests of the receive can be deferred while its thread handles this one.
 *
 * @param[out] waiter the waiter, in the stack of the thread
 * @param[in,out] http_receive the receive
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_waiter_begin (HttpDeferredWaiter *waiter, HttpReceive *http_receive);

/**
 * @internal
 * @brief Waits until the request is completed, when its handler deferred it, and runs what follows its handler
 * (http_receive_dispatch_end ()).
 *
 * @param[in,out] waiter the waiter
 * @param[in,out] http_receive the receive
 * @since 2.2
 */
CERVER_HIDDEN void http_deferred_waiter_end (HttpDeferredWaiter *waiter, HttpReceive *http_receive);

#ifdef __cplusplus
}
#endif

#endif
