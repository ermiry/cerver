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

#include <cerver/http/core/admin.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>

// the milliseconds that the cerver still runs after it is asked to stop: its balancer takes it out in that time
#define STOP_DELAY_MILLISECONDS			2000

// a request that waited for a thread more than this is answered with 503, and its handler does not run
#define QUEUE_TIMEOUT_MILLISECONDS		500

// the requests that can wait in the event loops for a place in the queue, the next ones get their 503 at once
#define MAX_PARKED						256

// the time of a report, from its last byte until its response starts
#define REPORT_TIMEOUT_MILLISECONDS		3000

#define REPORT_MESSAGE_SIZE				128
#define MICROSECONDS_PER_MILLISECOND	1000

static Cerver *web_cerver = NULL;

#pragma region end

// the first signal only tells that the cerver is leaving, a second one stops it at once
static void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

#pragma endregion

#pragma region routes

// GET /
static void main_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "Overload example!");

}

// GET /report
// a query that takes a second: it only gets the time that its request has left, what it waited in the queue is gone
static void report_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	const u64 left = http_receive_get_time_left (http_receive);

	if (left < 1000) {
		(void) http_response_json_error_send (http_receive, HTTP_STATUS_SERVICE_UNAVAILABLE, "No time left for the report!");
	}

	else {
		(void) usleep (1000 * MICROSECONDS_PER_MILLISECOND);

		char message[REPORT_MESSAGE_SIZE] = { 0 };
		(void) snprintf (message, sizeof (message), "The report had %lu ms", (unsigned long) left);

		(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, message);
	}

}

#pragma endregion

#pragma region start

static void web_cerver_configure (void) {

	cerver_set_handler_type (web_cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_thpool_n_threads (web_cerver, 2);
	cerver_set_reusable_address_flags (web_cerver, true);

	cerver_set_stop_delay (web_cerver, STOP_DELAY_MILLISECONDS);

	HttpCerver *http_cerver = (HttpCerver *) web_cerver->cerver_data;

	// GET /ready answers 503 as soon as the cerver is asked to stop
	http_cerver_set_ready_route (http_cerver, "/ready");

	// GET /cerver/metrics has a thread of its own: it is answered when the other ones are busy
	http_cerver_enable_admin_routes (http_cerver, true);

	http_cerver_set_queue_timeout (http_cerver, QUEUE_TIMEOUT_MILLISECONDS);
	http_pool_set_max_parked (http_cerver_pool_get_with_name (http_cerver, HTTP_POOL_DEFAULT_NAME), MAX_PARKED);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	(void) http_group_get (root, "", main_handler);

	http_endpoint_set_timeout (http_group_get (root, "report", report_handler), REPORT_TIMEOUT_MILLISECONDS);

}

int main (void) {

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();

	cerver_log_debug ("Overload & Stop Delay Example");

	web_cerver = cerver_create_web ("web-cerver", 8080, CERVER_DEFAULT_CONNECTION_QUEUE);
	if (web_cerver) {
		web_cerver_configure ();

		// with the stop delay it returns two seconds after the first signal
		if (cerver_start (web_cerver)) cerver_log_error ("Failed to start %s!", web_cerver->info->name);

		(void) cerver_teardown (web_cerver);
	}

	else {
		cerver_log_error ("Failed to create cerver!");
	}

	cerver_end ();

	return 0;

}

#pragma endregion
