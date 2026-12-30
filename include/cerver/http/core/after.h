/**
 * @file cerver/http/core/after.h
 * @brief The works that run after the response of a request, in a pool of their own.
 */

#ifndef _CERVER_HTTP_CORE_AFTER_H_
#define _CERVER_HTTP_CORE_AFTER_H_

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_after Works after the response
 * @ingroup http_core
 * @brief What a request leaves to be done once its client has its response: a notice, a counter, a log.
 *
 * **It is not a durable queue:** the works live in the memory of the process and they are lost when it ends without
 * a teardown. What can not be lost goes to a queue outside of the process before the response is sent.
 *
 * The works run in threads that only run them, so they never take the ones of the requests. They work with every
 * handler type.
 * @{
 */

/**
 * @brief The threads that run the works, when http_cerver_set_after_pool () does not say another number.
 *
 * @since 2.2
 */
#define HTTP_AFTER_DEFAULT_THREADS				2

/**
 * @brief The works that can wait at the same time, when http_cerver_set_after_pool () does not say another number.
 *
 * @since 2.2
 */
#define HTTP_AFTER_DEFAULT_MAX_JOBS				1024

/**
 * @brief The most works that can wait at the same time, a greater number is this one.
 *
 * @since 2.2
 */
#define HTTP_AFTER_MAX_JOBS						(1u << 20)

/**
 * @brief The works that a request can ask for.
 *
 * @since 2.2
 */
#define HTTP_AFTER_MAX_JOBS_BY_REQUEST			8

/**
 * @brief A work that runs after the response of a request.
 *
 * @param[in] data what http_receive_after () got. It never uses the request: neither its values, its body, the
 * files that it did not keep, nor its connection
 * @warning It can not call cerver_teardown (), that waits for it.
 * @since 2.2
 */
typedef void (*HttpAfterWork) (void *data);

/**
 * @brief Releases the data of a work.
 *
 * @param[in] data what http_receive_after () got
 * @note It runs in the thread of the work, after it; the data of a work that a stop discarded is released by the
 * thread that discards it. A work that completes a deferred request (http_receive_complete ()) completes it here when
 * it did not run, or its cerver waits for that request.
 * @since 2.2
 */
typedef void (*HttpAfterDelete) (void *data);

/**
 * @brief Asks for a work that runs once the request ended, without making its client wait.
 *
 * It starts when the request ends: its handler and its middlewares returned, or it was completed when it was deferred,
 * and cerver has its whole response. It also runs when the response was an error or the client left. In HTTP/2 the last
 * bytes of the response can still wait for a client that reads slowly.
 *
 * A request that opens a stream of live events (http_event_stream_open ()) starts the works that it asked for before when
 * its stream opens, and it can not ask for more. From that call their data is only of them: they run, and release it,
 * while the handler and the middlewares of the request still do.
 *
 * The works of a request run in order, one after another; the ones of different requests do not have one.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] work the work
 * @param[in] delete_data releases the data, it can be NULL
 * @param[in] data the data of the work, it can be NULL; it never points to something of the request
 * @return 0 when the work was taken: the data is of cerver, that releases it exactly once, after its
 * work; 1 when it was not, and the data is still of the caller: a NULL receive or work, a request that has not
 * reached its middlewares (its authentication), a WebSocket, a stream of live events, a request with
 * #HTTP_AFTER_MAX_JOBS_BY_REQUEST works, a pool that is full, a cerver whose drain is over, or no memory or threads for it
 * @threadsafety Only the thread that has the request can call it: the one of its handler or, once it gave a deferred
 * request to another thread, only that one, before it completes the request.
 * @warning The work of a deferred request can not be what completes it: it does not start until the request ends.
 * @note The work has its place from this call: a deferred request that is never completed keeps it.
 * @since 2.2
 */
CERVER_EXPORT u8 http_receive_after (
	const HttpReceive *http_receive,
	HttpAfterWork work, HttpAfterDelete delete_data, void *data
);

/**
 * @brief Sets the pool of the works that run after the responses, whose threads start with the cerver: one that can
 * not start them does not start.
 *
 * Without this call they start with the first work, and a cerver that never asks for one has no threads for them.
 *
 * @param[in,out] http_cerver the HttpCerver, before it starts: later it changes nothing
 * @param[in] n_threads the threads, 0 for #HTTP_AFTER_DEFAULT_THREADS
 * @param[in] max_jobs the works that can wait at the same time, the ones of the requests that have not ended too; 0
 * for #HTTP_AFTER_DEFAULT_MAX_JOBS, #HTTP_AFTER_MAX_JOBS at most
 * @note A cerver that stops runs them with the time of its drain, with any CerverDrainPolicy, and then with its grace;
 * the ones that did not start when its last seconds come are discarded, so the ones that run can end: they have up to
 * 2 seconds more than the grace. With a drain timeout of 0 it waits for all of them. A cerver that stops does not have live
 * events: what a work publishes by then reaches nobody.
 * @since 2.2
 */
CERVER_EXPORT void http_cerver_set_after_pool (
	HttpCerver *http_cerver, const unsigned int n_threads, const unsigned int max_jobs
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
