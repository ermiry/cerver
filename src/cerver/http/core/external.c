#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/context.h"
#include "cerver/http/core/external.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pool.h"
#include "cerver/http/responses/response.h"

struct HttpExternalQueue {

	pthread_mutex_t mutex;

	// a request arrived, or the queue was closed
	pthread_cond_t arrived;
	// a queue that is being drained has no more requests, and no thread is in what goes before the handler of one
	pthread_cond_t emptied;

	struct HttpConnection *head;
	struct HttpConnection *tail;

	unsigned int count;
	unsigned int size;

	// the threads that took a request and are in its authentication or its middlewares: they use its loop, and until
	// its response is deferred nothing else says that the request is with them
	unsigned int taking;

	// the requests that entered
	u64 total;

	bool closed;

};

// the thread is inside cerver_http_pool_take (), and the request that its handler left to it
static __thread bool external_taking = false;
static __thread CerverHttpContext *external_context = NULL;

#pragma region queue

// the waits use the clock of the event loops
static unsigned int http_external_condition_init (pthread_cond_t *condition) {

	pthread_condattr_t attributes;

	unsigned int errors = pthread_condattr_init (&attributes) ? 1 : 0;
	if (!errors) {
		errors |= pthread_condattr_setclock (&attributes, CLOCK_MONOTONIC) ? 1 : 0;
		errors |= pthread_cond_init (condition, &attributes) ? 1 : 0;

		(void) pthread_condattr_destroy (&attributes);
	}

	return errors;

}

// both or none of them
static unsigned int http_external_conditions_init (HttpExternalQueue *queue) {

	unsigned int errors = http_external_condition_init (&queue->arrived);
	if (!errors) {
		errors = http_external_condition_init (&queue->emptied);
		if (errors) (void) pthread_cond_destroy (&queue->arrived);
	}

	return errors;

}

HttpExternalQueue *http_external_queue_create (void) {

	HttpExternalQueue *queue = (HttpExternalQueue *) calloc (1, sizeof (HttpExternalQueue));
	if (queue) {
		queue->size = HTTP_EXTERNAL_DEFAULT_QUEUE_SIZE;

		(void) pthread_mutex_init (&queue->mutex, NULL);

		if (http_external_conditions_init (queue)) {
			(void) pthread_mutex_destroy (&queue->mutex);

			free (queue);
			queue = NULL;
		}
	}

	return queue;

}

void http_external_queue_delete (HttpExternalQueue *queue) {

	if (queue) {
		(void) pthread_cond_destroy (&queue->arrived);
		(void) pthread_cond_destroy (&queue->emptied);
		(void) pthread_mutex_destroy (&queue->mutex);

		free (queue);
	}

}

void http_external_queue_set_size (HttpExternalQueue *queue, const unsigned int size) {

	(void) pthread_mutex_lock (&queue->mutex);

	queue->size = size ? size : HTTP_EXTERNAL_DEFAULT_QUEUE_SIZE;

	(void) pthread_mutex_unlock (&queue->mutex);

}

// with the mutex of the queue
static void http_external_queue_emptied (HttpExternalQueue *queue) {

	if (queue->closed && !queue->count && !queue->taking) (void) pthread_cond_broadcast (&queue->emptied);

}

// with the mutex of the queue
static void http_external_queue_unlink (HttpExternalQueue *queue, HttpConnection *connection) {

	if (connection->external_prev) connection->external_prev->external_next = connection->external_next;
	else queue->head = connection->external_next;

	if (connection->external_next) connection->external_next->external_prev = connection->external_prev;
	else queue->tail = connection->external_prev;

	connection->external_prev = NULL;
	connection->external_next = NULL;
	connection->external_queued = false;

	queue->count -= 1;

	http_external_queue_emptied (queue);

}

