#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/stats.h>
#include <cerver/http/requests/body.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>
#include <cerver/utils/utils.h>

// the endpoints of this cerver take the body of their requests while it arrives, so a body of many GB does not
// need its size in memory: in the event loop, piece by piece, or in a thread of a pool that waits for each one

// curl -T big.file -X POST http://127.0.0.1:8080/body/loop
// curl -T big.file -X POST http://127.0.0.1:8080/body/pool

#define BODY_PORT						8080

#define BODY_THPOOL_THREADS				4

// the most that each request can send, and the milliseconds that its body can go without moving
#define BODY_MAX_SIZE					((size_t) 16 << 30)
#define BODY_TIMEOUT					30000

#define BODY_READ_SIZE					16384
#define BODY_ANSWER_SIZE				64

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

// what a request keeps while its body arrives: its bytes and their sum
typedef struct Upload {

	size_t length;
	unsigned int sum;

} Upload;

static void upload_add (Upload *upload, const void *piece, const size_t length) {

	const unsigned char *bytes = (const unsigned char *) piece;

	for (size_t idx = 0; idx < length; idx++) upload->sum += bytes[idx];

	upload->length += length;

}

static void upload_answer (CerverHttpContext *context, const Upload *upload) {

	char answer[BODY_ANSWER_SIZE] = { 0 };
	const int length = snprintf (answer, BODY_ANSWER_SIZE, "%zu bytes, sum %u\n", upload->length, upload->sum);

	(void) cerver_http_response_send_text (context, answer, (size_t) length);

}

// each piece of the body, in the event loop of the request: it must not wait.
// Something that is slower than the client pauses the body with cerver_http_request_body_pause (), and resumes it
// from any thread. The last event always comes, once: the request is completed and its data is released there
static void loop_body (
	CerverHttpContext *context, const CerverHttpBodyEvent event,
	const void *piece, const size_t length, void *data
) {

	Upload *upload = (Upload *) data;

	if (event == CERVER_HTTP_BODY_EVENT_PIECE) {
		upload_add (upload, piece, length);
	}

	else {
		if (event == CERVER_HTTP_BODY_EVENT_END) upload_answer (context, upload);

		else {
			cerver_log_warning ("The body did not end: %s", cerver_http_body_event_string (event));

			(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_BAD_REQUEST);
		}

		(void) cerver_http_context_complete (context);

		free (upload);
	}

}

// POST /body/loop
void loop_handler (CerverHttpContext *context) {

	Upload *upload = (Upload *) calloc (1, sizeof (Upload));

	// a request without a body has nothing to receive
	if (!upload || cerver_http_request_body_receive (context, loop_body, upload)) {
		free (upload);

		(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_BAD_REQUEST);
	}

}

// POST /body/pool
// the same in a thread of the pool: it waits for each part of the body
void pool_handler (CerverHttpContext *context) {

	Upload upload = { 0, 0 };

	char *buffer = (char *) malloc (BODY_READ_SIZE);

	ssize_t bytes = buffer ? cerver_http_request_body_read (context, buffer, BODY_READ_SIZE) : -1;
	while (bytes > 0) {
		upload_add (&upload, buffer, (size_t) bytes);

		bytes = cerver_http_request_body_read (context, buffer, BODY_READ_SIZE);
	}

	if (!bytes) upload_answer (context, &upload);

	else {
		cerver_log_warning ("The body did not end: %s", strerror (errno));

		(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_BAD_REQUEST);
	}

	free (buffer);

}

static void body_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "/body");

	cerver_http_group_set_body_streaming (group, true);
	cerver_http_group_set_max_body_size (group, BODY_MAX_SIZE);

	// POST /body/loop
	(void) cerver_http_group_post (group, "loop", loop_handler);

	// POST /body/pool
	CerverHttpEndpoint *pool_endpoint = cerver_http_group_post (group, "pool", pool_handler);
	cerver_http_endpoint_set_pool (pool_endpoint, HTTP_POOL_DEFAULT_NAME);

}

#pragma endregion

#pragma region start

int main (int argc, char **argv) {

	(void) argc;
	(void) argv;

	// register to the quit signal
	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	printf ("\n");
	cerver_version_print_full ();
	printf ("\n");

	cerver_log_debug ("Body By Pieces Web Cerver Example");
	printf ("\n");

	web_cerver = cerver_create_web ("body-cerver", BODY_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);

	if (web_cerver) {
		/*** cerver configuration ***/
		cerver_set_alias (web_cerver, "body");

		cerver_set_thpool_n_threads (web_cerver, BODY_THPOOL_THREADS);

		cerver_set_reusable_address_flags (web_cerver, true);

		/*** web cerver configuration ***/
		CerverHttp *http_cerver = cerver_http_get (web_cerver);

		cerver_http_set_request_timeout_milliseconds (http_cerver, BODY_TIMEOUT);

		body_routes (http_cerver);

		if (!cerver_start (web_cerver)) {
			finish ();
		}

		else {
			cerver_log_error ("Failed to start %s!", web_cerver->info->name);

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
