/**
 * @file http/core/works.h
 * @internal
 * @brief The works that run after the response of a request: their pool, the ones that a request keeps until it ends,
 * and the last step of the drain. Never installed.
 */

#ifndef _CERVER_HTTP_CORE_WORKS_H_
#define _CERVER_HTTP_CORE_WORKS_H_

#include <stdbool.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/after.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"

#include "cerver/threads/thpool.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief A work of a request, in the list of the ones that it asked for; the list runs in one job of the pool.
 *
 * @since 2.2
 */
typedef struct HttpAfterJob {

	/** @internal @brief The work. */
	HttpAfterWork work;
	/** @internal @brief Releases #data, it can be NULL. */
	HttpAfterDelete delete_data;
	/** @internal @brief The data of the work. */
	void *data;

	/** @internal @brief The pool that has its place. */
	struct HttpAfterPool *pool;

	/** @internal @brief The next work of the same request. */
	struct HttpAfterJob *next;

} HttpAfterJob;

/**
 * @internal
 * @brief What the works of a cerver did, for its metrics.
 *
 * @since 2.2
 */
typedef struct HttpAfterStats {

	/** @internal @brief The works that were taken and did not end. */
	unsigned int pending;
	/** @internal @brief The works that were taken. */
	size_t taken;
	/** @internal @brief The works that ran. */
	size_t completed;
	/** @internal @brief The works that a stop discarded. */
	size_t discarded;
	/** @internal @brief The works that were not taken, because the pool was full or had no memory or threads. */
	size_t rejected;

} HttpAfterStats;

/**
 * @internal
 * @brief Creates the pool of the works of an HTTP cerver, without its threads.
 *
 * @return the pool, NULL without memory
 * @since 2.2
 */
CERVER_HIDDEN struct HttpAfterPool *http_after_pool_create (void);

/**
 * @internal
 * @brief Ends the threads of the pool, waiting for the works that they run, and discards the ones that wait.
 *
 * @param[in,out] http_cerver the HTTP cerver
 * @since 2.2
 */
CERVER_HIDDEN void http_cerver_after_end (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Releases the pool of the works, after http_cerver_after_end ().
 *
 * @param[in,out] http_cerver the HTTP cerver
 * @since 2.2
 */
CERVER_HIDDEN void http_cerver_after_delete (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Starts the threads of a pool that was configured, when its cerver starts.
 *
 * @param[in,out] http_cerver the HTTP cerver
 * @return 0 on success, also when it was not configured; 1 on error, also without a pool
 * @since 2.2
 */
CERVER_HIDDEN unsigned int http_cerver_after_start (HttpCerver *http_cerver);

/**
 * @internal
 * @brief In the grace of the drain (http_cerver_drain_is_expired ()), waits for the works and discards the ones that did
 * not start when only its last part is left; before the grace it does nothing.
 *
 * It goes before the steps that wait for the deferred requests, the one of the thpool too: a work that is discarded can
 * complete one of them.
 *
 * @param[in] http_cerver the HTTP cerver, it can be NULL
 * @param[in] deadline when the grace ends, in event_clock_milliseconds ()
 * @since 2.2
 */
CERVER_HIDDEN void http_cerver_after_expire (const HttpCerver *http_cerver, const u64 deadline);

/**
 * @internal
 * @brief Waits for the works, the last step of the drain: every request can leave them until it ends. In its grace it
 * works like http_cerver_after_expire () and then waits for the ones that run, EVENT_LOOP_GROUP_REJECT_GRACE at least;
 * after it no other work is taken.
 *
 * @param[in] http_cerver the HTTP cerver, it can be NULL
 * @param[in] deadline when the wait ends, in event_clock_milliseconds (); #EVENT_LOOP_GROUP_NO_DEADLINE has no limit
 * @return true when none is left
 * @since 2.2
 */
CERVER_HIDDEN bool http_cerver_after_drain (const HttpCerver *http_cerver, const u64 deadline);

/**
 * @internal
 * @brief The cerver had works and all of them ended. In the grace of the drain they have more time than the other steps,
 * and they can complete the deferred requests that those steps did not see end.
 *
 * @param[in] http_cerver the HTTP cerver, it can be NULL
 * @return true when none is left of the ones that it took
 * @since 2.2
 */
CERVER_HIDDEN bool http_cerver_after_ended (const HttpCerver *http_cerver);

/**
 * @internal
 * @brief The works that were taken and did not end.
 *
 * @param[in] http_cerver the HTTP cerver, it can be NULL
 * @since 2.2
 */
CERVER_HIDDEN unsigned int http_cerver_after_pending (const HttpCerver *http_cerver);

/**
 * @internal
 * @brief Copies what the works did, and the stats of the thpool that runs them.
 *
 * @param[in] http_cerver the HTTP cerver
 * @param[out] stats the works
 * @param[out] thpool_stats the ones of the thpool, zeros before its threads start; its jobs are requests
 * @since 2.2
 */
CERVER_HIDDEN void http_cerver_after_stats (
	const HttpCerver *http_cerver, HttpAfterStats *stats, ThpoolStats *thpool_stats
);

/**
 * @internal
 * @brief Takes the works that a request asked for, it has none after it.
 *
 * @param[in,out] http_receive the receive
 * @return the first one, NULL without any
 * @since 2.2
 */
CERVER_HIDDEN HttpAfterJob *http_receive_after_take (HttpReceive *http_receive);

/**
 * @internal
 * @brief Gives the works of a request that ended to the threads; it does not wait and it takes no memory.
 *
 * The caller is still counted by a step of the drain before the one of the works.
 *
 * @param[in] jobs the works, NULL for none
 * @since 2.2
 */
CERVER_HIDDEN void http_after_submit (HttpAfterJob *jobs);

/**
 * @internal
 * @brief The request starts something that can last for hours, the stream of its live events: the works that it asked
 * for start now, and it can not ask for more.
 *
 * @param[in,out] http_receive the receive, in the thread of its handler
 * @since 2.2
 */
CERVER_HIDDEN void http_receive_after_start (HttpReceive *http_receive);

#ifdef __cplusplus
}
#endif

#endif