// returns 0 when the queue took the request, 1 without a place
static unsigned int http_external_queue_add (HttpExternalQueue *queue, HttpConnection *connection) {

	unsigned int retval = 1;

	(void) pthread_mutex_lock (&queue->mutex);

	if (!queue->closed && (queue->count < queue->size)) {
		connection->external_prev = queue->tail;
		connection->external_next = NULL;
		connection->external_queued = true;

		if (queue->tail) queue->tail->external_next = connection;
		else queue->head = connection;

		queue->tail = connection;
		queue->count += 1;
		queue->total += 1;

		(void) pthread_cond_signal (&queue->arrived);

		retval = 0;
	}

	(void) pthread_mutex_unlock (&queue->mutex);

	return retval;

}

bool http_external_queue_remove (HttpExternalQueue *queue, struct HttpConnection *connection) {

	(void) pthread_mutex_lock (&queue->mutex);

	const bool removed = connection->external_queued;
	if (removed) http_external_queue_unlink (queue, connection);

	(void) pthread_mutex_unlock (&queue->mutex);

	return removed;

}

unsigned int http_external_queue_count (HttpExternalQueue *queue) {

	(void) pthread_mutex_lock (&queue->mutex);

	const unsigned int count = queue->count;

	(void) pthread_mutex_unlock (&queue->mutex);

	return count;

}

u64 http_external_queue_total (HttpExternalQueue *queue) {

	(void) pthread_mutex_lock (&queue->mutex);

	const u64 total = queue->total;

	(void) pthread_mutex_unlock (&queue->mutex);

	return total;

}

unsigned int http_external_queue_taking (HttpExternalQueue *queue) {

	(void) pthread_mutex_lock (&queue->mutex);

	const unsigned int taking = queue->taking;

	(void) pthread_mutex_unlock (&queue->mutex);

	return taking;

}

static unsigned int http_external_queue_size (HttpExternalQueue *queue) {

	(void) pthread_mutex_lock (&queue->mutex);

	const unsigned int size = queue->size;

	(void) pthread_mutex_unlock (&queue->mutex);

	return size;

}

bool http_external_queue_is_full (HttpExternalQueue *queue) {

	(void) pthread_mutex_lock (&queue->mutex);

	const bool full = queue->closed || (queue->count >= queue->size);

	(void) pthread_mutex_unlock (&queue->mutex);

	return full;

}

// waits for a request until the deadline; http_external_queue_taken () goes after what is before its handler
static CerverHttpTake http_external_queue_take (
	HttpExternalQueue *queue, HttpConnection **connection, const struct timespec *until
) {

	CerverHttpTake retval = CERVER_HTTP_TAKE_REQUEST;

	(void) pthread_mutex_lock (&queue->mutex);

	int error = 0;
	while (!queue->head && !queue->closed && (error != ETIMEDOUT)) {
		error = pthread_cond_timedwait (&queue->arrived, &queue->mutex, until);
	}

	*connection = queue->head;

	if (queue->head) {
		queue->taking += 1;

		http_external_queue_unlink (queue, queue->head);
	}

	else retval = queue->closed ? CERVER_HTTP_TAKE_CLOSED : CERVER_HTTP_TAKE_TIMEOUT;

	(void) pthread_mutex_unlock (&queue->mutex);

	return retval;

}

// the thread does not use the loop of the request anymore, or the loop counts it as a deferred one
static void http_external_queue_taken (HttpExternalQueue *queue) {

	(void) pthread_mutex_lock (&queue->mutex);

	queue->taking -= 1;

	http_external_queue_emptied (queue);

	(void) pthread_mutex_unlock (&queue->mutex);

}

// with the mutex of the queue: waits until its requests were taken and are with their handlers
static void http_external_queue_drain_wait (HttpExternalQueue *queue, const u64 deadline) {

	struct timespec value = { 0, 0 };
	const struct timespec *until = event_clock_deadline_timespec (deadline, &value);

	int error = 0;
	while ((queue->count || queue->taking) && (error != ETIMEDOUT)) {
		error = until ?
			pthread_cond_timedwait (&queue->emptied, &queue->mutex, until) :
			pthread_cond_wait (&queue->emptied, &queue->mutex);
	}

}

