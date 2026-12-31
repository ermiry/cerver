#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cerver/types/string.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/cache/cache.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/middleware.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>

// the memory of the answers, and the seconds that one is kept
#define BOARDS_CACHE_BYTES			(64 * 1024 * 1024)
#define BOARDS_CACHE_SECONDS		30

// the seconds that a board takes to be computed
#define BOARD_SECONDS				2

#define BOARD_TAG					"boards"
#define BOARD_MESSAGE_SIZE			128

// the header with the key of a partner, that cerver knows nothing of
#define REPORTS_KEY_NAME			"X-API-Key"
#define REPORTS_KEY_PREFIX			"partner-"

static Cerver *web_cerver = NULL;

static HttpCache *boards_cache = NULL;

static unsigned int boards_version = 0;

#pragma region end

// correctly closes any on-going server and process when quitting the appplication
static void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

#pragma endregion

#pragma region boards

// the organization of who asks, in this example the value of its Authorization header: an application takes it
// from the token of its request (http_request_get_decoded_data ())
static const char *board_organization (const HttpRequest *request) {

	const String *key = http_request_get_header (request, HTTP_HEADER_AUTHORIZATION);

	return key ? key->str : NULL;

}

// what separates an answer from another one: the board is the one of the organization of who asks, so the
// organization is a part of the key. Without it, an organization would get the board of another one
static bool board_scope (const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key) {

	(void) http_receive;

	const char *organization = board_organization (request);

	// a request without an organization is not kept: its handler answers it
	return organization && !http_cache_key_add_string (key, organization);

}

// GET /boards
// the first request of an organization takes its seconds, the next ones get its answer at once
static void boards_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	char message[BOARD_MESSAGE_SIZE];

	const char *organization = board_organization (request);

	if (organization) {
		// the answer leaves the cache when the boards change
		http_receive_add_cache_tag (http_receive, BOARD_TAG);

		(void) sleep (BOARD_SECONDS);

		(void) snprintf (
			message, sizeof (message), "The board of %s, version %u",
			organization, __atomic_load_n (&boards_version, __ATOMIC_RELAXED)
		);

		(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, message);
	}

	else {
		(void) http_response_json_error_send (http_receive, HTTP_STATUS_UNAUTHORIZED, "Who asks?");
	}

}

// POST /boards
// what changes the data invalidates its answers after the change was written
static void boards_update_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) __atomic_add_fetch (&boards_version, 1, __ATOMIC_RELAXED);

	http_cache_invalidate (boards_cache, BOARD_TAG);

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "The boards were updated!");

}

// GET /status
// the same answer for everyone
static void status_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "The boards work!");

}

// the key of the partner that asks, NULL without one that is valid
static const char *reports_key (const HttpRequest *request) {

	const char *key = http_request_get_custom_header (request, REPORTS_KEY_NAME);

	return (key && !strncmp (key, REPORTS_KEY_PREFIX, strlen (REPORTS_KEY_PREFIX))) ? key : NULL;

}

// only the partners get the reports: this middleware runs before the handler and before a kept answer, so a
// request that it refuses is refused also when the cache has the report of another one
static HttpMiddlewareResult reports_before (const HttpReceive *http_receive, const HttpRequest *request) {

	HttpMiddlewareResult result = HTTP_MIDDLEWARE_RESULT_CONTINUE;

	if (!reports_key (request)) {
		(void) http_response_json_error_send (http_receive, HTTP_STATUS_UNAUTHORIZED, "A key is needed!");

		result = HTTP_MIDDLEWARE_RESULT_STOP;
	}

	return result;

}

// the report is the one of the partner that asks, so its key is a part of the key of the answer. The middleware lets
// every partner through, and cerver does not know that they are different: with http_cache_scope_public () the
// first report that is kept would be the answer of all of them, and http_cache_scope_credentials () only reads
// the Authorization and the Cookie
static bool reports_scope (const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key) {

	(void) http_receive;

	const char *partner = reports_key (request);

	return partner && !http_cache_key_add_string (key, partner);

}

// GET /reports
// the report of the partner of the key
static void reports_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	char message[BOARD_MESSAGE_SIZE] = { 0 };
	(void) snprintf (message, BOARD_MESSAGE_SIZE, "The report of %s", reports_key (request));

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, message);

}

#pragma endregion

#pragma region start

static void web_cerver_configure (void) {

	// the answers are only kept with the event loops
	cerver_set_handler_type (web_cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_thpool_n_threads (web_cerver, 4);
	cerver_set_reusable_address_flags (web_cerver, true);

	HttpCerver *http_cerver = (HttpCerver *) web_cerver->cerver_data;

	boards_cache = http_cerver_create_cache (http_cerver, "boards", BOARDS_CACHE_BYTES);

	// the responses say X-Cache: hit or miss, and the age of the ones that were kept
	http_cache_set_header (boards_cache, true);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	// GET /boards
	HttpEndpoint *boards = http_group_get (root, "boards", boards_handler);
	(void) http_endpoint_set_cache (boards, boards_cache, BOARDS_CACHE_SECONDS, board_scope);

	// POST /boards
	(void) http_group_post (root, "boards", boards_update_handler);

	// GET /status
	HttpEndpoint *status = http_group_get (root, "status", status_handler);
	(void) http_endpoint_set_cache (status, boards_cache, BOARDS_CACHE_SECONDS, http_cache_scope_public);

	// GET /reports
	HttpEndpoint *reports = http_group_get (root, "reports", reports_handler);
	(void) http_endpoint_add_before (reports, reports_before);
	(void) http_endpoint_set_cache (reports, boards_cache, BOARDS_CACHE_SECONDS, reports_scope);

}

int main (void) {

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();

	cerver_log_debug ("Responses Cache Example");

	web_cerver = cerver_create_web ("web-cerver", 8080, CERVER_DEFAULT_CONNECTION_QUEUE);
	if (web_cerver) {
		web_cerver_configure ();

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
