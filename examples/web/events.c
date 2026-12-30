#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include <cerver/types/string.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/events.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>

#include <cerver/utils/log.h>

#define EVENTS_PAGE					"./examples/web/public/events.html"

// the messages that the application remembers: cerver does not keep the ones that were published
#define MESSAGES_SIZE				256
#define MESSAGE_LENGTH				512
#define MESSAGE_ID_SIZE				24

// the milliseconds that a client has to take what it missed
#define MESSAGES_TIMEOUT			10000

static Cerver *web_cerver = NULL;

static HttpResponse *busy_error = NULL;
static HttpResponse *bad_error = NULL;

// it takes the place of the database of an application
static char messages[MESSAGES_SIZE][MESSAGE_LENGTH];
static unsigned long messages_last = 0;
static pthread_mutex_t messages_mutex = PTHREAD_MUTEX_INITIALIZER;

// an application makes the name of the channel with what the session of the request says, like its organization
static const char messages_channel[] = "messages";

#pragma region end

// correctly closes any on-going server and process when quitting the appplication
static void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

#pragma endregion

#pragma region messages

// saves a message and then publishes it: with both inside of the mutex, the events have the order of their ids
// with many replicas of the service, each one publishes the ids that it gets from the others (like with Redis)
static HttpEventPublish message_publish (HttpCerver *http_cerver, const String *text, unsigned int *streams) {

	char id[MESSAGE_ID_SIZE];

	(void) pthread_mutex_lock (&messages_mutex);

	messages_last += 1;
	char *message = messages[messages_last % MESSAGES_SIZE];
	(void) snprintf (message, MESSAGE_LENGTH, "%s", text->str);
	(void) snprintf (id, MESSAGE_ID_SIZE, "%lu", messages_last);

	const HttpEvent event = { .name = "message", .id = id, .data = message, .length = strlen (message) };
	const HttpEventPublish result = http_cerver_events_publish (http_cerver, messages_channel, &event, streams);

	(void) pthread_mutex_unlock (&messages_mutex);

	return result;

}

// gets the message after an id, or the oldest one that is left; returns false when there is none
static bool message_next (unsigned long *last, char *message) {

	(void) pthread_mutex_lock (&messages_mutex);

	const bool found = (*last < messages_last);
	if (found) {
		const unsigned long oldest = (messages_last > MESSAGES_SIZE) ? (messages_last - MESSAGES_SIZE + 1) : 1;

		*last = (*last < oldest) ? oldest : (*last + 1);
		(void) memcpy (message, messages[*last % MESSAGES_SIZE], MESSAGE_LENGTH);
	}

	(void) pthread_mutex_unlock (&messages_mutex);

	return found;

}

// sends an event, waiting for the client when its queue is full
static HttpEventSend message_send (HttpEventStream *stream, const HttpEvent *event) {

	HttpEventSend result = http_event_stream_send (stream, event);
	while ((result == HTTP_EVENT_SEND_FULL) && !http_event_stream_wait (stream, MESSAGES_TIMEOUT)) {
		result = http_event_stream_send (stream, event);
	}

	return result;

}

// what the client missed since its last id
static bool messages_missed_send (HttpEventStream *stream) {

	const char *last_id = http_event_stream_get_last_id (stream);
	unsigned long last = last_id ? strtoul (last_id, NULL, 10) : 0;

	HttpEventSend result = HTTP_EVENT_SEND_TAKEN;
	char message[MESSAGE_LENGTH];

	while ((result == HTTP_EVENT_SEND_TAKEN) && message_next (&last, message)) {
		char id[MESSAGE_ID_SIZE];
		(void) snprintf (id, MESSAGE_ID_SIZE, "%lu", last);

		const HttpEvent event = { .name = "message", .id = id, .data = message, .length = strlen (message) };
		result = message_send (stream, &event);
	}

	return result == HTTP_EVENT_SEND_TAKEN;

}

#pragma endregion

#pragma region routes

// GET /
static void main_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_send_file (http_receive, HTTP_STATUS_OK, EVENTS_PAGE);

}

// GET /events
// the order is what loses nothing: first the channel, then what the client missed, and then it is ready
static void events_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (http_receive);
	if (stream) {
		// without its channel, or without all that it missed, it is closed and the client connects again
		if (http_event_stream_join (stream, messages_channel) || !messages_missed_send (stream)) {
			http_event_stream_close (stream);
		}

		else (void) http_event_stream_ready (stream);
	}

	else (void) http_response_send (busy_error, http_receive);

}

// POST /messages
static void message_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	unsigned int streams = 0;

	if (!request->body || !request->body->len || (request->body->len >= MESSAGE_LENGTH)) {
		(void) http_response_send (bad_error, http_receive);
	}

	else if (message_publish (http_receive->http_cerver, request->body, &streams) != HTTP_EVENT_PUBLISH_TAKEN) {
		(void) http_response_send (bad_error, http_receive);
	}

	else {
		char json[MESSAGE_LENGTH];
		(void) snprintf (json, sizeof (json), "{\"streams\": %u}", streams);
		(void) http_response_json_custom_send (http_receive, HTTP_STATUS_OK, json);
	}

}

#pragma endregion

#pragma region start

static void web_cerver_configure (void) {

	// the streams only wait without a thread with event loops
	cerver_set_handler_type (web_cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_thpool_n_threads (web_cerver, 4);
	cerver_set_reusable_address_flags (web_cerver, true);

	HttpCerver *http_cerver = (HttpCerver *) web_cerver->cerver_data;

	http_cerver_set_keep_alive (http_cerver, true);

	// GET /
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "/", main_handler));

	// GET /events
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "events", events_handler));

	// POST /messages
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_POST, "messages", message_handler));

	busy_error = http_response_json_error (HTTP_STATUS_SERVICE_UNAVAILABLE, "Try again later!");
	bad_error = http_response_json_error (HTTP_STATUS_BAD_REQUEST, "Bad message!");

}

int main (void) {

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();

	cerver_log_debug ("Live Events Example");

	web_cerver = cerver_create_web ("web-cerver", 8080, CERVER_DEFAULT_CONNECTION_QUEUE);
	if (web_cerver) {
		web_cerver_configure ();

		if (cerver_start (web_cerver)) cerver_log_error ("Failed to start %s!", web_cerver->info->name);

		(void) cerver_teardown (web_cerver);

		http_response_delete (busy_error);
		http_response_delete (bad_error);
	}

	cerver_end ();

	return 0;

}