// with the mutex of the queue: the loop of each request that is left answers it with 503
static unsigned int http_external_queue_drop (HttpExternalQueue *queue) {

	unsigned int dropped = 0;

	while (queue->head) {
		HttpConnection *connection = queue->head;

		http_external_queue_unlink (queue, connection);

		http_connection_work_dropped (connection);

		dropped += 1;
	}

	return dropped;

}

unsigned int http_external_queue_drain (
	HttpExternalQueue *queue, const bool run_queued, const u64 deadline
) {

	(void) pthread_mutex_lock (&queue->mutex);

	queue->closed = true;
	(void) pthread_cond_broadcast (&queue->arrived);

	unsigned int left = run_queued ? 0 : http_external_queue_drop (queue);

	http_external_queue_drain_wait (queue, deadline);

	left += http_external_queue_drop (queue) + queue->taking;

	(void) pthread_mutex_unlock (&queue->mutex);

	return left;

}

#pragma endregion

#pragma region dispatcher

static unsigned int event_dispatcher_external_submit (
	EventDispatcher *dispatcher, struct HttpConnection *connection
) {

	return http_external_queue_add ((HttpExternalQueue *) dispatcher->data, connection);

}

// the handlers of the WebSockets are not requests: they never run in an external pool
static unsigned int event_dispatcher_external_submit_owner (
	EventDispatcher *dispatcher, void *owner,
	void (*work) (void *owner), void (*dropped) (void *owner)
) {

	(void) dispatcher;
	(void) owner;
	(void) work;
	(void) dropped;

	return 1;

}

static bool event_dispatcher_external_is_full (const EventDispatcher *dispatcher) {

	return http_external_queue_is_full ((HttpExternalQueue *) dispatcher->data);

}

void event_dispatcher_external (EventDispatcher *dispatcher, HttpExternalQueue *queue) {

	dispatcher->submit = event_dispatcher_external_submit;
	dispatcher->submit_owner = event_dispatcher_external_submit_owner;
	dispatcher->is_full = event_dispatcher_external_is_full;
	dispatcher->data = queue;
	// the threads of the application are not known: a connection of HTTP/2 has its share of the places of the queue
	dispatcher->n_threads = http_external_queue_size (queue);
	dispatcher->in_loop = false;

}

#pragma endregion

#pragma region take

// the request is left to the thread that is taking it; outside of an external pool nobody would complete it
void cerver_http_pool_take_handler (CerverHttpContext *context) {

	if (external_taking && !cerver_http_context_defer (context)) {
		external_context = context;
	}

	else {
		(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_SERVER_ERROR);
	}

}

// runs what goes before the handler of a request: its authentication and its middlewares can answer it
static CerverHttpContext *http_external_work (HttpConnection *connection) {

	external_taking = true;
	external_context = NULL;

	http_connection_work (connection);

	external_taking = false;

	return external_context;

}

CerverHttpTake cerver_http_pool_take (
	HttpPool *pool, CerverHttpContext **context, const unsigned int milliseconds
) {

	CerverHttpTake retval = CERVER_HTTP_TAKE_CLOSED;

	if (context) *context = NULL;

	if (pool && pool->external && context) {
		HttpExternalQueue *queue = pool->external;

		const u64 deadline = event_clock_milliseconds () + milliseconds;

		struct timespec value = { 0, 0 };
		const struct timespec *until = event_clock_deadline_timespec (deadline, &value);

		do {
			HttpConnection *connection = NULL;

			retval = http_external_queue_take (queue, &connection, until);

			if (connection) {
				*context = http_external_work (connection);

				http_external_queue_taken (queue);
			}
		} while (
			(retval == CERVER_HTTP_TAKE_REQUEST) && !*context && (event_clock_milliseconds () < deadline)
		);

		// the last one was answered before its handler, and there is no time for another
		if ((retval == CERVER_HTTP_TAKE_REQUEST) && !*context) retval = CERVER_HTTP_TAKE_TIMEOUT;
	}

	return retval;

}

#pragma endregion
