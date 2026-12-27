#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>
#include <cerver/utils/utils.h>

// the requests of this cerver are handled by threads that cerver did not create, like the ones of another runtime:
// each one takes a request, answers it and completes it

#define EXTERNAL_PORT						8080

#define EXTERNAL_THREADS					4

// the milliseconds that a thread waits for a request before it can do something else
#define EXTERNAL_TAKE_TIMEOUT				1000

static const char *external_pool_name = { "external" };

Cerver *web_cerver = NULL;

// the signals only stop the cerver
void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

// GET /items/:id
static void external_item (CerverHttpContext *context) {

	const CerverHttpView id = cerver_http_request_param (context, "id");

	(void) cerver_http_response_send_text (context, id.data, id.length);

}

static void *external_worker (void *pool_ptr) {

	HttpPool *pool = (HttpPool *) pool_ptr;

	CerverHttpContext *context = NULL;
	CerverHttpTake result = CERVER_HTTP_TAKE_TIMEOUT;

	while ((result = cerver_http_pool_take (pool, &context, EXTERNAL_TAKE_TIMEOUT)) != CERVER_HTTP_TAKE_CLOSED) {
		if (result == CERVER_HTTP_TAKE_REQUEST) {
			external_item (context);

			(void) cerver_http_context_complete (context);
		}
	}

	return NULL;

}

static HttpPool *external_routes (CerverHttp *http_cerver) {

	HttpPool *pool = cerver_http_pool_create_external (http_cerver, external_pool_name);
	if (pool) {
		CerverHttpGroup *items = cerver_http_group_create (http_cerver, "/items");
		cerver_http_group_set_pool (items, external_pool_name);

		(void) cerver_http_group_get (items, ":id", cerver_http_pool_take_handler);
	}

	return pool;

}

static void external_run (HttpPool *pool) {

	pthread_t workers[EXTERNAL_THREADS];
	unsigned int n_workers = 0;

	while (
		(n_workers < EXTERNAL_THREADS)
		&& !pthread_create (&workers[n_workers], NULL, external_worker, pool)
	) {
		n_workers += 1;
	}

	if (cerver_start (web_cerver)) cerver_log_error ("Failed to start the cerver!");

	// the requests that wait are given to the workers, and then they find the pool closed
	(void) cerver_teardown (web_cerver);

	for (unsigned int idx = 0; idx < n_workers; idx++) (void) pthread_join (workers[idx], NULL);

	(void) cerver_http_pool_delete_external (pool);

}

int main (void) {

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);

	// a client that leaves is not an error of the process
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();

	web_cerver = cerver_create_web ("external", EXTERNAL_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	if (web_cerver) {
		HttpPool *pool = external_routes (cerver_http_get (web_cerver));

		if (pool) external_run (pool);
		else (void) cerver_teardown (web_cerver);
	}

	cerver_end ();

	return 0;

}
