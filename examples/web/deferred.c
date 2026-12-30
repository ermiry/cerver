#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <pthread.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>

#include <cerver/utils/log.h>

// the seconds that a report takes, and the milliseconds that a client waits for it
#define REPORT_SECONDS				2
#define REPORT_TIMEOUT				5000

static Cerver *web_cerver = NULL;

static HttpResponse *busy_error = NULL;

// a report that is made by its own thread, while its request waits without one
typedef struct Report {

	const HttpReceive *http_receive;

	// nobody waits for the report anymore
	bool cancelled;

	// the thread and the notice of the request, the last one releases it
	int references;

} Report;

#pragma region end

// correctly closes any on-going server and process when quitting the appplication
static void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

#pragma endregion

#pragma region report

static void report_release (void *report_ptr) {

	Report *report = (Report *) report_ptr;

	if (!__atomic_sub_fetch (&report->references, 1, __ATOMIC_ACQ_REL)) free (report);

}

// the client left, its time ended or the cerver stops: it only tells the thread of the report, that still completes
// the request
static void report_abandoned (const HttpDeferredAbandon reason, void *report_ptr) {

	(void) reason;

	__atomic_store_n (&((Report *) report_ptr)->cancelled, true, __ATOMIC_RELEASE);

}

// makes the report and answers its request: a request that was deferred is always completed, once
static void *report_make (void *report_ptr) {

	Report *report = (Report *) report_ptr;

	for (unsigned int step = 0; (step < REPORT_SECONDS) && !__atomic_load_n (&report->cancelled, __ATOMIC_ACQUIRE); step++) {
		(void) sleep (1);
	}

	if (!__atomic_load_n (&report->cancelled, __ATOMIC_ACQUIRE)) {
		(void) http_response_json_msg_send (report->http_receive, HTTP_STATUS_OK, "The report is ready!");
	}

	// from here the receive is not valid
	(void) http_receive_complete (report->http_receive);

	report_release (report);

	return NULL;

}

// the request waits for its report: without a thread for it, it is answered now
static void report_start (const HttpReceive *http_receive, Report *report) {

	report->http_receive = http_receive;
	report->references = 2;

	if (http_receive_defer_with (http_receive, report_abandoned, report, report_release)) {
		free (report);

		(void) http_response_send (busy_error, http_receive);
	}

	else {
		pthread_t thread;
		if (!pthread_create (&thread, NULL, report_make, report)) (void) pthread_detach (thread);

		else {
			(void) http_response_send (busy_error, http_receive);
			(void) http_receive_complete (http_receive);

			report_release (report);
		}
	}

}

#pragma endregion

#pragma region routes

// GET /
static void main_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "Deferred responses example!");

}

// GET /report
// the thread of the handler is free while the report is made: two threads serve any number of reports
static void report_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	Report *report = (Report *) calloc (1, sizeof (Report));
	if (report) report_start (http_receive, report);
	else (void) http_response_send (busy_error, http_receive);

}

#pragma endregion

#pragma region start

static void web_cerver_configure (void) {

	// the requests only wait without a thread with event loops
	cerver_set_handler_type (web_cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_thpool_n_threads (web_cerver, 2);
	cerver_set_reusable_address_flags (web_cerver, true);

	HttpCerver *http_cerver = (HttpCerver *) web_cerver->cerver_data;

	http_cerver_set_keep_alive (http_cerver, true);
	http_cerver_set_deferred_timeout (http_cerver, REPORT_TIMEOUT);

	// GET /
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "/", main_handler));

	// GET /report
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "report", report_handler));

	busy_error = http_response_json_error (HTTP_STATUS_SERVICE_UNAVAILABLE, "Try again later!");

}

int main (void) {

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();

	cerver_log_debug ("Deferred Responses Example");

	web_cerver = cerver_create_web ("web-cerver", 8080, CERVER_DEFAULT_CONNECTION_QUEUE);
	if (web_cerver) {
		web_cerver_configure ();

		if (cerver_start (web_cerver)) cerver_log_error ("Failed to start %s!", web_cerver->info->name);

		(void) cerver_teardown (web_cerver);

		http_response_delete (busy_error);
	}

	else {
		cerver_log_error ("Failed to create cerver!");
	}

	cerver_end ();

	return 0;

}

#pragma endregion
