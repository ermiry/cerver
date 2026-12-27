/**
 * @internal
 * @file cerver/http/core/external.h
 * @brief The queue of a pool without threads of its own: the threads of the application take its requests.
 */

#ifndef _CERVER_HTTP_CORE_EXTERNAL_H_
#define _CERVER_HTTP_CORE_EXTERNAL_H_

#include <stdbool.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

struct HttpConnection;

/** @internal @brief The requests that can wait in the queue of an external pool that set no size. */
#define HTTP_EXTERNAL_DEFAULT_QUEUE_SIZE		(1 << 10)

/** @internal @brief The seconds that a request waits in the queue of an external pool that set no timeout. */
#define HTTP_EXTERNAL_DEFAULT_QUEUE_TIMEOUT		(1 << 5)

/** @internal @brief The requests that wait for a thread of the application, in the order that they arrived. */
typedef struct HttpExternalQueue HttpExternalQueue;

/**
 * @internal
 * @brief Creates a queue.
 *
 * @return the queue, NULL without memory
 */
CERVER_HIDDEN HttpExternalQueue *http_external_queue_create (void);

/**
 * @internal
 * @brief Releases a queue, once the threads that were taking from it left.
 *
 * @param[in] queue the queue, it can be NULL
 */
CERVER_HIDDEN void http_external_queue_delete (HttpExternalQueue *queue);

/**
 * @internal
 * @brief Sets the requests that can wait in a queue.
 *
 * @param[in,out] queue the queue
 * @param[in] size the requests, 0 for #HTTP_EXTERNAL_DEFAULT_QUEUE_SIZE
 */
CERVER_HIDDEN void http_external_queue_set_size (HttpExternalQueue *queue, const unsigned int size);

/**
 * @internal
 * @brief Takes a request out of a queue because nobody took it in time.
 *
 * @param[in,out] queue the queue
 * @param[in,out] connection the connection of the request
 * @retval true the request was waiting, and it is of the caller now
 * @retval false a thread already took it, or the drain did
 */
CERVER_HIDDEN bool http_external_queue_remove (HttpExternalQueue *queue, struct HttpConnection *connection);

/**
 * @internal
 * @brief Returns the requests that wait in a queue.
 *
 * @param[in] queue the queue
 * @return the requests
 */
CERVER_PRIVATE unsigned int http_external_queue_count (HttpExternalQueue *queue);

/**
 * @internal
 * @brief Returns the requests that entered a queue since it was created.
 *
 * @param[in] queue the queue
 * @return the requests
 */
CERVER_HIDDEN u64 http_external_queue_total (HttpExternalQueue *queue);

/**
 * @internal
 * @brief Returns the threads that are in what goes before the handler of a request that they took.
 *
 * @param[in] queue the queue
 * @return the threads
 */
CERVER_HIDDEN unsigned int http_external_queue_taking (HttpExternalQueue *queue);

/**
 * @internal
 * @brief Returns whether a queue has no place for a request, or takes no more.
 *
 * @param[in] queue the queue
 * @return true without a place
 */
CERVER_HIDDEN bool http_external_queue_is_full (HttpExternalQueue *queue);

/**
 * @internal
 * @brief Closes a queue: it takes no more requests, the ones that it has are given to the threads that take them
 * until the deadline, and the ones that are left are dropped. It also waits for the threads that are in what goes
 * before the handler of a request.
 *
 * @param[in,out] queue the queue
 * @param[in] run_queued false to drop the ones that wait at once
 * @param[in] deadline the milliseconds of event_clock_milliseconds (), 0 for no limit
 * @return the requests that were dropped, and the threads that did not end in time
 */
CERVER_HIDDEN unsigned int http_external_queue_drain (
	HttpExternalQueue *queue, const bool run_queued, const u64 deadline
);

/**
 * @internal
 * @brief Sets a dispatcher that gives the jobs to a queue.
 *
 * @param[out] dispatcher the dispatcher
 * @param[in] queue the queue, it must outlive the dispatcher
 */
CERVER_HIDDEN void event_dispatcher_external (EventDispatcher *dispatcher, HttpExternalQueue *queue);

#ifdef __cplusplus
}
#endif

#endif
