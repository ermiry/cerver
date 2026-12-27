#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/stats.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>
#include <cerver/utils/utils.h>

#define UNKNOWN_TRACE					"unknown"

Cerver *web_cerver = NULL;

#pragma region end

// correctly closes any on-going server and process when quitting the appplication
void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

// the signals only stop the cerver, it is released when cerver_start () returns
static void finish (void) {

	cerver_stats_print (web_cerver, false, false);
	cerver_log_msg ("\nHTTP Cerver stats:\n");
	cerver_http_all_stats_print (cerver_http_get (web_cerver));
	cerver_log_line_break ();
	(void) cerver_teardown (web_cerver);

}

#pragma endregion

#pragma region routes

// GET /api/orders/:id
// the line of this message has the request_id and the trace_id, like the one of the request
void order_handler (CerverHttpContext *context) {

	const CerverHttpView trace_id = cerver_http_request_trace_id (context);

	cerver_log_warning (
		"The order is late, its trace is %.*s",
		(int) (trace_id.data ? trace_id.length : strlen (UNKNOWN_TRACE)), trace_id.data ? trace_id.data : UNKNOWN_TRACE
	);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

#pragma endregion

#pragma region start

int main (void) {

	srand (time (NULL));

	// register to the quit signal
	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	// before the first message, so each line of the output is JSON
	cerver_log_set_format (LOG_FORMAT_JSON);

	cerver_init ();

	cerver_version_print_full ();

	cerver_log_debug ("A log in JSON with the ids of each request Example");

	web_cerver = cerver_create_web ("log-cerver", 8080, 10);
	if (web_cerver) {
		/*** cerver configuration ***/
		cerver_set_alias (web_cerver, "log");

		cerver_set_thpool_n_threads (web_cerver, 4);

		cerver_set_reusable_address_flags (web_cerver, true);

		/*** web cerver configuration ***/
		CerverHttp *http_cerver = cerver_http_get (web_cerver);

		// the id of each request, and the trace of the ones that have a traceparent
		cerver_http_set_request_id (http_cerver, true);
		cerver_http_set_trace_context (http_cerver, true);

		CerverHttpGroup *api = cerver_http_group_create (http_cerver, "api");

		// GET /api/orders/:id
		(void) cerver_http_group_get (api, "orders/:id", order_handler);

		if (!cerver_start (web_cerver)) {
			finish ();
		}

		else {
			cerver_log_error (
				"Failed to start %s!",
				web_cerver->info->name
			);

			(void) cerver_teardown (web_cerver);
		}
	}

	else {
		cerver_log_error ("Failed to create cerver!");
	}

	cerver_end ();

	return 0;

}

#pragma endregion
