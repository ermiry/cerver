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

#include <cerver/http/core/admin.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/metric.h>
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

// they are created once, and the cerver releases them
static HttpMetric *orders_paid = NULL;
static HttpMetric *orders_failed = NULL;
static HttpMetric *queue_size = NULL;
static HttpMetric *order_amount = NULL;

// GET /api/orders/pay
void pay_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	(void) request;

	// one of each 4 orders fails
	const bool failed = !(rand () % 4);

	http_metric_add (failed ? orders_failed : orders_paid, 1);
	http_metric_observe (order_amount, rand () % 200);
	http_metric_set (queue_size, rand () % 10);

	(void) http_response_send (failed ? bad_request_error : oki_doki, http_receive);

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

	cerver_log_debug ("The metrics of an application Example");
	printf ("\n");

	web_cerver = cerver_create_web ("metrics-cerver", 8080, 10);
	if (web_cerver) {
		/*** cerver configuration ***/
		cerver_set_alias (web_cerver, "metrics");

		cerver_set_thpool_n_threads (web_cerver, 4);
		cerver_set_handler_type (web_cerver, CERVER_HANDLER_TYPE_THREADS);

		cerver_set_reusable_address_flags (web_cerver, true);

		/*** web cerver configuration ***/
		HttpCerver *http_cerver = (HttpCerver *) web_cerver->cerver_data;

		// GET /api/cerver/metrics
		http_cerver_enable_admin_routes (http_cerver, true);

		orders_paid = http_cerver_metric_counter (http_cerver, "orders_total", "The orders.", "status", "paid");
		orders_failed = http_cerver_metric_counter (http_cerver, "orders_total", "The orders.", "status", "failed");
		queue_size = http_cerver_metric_gauge (http_cerver, "queue_size", "The orders that wait.", NULL, NULL);

		const double bounds[] = { 10, 50, 100 };
		order_amount = http_cerver_metric_histogram (
			http_cerver, "order_amount", "The amount of the orders.", NULL, NULL,
			bounds, sizeof (bounds) / sizeof (double)
		);

		HttpGroup *api = http_cerver_group_create (http_cerver, "api");

		// GET /api/orders/pay
		(void) http_group_get (api, "orders/pay", pay_handler);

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
