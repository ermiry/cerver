#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/after.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>

#include <cerver/utils/log.h>

// the seconds that a notice takes, that no client waits for
#define NOTICE_SECONDS				2

#define NOTICE_THREADS				2
#define NOTICE_MAX_JOBS				256

static Cerver *web_cerver = NULL;

static unsigned int last_order = 0;

// what a notice needs, copied: its request does not exist when it runs
typedef struct Notice {

	unsigned int order;

} Notice;

#pragma region end

// correctly closes any on-going server and process when quitting the appplication
static void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

#pragma endregion

#pragma region notice

static void notice_send (void *notice_ptr) {

	const Notice *notice = (const Notice *) notice_ptr;

	(void) sleep (NOTICE_SECONDS);

	cerver_log_success ("The notice of the order %u was sent!", notice->order);

}

// what can not be lost is not left here: it goes to a queue out of the process before the response
static void notice_ask (const HttpReceive *http_receive, const unsigned int order) {

	Notice *notice = (Notice *) malloc (sizeof (Notice));
	if (notice) {
		notice->order = order;

		// a work that was not taken leaves its data to the caller
		if (http_receive_after (http_receive, notice_send, free, notice)) {
			cerver_log_warning ("The notice of the order %u will not be sent", order);

			free (notice);
		}
	}

}

#pragma endregion

#pragma region routes

// GET /
static void main_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "Works after the responses example!");

}

// POST /orders
static void order_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	const unsigned int order = __atomic_add_fetch (&last_order, 1, __ATOMIC_RELAXED);

	notice_ask (http_receive, order);

	// the client does not wait for the notice
	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "The order was created!");

}

#pragma endregion

#pragma region start

static void web_cerver_configure (void) {

	cerver_set_handler_type (web_cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_thpool_n_threads (web_cerver, 2);
	cerver_set_reusable_address_flags (web_cerver, true);

	HttpCerver *http_cerver = (HttpCerver *) web_cerver->cerver_data;

	http_cerver_set_after_pool (http_cerver, NOTICE_THREADS, NOTICE_MAX_JOBS);

	// GET /
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "/", main_handler));

	// POST /orders
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_POST, "orders", order_handler));

}

int main (void) {

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();

	cerver_log_debug ("Works After The Responses Example");

	web_cerver = cerver_create_web ("web-cerver", 8080, CERVER_DEFAULT_CONNECTION_QUEUE);
	if (web_cerver) {
		web_cerver_configure ();

		if (cerver_start (web_cerver)) cerver_log_error ("Failed to start %s!", web_cerver->info->name);

		// the notices that were asked for are sent before it ends
		(void) cerver_teardown (web_cerver);
	}

	else {
		cerver_log_error ("Failed to create cerver!");
	}

	cerver_end ();

	return 0;

}

#pragma endregion
