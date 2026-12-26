#include <signal.h>
#include <stdbool.h>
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
#include <cerver/http/headers/header.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>
#include <cerver/utils/utils.h>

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

#define DOWNLOAD_ROWS			10
#define DOWNLOAD_ROW_SIZE		64

// no row fails
#define DOWNLOAD_COMPLETE		-1

// sends the rows of a csv, a row that can not be produced aborts the response:
// the client gets an error, and not a file that looks complete
static void download_send (CerverHttpContext *context, const int failed_row) {

	(void) cerver_http_response_set_header (context, HTTP_HEADER_CONTENT_TYPE, "text/csv");

	// a header that cerver does not know: nginx sends each piece when it arrives
	(void) cerver_http_response_add_header_with_name (context, "X-Accel-Buffering", "no");

	if (!cerver_http_response_stream_begin (context)) {
		bool failed = false;
		for (int row = 0; (row < DOWNLOAD_ROWS) && !failed; row++) {
			failed = (row == failed_row);

			char line[DOWNLOAD_ROW_SIZE] = { 0 };
			const int length = snprintf (line, DOWNLOAD_ROW_SIZE, "%d,row\n", row);
			if (!failed) (void) cerver_http_response_stream_write (context, line, (size_t) length);
		}

		if (failed) (void) cerver_http_response_stream_abort (context);
		else (void) cerver_http_response_stream_end (context);
	}

}

// GET /download/complete
void complete_handler (CerverHttpContext *context) {

	download_send (context, DOWNLOAD_COMPLETE);

}

// GET /download/failed
void failed_handler (CerverHttpContext *context) {

	download_send (context, DOWNLOAD_ROWS / 2);

}

#pragma endregion

#pragma region start

int main (void) {

	srand (time (NULL));

	// register to the quit signal
	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	printf ("\n");
	cerver_version_print_full ();
	printf ("\n");

	cerver_log_debug ("Downloads that can fail Example");
	printf ("\n");

	web_cerver = cerver_create_web ("download-cerver", 8080, 10);
	if (web_cerver) {
		/*** cerver configuration ***/
		cerver_set_alias (web_cerver, "download");

		cerver_set_thpool_n_threads (web_cerver, 4);

		cerver_set_reusable_address_flags (web_cerver, true);

		/*** web cerver configuration ***/
		CerverHttp *http_cerver = cerver_http_get (web_cerver);

		CerverHttpGroup *download = cerver_http_group_create (http_cerver, "download");

		// GET /download/complete
		(void) cerver_http_group_get (download, "complete", complete_handler);

		// GET /download/failed
		(void) cerver_http_group_get (download, "failed", failed_handler);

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
