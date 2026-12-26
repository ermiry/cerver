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

#include <cerver/http/core/handler.h>
#include <cerver/http/core/health.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limiter.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/stats.h>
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
	http_cerver_all_stats_print ((HttpCerver *) web_cerver->cerver_data);
	cerver_log_line_break ();
	(void) cerver_teardown (web_cerver);

}

#pragma endregion

#pragma region routes

// GET /api/fast
void fast_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	(void) request;

	(void) http_response_send (oki_doki, http_receive);

}

// GET /api/images/slow
void slow_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	(void) request;

	const struct timespec work = { 2, 0 };
	(void) nanosleep (&work, NULL);

	(void) http_response_send (oki_doki, http_receive);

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

	cerver_log_debug ("Limits for each client, health checks and static files Example");
	printf ("\n");

	web_cerver = cerver_create_web ("limits-cerver", 8080, 10);
	if (web_cerver) {
		/*** cerver configuration ***/
		cerver_set_alias (web_cerver, "limits");

		cerver_set_thpool_n_threads (web_cerver, 4);
		cerver_set_handler_type (web_cerver, CERVER_HANDLER_TYPE_THREADS);

		cerver_set_reusable_address_flags (web_cerver, true);

		/*** web cerver configuration ***/
		HttpCerver *http_cerver = (HttpCerver *) web_cerver->cerver_data;

		// GET /health and GET /ready, answered also when every thread is busy
		(void) http_cerver_set_health_listener (http_cerver, "127.0.0.1", 8081);

		// the hidden files, like .env, are never served
		HttpStaticPath *files = http_cerver_static_path_add (http_cerver, "./examples/web/public");
		http_static_path_set_hidden_files (files, false);

		// 5 requests per second for each client, with bursts of 10
		HttpLimiter *clients = http_cerver_limiter_create (http_cerver, "clients");
		http_limiter_set_rate (clients, 5, 1000, 10);
		http_cerver_set_limiter (http_cerver, clients);

		// the images take only 2 of the 4 threads
		HttpLimiter *heavy = http_cerver_limiter_create (http_cerver, "images");
		http_limiter_set_max_concurrent (heavy, 2);

		HttpGroup *api = http_cerver_group_create (http_cerver, "api");

		// GET /api/fast
		(void) http_group_get (api, "fast", fast_handler);

		HttpGroup *images = http_group_create (api, "images");
		http_group_set_limiter (images, heavy);

		// GET /api/images/slow
		(void) http_group_get (images, "slow", slow_handler);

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
