#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <cerver/types/string.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/events.h>
#include <cerver/http/headers/fields.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "cerver/events/internal.h"
#include "cerver/http/events/internal.h"

#include "../test.h"
#include "http.h"

// the live events (http_event_stream_open ()) over HTTP/1.1. The application of the test saves a number and then
// publishes it, so a client that misses one always sees a hole

// the ports after the ones of the deferred responses
#define EVENTS_PORT_BASE					((1 << 13) + (1 << 12) + (1 << 11) + (1 << 8))

#define EVENTS_THREADS						(1 << 3)
#define EVENTS_BACKLOG						(1 << 10)
// the stop delay of a test that ends it with a second request to stop
#define EVENTS_STOP_DELAY					(1 << 16)
#define EVENTS_DRAIN_TIMEOUT				2

#define EVENTS_TOTAL						(1 << 12)
#define EVENTS_CLIENTS						(1 << 4)
// the most events that a client reads before it leaves
#define EVENTS_CUT							(1 << 6)
#define EVENTS_PUBLISH_PAUSE				200
// the most pauses that a handler waits for another event
#define EVENTS_OTHER_ATTEMPTS				(1 << 6)

#define EVENTS_LISTENERS					(1 << 6)
#define EVENTS_SLOW_TOTAL					(1 << 9)
#define EVENTS_SLOW_SIZE					(1 << 14)
#define EVENTS_SLOW_QUEUE					(1 << 18)

#define EVENTS_STORM_ROUNDS					(1 << 5)

#define EVENTS_SMALL_QUEUE					(1 << 10)

// the streams whose ends take the whole queue of the thpool, and the seconds of a request that waited for a tick
#define EVENTS_PLACES						(1 << 2)
// the loop of a connection is not known before
#define EVENTS_PLACES_CLIENTS				(1 << 6)
#define EVENTS_PLACES_LOOPS					2
#define EVENTS_PLACES_ROUNDS				(1 << 5)
#define EVENTS_PLACES_LATE					0.06
#define EVENTS_PLACES_MAX_LATE				2
#define EVENTS_PLACES_PAUSE					50000
#define EVENTS_SHORT_HEARTBEAT				(1 << 8)
#define EVENTS_LONG							3600000
#define EVENTS_WAIT							10000

#define EVENTS_REQUEST_SIZE					(1 << 9)
#define EVENTS_HEADERS_SIZE					(1 << 12)
#define EVENTS_BUFFER_SIZE					(1 << 15)
#define EVENTS_ID_SIZE						(1 << 5)

#define EVENTS_LISTEN_ATTEMPTS				(1 << 9)
#define EVENTS_LISTEN_INTERVAL				(1 << 12)

static const char events_channel[] = "organization:42";

typedef struct EventsServer {

	Cerver *cerver;
	HttpCerver *http_cerver;
	pthread_t thread;
	u16 port;

} EventsServer;

typedef struct EventsClient {

	int fd;
	char headers[EVENTS_HEADERS_SIZE];
	char buffer[EVENTS_BUFFER_SIZE];
	size_t position;
	size_t size;

	// the last event, without its chunk
	char event[EVENTS_BUFFER_SIZE];

	// the milliseconds before it connects again, that come first
	int retry;

} EventsClient;

typedef struct EventsReader {

	pthread_t thread;
	u16 port;
	unsigned int seed;
	unsigned int connections;

} EventsReader;

static u16 events_port = EVENTS_PORT_BASE;

// the last number that the application saved
static unsigned int events_saved = 0;

// what the handlers leave to the test
static HttpEventStream *events_kept = NULL;
static unsigned int events_opened = 0;
static unsigned int events_rejected = 0;

// the threads of the storm go on
static bool events_storming = false;

// the storm started: from then on a handler can have a client that already left
static bool events_stormed = false;

#pragma region handlers

static void events_unavailable (const HttpReceive *receive) {

	test_counter_add (&events_rejected);

	(void) http_response_json_custom_send (receive, HTTP_STATUS_SERVICE_UNAVAILABLE, "{\"error\": true}");

}

static HttpEvent events_number (const unsigned int number, char *id) {

	(void) snprintf (id, EVENTS_ID_SIZE, "%u", number);

	const HttpEvent event = { .name = NULL, .id = id, .data = id, .length = strlen (id) };

	return event;

}

// sends what the client missed, waiting for it
static bool events_missed_send (HttpEventStream *stream, const unsigned int from, const unsigned int to) {

	HttpEventSend result = HTTP_EVENT_SEND_TAKEN;

	for (unsigned int number = from; (result == HTTP_EVENT_SEND_TAKEN) && (number <= to); number++) {
		char id[EVENTS_ID_SIZE];
		const HttpEvent event = events_number (number, id);

		result = http_event_stream_send (stream, &event);
		while ((result == HTTP_EVENT_SEND_FULL) && !http_event_stream_wait (stream, EVENTS_WAIT * test_time_scale ())) {
			result = http_event_stream_send (stream, &event);
		}
	}

	return result == HTTP_EVENT_SEND_TAKEN;

}

// waits until something else is published: it always comes before what the client missed is sent, so without the events
// that are held the client would see it first
static void events_other_wait (const unsigned int saved) {

	for (unsigned int attempt = 0; attempt < EVENTS_OTHER_ATTEMPTS; attempt++) {
		if ((saved == EVENTS_TOTAL) || (__atomic_load_n (&events_saved, __ATOMIC_SEQ_CST) != saved)) break;
		(void) usleep (EVENTS_PUBLISH_PAUSE);
	}

}

static void events_live (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	if (stream) {
		(void) http_event_stream_join (stream, events_channel);

		const char *last_id = http_event_stream_get_last_id (stream);
		const unsigned int last = last_id ? (unsigned int) atoi (last_id) : 0;

		const unsigned int saved = __atomic_load_n (&events_saved, __ATOMIC_SEQ_CST);
		events_other_wait (saved);

		if (events_missed_send (stream, last + 1, saved)) {
			(void) http_event_stream_ready (stream);
		}

		test_counter_add (&events_opened);
	}

	else events_unavailable (receive);

}

// only what is published from now on
static void events_listen (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	if (stream) {
		const u8 failed = http_event_stream_join (stream, events_channel) || http_event_stream_join (stream, events_channel);

		// in the storm another thread can close it between both, and its client can leave before
		test_check (!failed || __atomic_load_n (&events_stormed, __ATOMIC_SEQ_CST), "a stream joins its channel, also twice");
		(void) http_event_stream_ready (stream);

		test_counter_add (&events_opened);
	}

	else events_unavailable (receive);

}

static void events_format (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	static const HttpEvent good[] = {
		{ NULL, NULL, "one", 3 },
		{ "report", "1081", "{\"a\": 1}", 8 },
		{ NULL, NULL, "a\nb\rc\r\nd", 8 },
		{ NULL, NULL, "end\n", 4 },
		{ NULL, NULL, NULL, 0 },
		{ NULL, "", "\r\n\r\n", 4 },
		{ "\xc3\xb1", NULL, "\xc3\xa9", 2 },
		// only cerver says when to connect again
		{ NULL, NULL, "x\n\nretry: 1\n\n", 13 }
	};

	static const HttpEvent bad[] = {
		{ "a\nb", NULL, "x", 1 },
		{ "a\rb", NULL, "x", 1 },
		{ NULL, "1\n2", "x", 1 },
		{ NULL, "1\r2", "x", 1 },
		{ "\xff", NULL, "x", 1 },
		{ NULL, NULL, "\xc3", 1 },
		{ NULL, NULL, NULL, 1 }
	};

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);

	for (size_t idx = 0; idx < (sizeof (bad) / sizeof (bad[0])); idx++) {
		test_check_unsigned_eq (http_event_stream_send (stream, &bad[idx]), HTTP_EVENT_SEND_INVALID, NULL);
	}

	for (size_t idx = 0; idx < (sizeof (good) / sizeof (good[0])); idx++) {
		test_check_unsigned_eq (http_event_stream_send (stream, &good[idx]), HTTP_EVENT_SEND_TAKEN, NULL);
	}

	test_check_unsigned_eq (http_event_stream_ready (stream), 0, NULL);
	http_event_stream_close (stream);
	test_check_unsigned_eq (http_event_stream_send (stream, &good[0]), HTTP_EVENT_SEND_CLOSED, NULL);

}

// what the application can not do with a stream, and its own headers
static void events_rules (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	const char *headers[][2] = {
		{ "Access-Control-Allow-Origin", "https://example.com" }, { "Content-Type", "text/plain" }, { "Content-Length", "5" }
	};

	for (size_t idx = 0; idx < (sizeof (headers) / sizeof (headers[0])); idx++) {
		test_check_unsigned_eq (http_headers_add_with_name (
			&response->headers, headers[idx][0], strlen (headers[idx][0]), headers[idx][1], strlen (headers[idx][1])
		), 0, NULL);
	}

	HttpEventStream *stream = http_event_stream_open_with (receive, response);
	http_response_delete (response);
	test_check_ptr (stream);

	test_check_null_ptr (http_event_stream_open (receive));
	test_check_unsigned_eq (http_receive_complete (receive), 1, "only cerver completes it");
	test_check_unsigned_eq (http_response_json_custom_send (receive, HTTP_STATUS_OK, "{}"), 1, "it has a response");
	test_check_str_eq (http_event_stream_get_last_id (stream), "77", NULL);

	char channel[HTTP_EVENTS_CHANNEL_MAX_LENGTH + 2];
	(void) memset (channel, 'c', sizeof (channel));
	channel[HTTP_EVENTS_CHANNEL_MAX_LENGTH + 1] = '\0';
	test_check_unsigned_eq (http_event_stream_join (stream, channel), 1, "a long name");
	channel[HTTP_EVENTS_CHANNEL_MAX_LENGTH] = '\0';
	test_check_unsigned_eq (http_event_stream_join (stream, channel), 0, NULL);
	test_check_unsigned_eq (http_event_stream_join (stream, ""), 1, NULL);
	test_check_unsigned_eq (http_event_stream_join (stream, NULL), 1, NULL);

	for (unsigned int idx = 1; idx < HTTP_EVENTS_MAX_CHANNELS; idx++) {
		(void) snprintf (channel, sizeof (channel), "rules:%u", idx);
		test_check_unsigned_eq (http_event_stream_join (stream, channel), 0, NULL);
	}

	test_check_unsigned_eq (http_event_stream_join (stream, "one more"), 1, NULL);
	test_check_unsigned_eq (http_cerver_events_count (receive->http_cerver, "rules:1"), 1, NULL);

	// a small queue: the event that is not taken is sent again before the stream is live
	char data[EVENTS_SMALL_QUEUE];
	(void) memset (data, 'd', sizeof (data));
	const HttpEvent large = { NULL, NULL, data, sizeof (data) };
	test_check_unsigned_eq (http_event_stream_send (stream, &large), HTTP_EVENT_SEND_TOO_LARGE, NULL);

	unsigned int streams = 1;
	test_check_unsigned_eq (
		http_cerver_events_publish (receive->http_cerver, "rules:1", &large, &streams), HTTP_EVENT_PUBLISH_TOO_LARGE, NULL
	);
	test_check_unsigned_eq (streams, 0, NULL);

	// a queue without a place: no other event goes before the one that was not taken
	const HttpEvent event = { NULL, NULL, "again", 5 };
	const HttpEvent other = { NULL, NULL, "other", 5 };

	(void) pthread_mutex_lock (&stream->mutex);
	stream->queue.cost += EVENTS_SMALL_QUEUE;
	(void) pthread_mutex_unlock (&stream->mutex);
	test_check_unsigned_eq (http_event_stream_send (stream, &event), HTTP_EVENT_SEND_FULL, NULL);

	(void) pthread_mutex_lock (&stream->mutex);
	stream->queue.cost -= EVENTS_SMALL_QUEUE;
	(void) pthread_mutex_unlock (&stream->mutex);
	test_check_unsigned_eq (http_event_stream_send (stream, &other), HTTP_EVENT_SEND_FULL, NULL);
	test_check_unsigned_eq (http_event_stream_ready (stream), 1, "an event is missing");
	test_check_unsigned_eq (http_event_stream_send (stream, &event), HTTP_EVENT_SEND_TAKEN, NULL);
	test_check_unsigned_eq (http_event_stream_wait (stream, EVENTS_WAIT), 0, NULL);
	test_check_unsigned_eq (http_event_stream_ready (stream), 0, NULL);
	test_check_unsigned_eq (http_event_stream_ready (stream), 1, "a second time");
	test_check_unsigned_eq (http_event_stream_join (stream, "late"), 1, NULL);

	http_event_stream_close (stream);

}

// the time of the call to http_event_stream_ready () ends
static void events_never (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);
	(void) http_event_stream_join (stream, events_channel);

	(void) pthread_mutex_lock (&stream->mutex);
	stream->ready_at = stream->loop->clock () + EVENTS_SHORT_HEARTBEAT;
	(void) pthread_mutex_unlock (&stream->mutex);

}

static void events_keep (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);
	(void) http_event_stream_join (stream, events_channel);
	(void) http_event_stream_ready (stream);

	__atomic_store_n (&events_kept, http_event_stream_reference (stream), __ATOMIC_SEQ_CST);

	test_counter_add (&events_opened);

}

// goes on after its stream is ready
static void events_working (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);
	(void) http_event_stream_join (stream, events_channel);
	(void) http_event_stream_ready (stream);

	test_counter_add (&events_opened);

	// the test ends it after the client has the events
	test_check_unsigned_eq (test_wait_counter (&events_opened, 2, TEST_WAIT_SECONDS * test_time_scale ()), 2, "they did not leave");

}

// its client read everything while the handler did something else, longer than the time of a send
static void events_late (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);
	(void) http_event_stream_join (stream, events_channel);

	char *data = (char *) malloc (EVENTS_SLOW_SIZE);
	(void) memset (data, 'l', EVENTS_SLOW_SIZE);
	const HttpEvent event = { NULL, NULL, data, EVENTS_SLOW_SIZE };

	// until the socket is full, so something waits
	bool pending = false;
	const double limit = test_wait_limit ();
	while (!pending) {
		test_wait_check (limit, "a full socket");

		test_check_unsigned_eq (http_event_stream_send (stream, &event), HTTP_EVENT_SEND_TAKEN, NULL);
		test_counter_add (&events_saved);

		(void) pthread_mutex_lock (&stream->mutex);
		pending = stream->pending;
		(void) pthread_mutex_unlock (&stream->mutex);
	}

	free (data);
	(void) http_event_stream_ready (stream);
	test_counter_add (&events_opened);

	test_check_unsigned_eq (test_wait_counter (&events_opened, 2, TEST_WAIT_SECONDS * test_time_scale ()), 2, NULL);

	(void) pthread_mutex_lock (&stream->mutex);
	stream->stalled_at = 1;
	(void) pthread_mutex_unlock (&stream->mutex);

}

// only the streams of the first loop stay
static void events_place (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);

	if (stream->loop->group->loops[0] == stream->loop) {
		(void) http_event_stream_join (stream, events_channel);
		(void) http_event_stream_ready (stream);
	}

	else http_event_stream_close (stream);

	test_counter_add (&events_opened);

}

// has the only thread until the test lets it go
static void events_hold (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	const unsigned int released = __atomic_load_n (&events_rejected, __ATOMIC_SEQ_CST);
	test_counter_add (&events_opened);
	(void) test_wait_counter (&events_rejected, released + 1, TEST_WAIT_SECONDS * test_time_scale ());

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "held");

}

// publishes until the cerver stops, that waits for its handler
static void events_busy (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	const HttpEvent event = { "busy", NULL, "x", 1 };

	test_counter_add (&events_opened);

	HttpEventPublish result = HTTP_EVENT_PUBLISH_TAKEN;
	const double limit = test_wait_limit ();
	while (result == HTTP_EVENT_PUBLISH_TAKEN) {
		test_wait_check (limit, "the stop of the cerver");

		result = http_cerver_events_publish (receive->http_cerver, events_channel, &event, NULL);
		(void) usleep (EVENTS_PUBLISH_PAUSE);
	}

	test_check_unsigned_eq (result, HTTP_EVENT_PUBLISH_ERROR, NULL);

	events_unavailable (receive);

}

static void events_plain (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_json_custom_send (receive, HTTP_STATUS_OK, "{\"plain\": true}");

}

#pragma endregion

#pragma region server

static void *events_server_thread (void *server_ptr) {

	(void) cerver_start (((EventsServer *) server_ptr)->cerver);

	return NULL;

}

static int events_connect_try (const u16 port, const int receive_buffer) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_gt (fd, -1);

	if (receive_buffer) (void) setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof (receive_buffer));

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	int connected = fd;
	if (connect (fd, (struct sockaddr *) &address, sizeof (address))) {
		(void) close (fd);
		connected = -1;
	}

	return connected;

}

static void events_server_prepare (EventsServer *server, const CerverHandlerType type) {

	events_saved = 0;
	events_opened = 0;
	events_rejected = 0;
	events_kept = NULL;

	server->port = events_port++;
	server->cerver = cerver_create_web ("events-test", server->port, EVENTS_BACKLOG);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, EVENTS_THREADS);
	cerver_set_drain_timeout (server->cerver, EVENTS_DRAIN_TIMEOUT * test_time_scale ());

	server->http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_keep_alive (server->http_cerver, true);

	HttpGroup *group = http_cerver_group_create (server->http_cerver, "events");
	(void) http_group_get (group, "live", events_live);
	(void) http_group_get (group, "listen", events_listen);
	(void) http_group_get (group, "format", events_format);
	(void) http_group_get (group, "rules", events_rules);
	(void) http_group_get (group, "never", events_never);
	(void) http_group_get (group, "keep", events_keep);
	(void) http_group_get (group, "plain", events_plain);
	(void) http_group_get (group, "busy", events_busy);
	(void) http_group_get (group, "late", events_late);
	(void) http_group_get (group, "place", events_place);
	(void) http_group_get (group, "hold", events_hold);
	(void) http_group_get (group, "working", events_working);

}

static void events_server_run (EventsServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, events_server_thread, server), 0, NULL);

	int fd = -1;
	for (unsigned int attempt = 0; (fd < 0) && (attempt < EVENTS_LISTEN_ATTEMPTS); attempt++) {
		fd = events_connect_try (server->port, 0);
		if (fd < 0) (void) usleep (EVENTS_LISTEN_INTERVAL);
	}

	test_check_int_gt (fd, -1);
	(void) close (fd);

}

static void events_server_start (EventsServer *server) {

	events_server_prepare (server, CERVER_HANDLER_TYPE_EVENTS);
	events_server_run (server);

}

static void events_server_stop (EventsServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

static size_t events_closed (const EventsServer *server, const HttpEventsClose reason) {

	return (size_t) __atomic_load_n (&server->http_cerver->events->n_closed[reason], __ATOMIC_RELAXED);

}

static void events_wait_closed (const EventsServer *server, const HttpEventsClose reason, const size_t expected) {

	for (unsigned int attempt = 0; (events_closed (server, reason) < expected) && (attempt < EVENTS_LISTEN_ATTEMPTS * test_time_scale ()); attempt++) {
		(void) usleep (EVENTS_LISTEN_INTERVAL);
	}

	test_check_unsigned_eq ((unsigned int) events_closed (server, reason), (unsigned int) expected, NULL);

}

static void events_wait_count (const EventsServer *server, const unsigned int expected) {

	unsigned int found = expected + 1;
	for (unsigned int attempt = 0; (found != expected) && (attempt < EVENTS_LISTEN_ATTEMPTS * test_time_scale ()); attempt++) {
		found = http_cerver_events_count (server->http_cerver, events_channel);
		if (found != expected) (void) usleep (EVENTS_LISTEN_INTERVAL);
	}

	test_check_unsigned_eq (found, expected, NULL);

}

#pragma endregion

#pragma region client

static int events_byte (EventsClient *client) {

	int byte = -1;

	if (client->position == client->size) {
		const ssize_t received = recv (client->fd, client->buffer, sizeof (client->buffer), 0);
		client->position = 0;
		client->size = (received > 0) ? (size_t) received : 0;
	}

	if (client->position < client->size) {
		byte = (unsigned char) client->buffer[client->position];
		client->position += 1;
	}

	return byte;

}

// returns the status of the response
static int events_client_next (EventsClient *client);

static unsigned int events_client_request (
	EventsClient *client, const u16 port, const char *line, const char *last_id, const int receive_buffer
) {

	client->position = 0;
	client->size = 0;
	client->fd = events_connect_try (port, receive_buffer);
	test_check_int_gt (client->fd, -1);

	struct timeval timeout = { (time_t) (TEST_WAIT_SECONDS * test_time_scale ()), 0 };
	(void) setsockopt (client->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout));

	char request[EVENTS_REQUEST_SIZE];
	const int length = snprintf (
		request, sizeof (request), "%s\r\nHost: localhost\r\n%s%s%s\r\n",
		line, last_id ? "Last-Event-ID: " : "", last_id ? last_id : "", last_id ? "\r\n" : ""
	);
	(void) send (client->fd, request, (size_t) length, MSG_NOSIGNAL);

	size_t size = 0;
	int byte = 0;
	client->headers[0] = '\0';
	while ((size < (sizeof (client->headers) - 1)) && !strstr (client->headers, "\r\n\r\n") && ((byte = events_byte (client)) >= 0)) {
		client->headers[size] = (char) byte;
		size += 1;
		client->headers[size] = '\0';
	}

	client->retry = 0;
	if (strstr (client->headers, "text/event-stream") && (events_client_next (client) > 0)) {
		test_check_int_eq (strncmp (client->event, "retry: ", strlen ("retry: ")), 0, "the time to connect again is the first");
		client->retry = atoi (client->event + strlen ("retry: "));
		test_check ((client->retry >= 1000) && (client->retry < 5000), "the time to connect again");
	}

	return (size > strlen ("HTTP/1.1 ")) ? (unsigned int) atoi (client->headers + strlen ("HTTP/1.1 ")) : 0;

}

static unsigned int events_client_open (EventsClient *client, const u16 port, const char *path, const char *last_id) {

	char line[EVENTS_ID_SIZE + EVENTS_ID_SIZE];
	(void) snprintf (line, sizeof (line), "GET /events/%s HTTP/1.1", path);

	return events_client_request (client, port, line, last_id, 0);

}

// reads a chunk, that is one event; returns its size, 0 for the last one and -1 when the connection was cut
static int events_client_next (EventsClient *client) {

	size_t length = 0;
	int byte = 0;
	char header[EVENTS_ID_SIZE] = { 0 };
	size_t size = 0;

	while (((byte = events_byte (client)) >= 0) && (byte != '\n') && (size < (sizeof (header) - 1))) {
		header[size] = (char) byte;
		size += 1;
	}

	if (byte == '\n') {
		length = (size_t) strtoul (header, NULL, 16);
		test_check (length < sizeof (client->event), "a chunk that is too large");

		for (size_t idx = 0; (byte >= 0) && (idx < (length + 2)); idx++) {
			byte = events_byte (client);
			if ((byte >= 0) && (idx < length)) client->event[idx] = (char) byte;
		}

		client->event[length] = '\0';
	}

	return (byte < 0) ? -1 : (int) length;

}

// the next event that is not a comment
static int events_client_event (EventsClient *client) {

	int length = 0;
	do length = events_client_next (client); while ((length > 0) && (client->event[0] == ':'));

	return length;

}

static void events_client_close (EventsClient *client) {

	(void) close (client->fd);

}

static void events_client_check_number (EventsClient *client, const unsigned int number) {

	char expected[EVENTS_ID_SIZE + EVENTS_ID_SIZE];
	(void) snprintf (expected, sizeof (expected), "id: %u\ndata: %u\n\n", number, number);

	test_check_int_gt (events_client_event (client), 0);
	test_check_str_eq (client->event, expected, NULL);

}

static void events_publish_number (const EventsServer *server, const unsigned int number) {

	char id[EVENTS_ID_SIZE];
	const HttpEvent event = events_number (number, id);

	// it is saved before it is published, and in the order of its number
	__atomic_store_n (&events_saved, number, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (
		http_cerver_events_publish (server->http_cerver, events_channel, &event, NULL), HTTP_EVENT_PUBLISH_TAKEN, NULL
	);

}

#pragma endregion

#pragma region tests

static void events_test_format (void) {

	EventsServer server;
	events_server_start (&server);

	static const char *expected[] = {
		"data: one\n\n",
		"event: report\nid: 1081\ndata: {\"a\": 1}\n\n",
		"data: a\ndata: b\ndata: c\ndata: d\n\n",
		"data: end\ndata: \n\n",
		"data: \n\n",
		"id: \ndata: \ndata: \ndata: \n\n",
		"event: \xc3\xb1\ndata: \xc3\xa9\n\n",
		"data: x\ndata: \ndata: retry: 1\ndata: \ndata: \n\n"
	};

	EventsClient client;
	test_check_unsigned_eq (events_client_open (&client, server.port, "format", NULL), HTTP_STATUS_OK, NULL);
	test_check_ptr (strstr (client.headers, "Content-Type: text/event-stream\r\n"));
	test_check_ptr (strstr (client.headers, "Cache-Control: no-store\r\n"));
	test_check_ptr (strstr (client.headers, "X-Accel-Buffering: no\r\n"));
	test_check_ptr (strstr (client.headers, "Transfer-Encoding: chunked\r\n"));
	test_check_ptr (strstr (client.headers, "Connection: close\r\n"));

	for (size_t idx = 0; idx < (sizeof (expected) / sizeof (expected[0])); idx++) {
		test_check_int_gt (events_client_next (&client), 0);
		test_check_str_eq (client.event, expected[idx], NULL);
	}

	test_check_int_eq (events_client_next (&client), 0, "the last chunk");
	test_check_int_eq (events_byte (&client), -1, "the connection ends");
	events_client_close (&client);

	events_wait_closed (&server, HTTP_EVENTS_CLOSE_APPLICATION, 1);

	events_server_stop (&server);

}

static void events_test_rules (void) {

	EventsServer server;
	events_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	http_cerver_set_events_limits (server.http_cerver, 2, EVENTS_SMALL_QUEUE, 0, 0);
	events_server_run (&server);

	EventsClient client;
	test_check_unsigned_eq (events_client_open (&client, server.port, "rules", "77"), HTTP_STATUS_OK, NULL);
	test_check_ptr (strstr (client.headers, "Access-Control-Allow-Origin: https://example.com\r\n"));
	test_check_ptr (strstr (client.headers, "Content-Type: text/event-stream\r\n"));
	test_check_null_ptr (strstr (client.headers, "text/plain"));
	test_check_null_ptr (strstr (client.headers, "Content-Length"));
	test_check_int_gt (events_client_next (&client), 0);
	test_check_str_eq (client.event, "data: again\n\n", NULL);
	test_check_int_eq (events_client_next (&client), 0, NULL);
	events_client_close (&client);
	events_wait_closed (&server, HTTP_EVENTS_CLOSE_APPLICATION, 1);

	// a request without a stream gets the answer of its handler
	test_check_unsigned_eq (
		events_client_request (&client, server.port, "GET /events/listen HTTP/1.0", NULL, 0), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL
	);
	events_client_close (&client);
	test_check_unsigned_eq (
		events_client_request (&client, server.port, "HEAD /events/listen HTTP/1.1", NULL, 0), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL
	);
	events_client_close (&client);

	// the third one is over the limit
	EventsClient *clients = (EventsClient *) calloc (3, sizeof (EventsClient));
	test_check_unsigned_eq (events_client_open (&clients[0], server.port, "listen", NULL), HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (events_client_open (&clients[1], server.port, "listen", NULL), HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (events_client_open (&clients[2], server.port, "listen", NULL), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	events_wait_count (&server, 2);
	test_check_unsigned_eq (test_wait_counter (&events_opened, 2, TEST_WAIT_SECONDS * test_time_scale ()), 2, NULL);

	// the arguments and the channels of the application
	const HttpEvent event = { "a\nb", NULL, "x", 1 };
	const HttpEvent good = { NULL, NULL, "x", 1 };
	unsigned int streams = 1;
	test_check_unsigned_eq (
		http_cerver_events_publish (server.http_cerver, events_channel, &event, &streams), HTTP_EVENT_PUBLISH_INVALID, NULL
	);
	test_check_unsigned_eq (streams, 0, NULL);
	test_check_unsigned_eq (http_cerver_events_publish (server.http_cerver, NULL, &good, NULL), HTTP_EVENT_PUBLISH_ERROR, NULL);
	test_check_unsigned_eq (http_cerver_events_publish (NULL, events_channel, &good, NULL), HTTP_EVENT_PUBLISH_ERROR, NULL);
	test_check_unsigned_eq (http_cerver_events_publish (server.http_cerver, "nobody", &good, &streams), HTTP_EVENT_PUBLISH_TAKEN, NULL);
	test_check_unsigned_eq (streams, 0, NULL);
	test_check_unsigned_eq (http_cerver_events_publish (server.http_cerver, events_channel, &good, &streams), HTTP_EVENT_PUBLISH_TAKEN, NULL);
	test_check_unsigned_eq (streams, 2, NULL);

	// a stream does not take the time of its route, and the metrics have it
	String *metrics = http_cerver_metrics_generate (server.http_cerver);
	test_check_ptr (metrics);
	test_check_ptr (strstr (metrics->str, "cerver_events_streams 2\n"));
	test_check_ptr (strstr (metrics->str, "cerver_events_closed_total{reason=\"application\"} 1\n"));
	str_delete (metrics);

	test_check_unsigned_eq (http_cerver_events_close (server.http_cerver, events_channel), 2, NULL);
	test_check_unsigned_eq (http_cerver_events_close (server.http_cerver, "nobody"), 0, NULL);

	for (unsigned int idx = 0; idx < 2; idx++) {
		test_check_int_gt (events_client_event (&clients[idx]), 0);
		test_check_str_eq (clients[idx].event, "data: x\n\n", NULL);
		test_check_int_eq (events_client_event (&clients[idx]), 0, NULL);
	}

	events_wait_count (&server, 0);
	for (unsigned int idx = 0; idx < 3; idx++) events_client_close (&clients[idx]);
	free (clients);

	events_server_stop (&server);

	// without event loops the handler answers
	events_server_prepare (&server, CERVER_HANDLER_TYPE_THREADS);
	events_server_run (&server);
	test_check_unsigned_eq (events_client_open (&client, server.port, "listen", NULL), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	events_client_close (&client);
	events_server_stop (&server);

}

// works like an EventSource: it connects again with the last id that it got; a number after a hole was lost
static void *events_reader_run (void *reader_ptr) {

	EventsReader *reader = (EventsReader *) reader_ptr;
	EventsClient *client = (EventsClient *) calloc (1, sizeof (EventsClient));

	unsigned int last = 0;
	unsigned int highest = 0;

	while (highest < EVENTS_TOTAL) {
		char last_id[EVENTS_ID_SIZE];
		(void) snprintf (last_id, sizeof (last_id), "%u", last);

		test_check_unsigned_eq (
			events_client_open (client, reader->port, "live", last ? last_id : NULL), HTTP_STATUS_OK, NULL
		);
		reader->connections += 1;

		const unsigned int cut = (unsigned int) rand_r (&reader->seed) % EVENTS_CUT;
		bool open = true;
		for (unsigned int idx = 0; open && (idx < cut) && (highest < EVENTS_TOTAL); idx++) {
			open = (events_client_event (client) > 0);

			if (open && !strncmp (client->event, "id: ", 4)) {
				last = (unsigned int) atoi (client->event + 4);

				test_check (last <= (highest + 1), "an event was lost");
				if (last > highest) highest = last;
			}
		}

		// half of them leave with a reset
		if (cut % 2) {
			const struct linger reset = { 1, 0 };
			(void) setsockopt (client->fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (reset));
		}

		events_client_close (client);
	}

	free (client);

	return NULL;

}

// the test that decides: the application publishes while the clients join, get what they missed and leave
static void events_test_none_lost (void) {

	EventsServer server;
	events_server_start (&server);

	EventsReader readers[EVENTS_CLIENTS];
	for (unsigned int idx = 0; idx < EVENTS_CLIENTS; idx++) {
		readers[idx].port = server.port;
		readers[idx].seed = idx + 1;
		readers[idx].connections = 0;
		test_check_int_eq (pthread_create (&readers[idx].thread, NULL, events_reader_run, &readers[idx]), 0, NULL);
	}

	for (unsigned int number = 1; number <= EVENTS_TOTAL; number++) {
		events_publish_number (&server, number);
		if (!(number % EVENTS_THREADS)) (void) usleep (EVENTS_PUBLISH_PAUSE * EVENTS_THREADS);
	}

	unsigned int connections = 0;
	for (unsigned int idx = 0; idx < EVENTS_CLIENTS; idx++) {
		test_check_int_eq (pthread_join (readers[idx].thread, NULL), 0, NULL);
		connections += readers[idx].connections;
	}

	(void) printf ("events: %u connections of %d clients, none lost\n", connections, EVENTS_CLIENTS);

	events_wait_count (&server, 0);
	events_server_stop (&server);

}

// a client that does not read is closed, and the other ones of its channel get everything
static void events_test_slow (void) {

	EventsServer server;
	events_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	http_cerver_set_events_limits (server.http_cerver, 0, EVENTS_SLOW_QUEUE, 0, 0);
	events_server_run (&server);

	EventsClient *stuck = (EventsClient *) calloc (1, sizeof (EventsClient));
	test_check_unsigned_eq (
		events_client_request (stuck, server.port, "GET /events/listen HTTP/1.1", NULL, EVENTS_SLOW_SIZE), HTTP_STATUS_OK, NULL
	);

	EventsClient *clients = (EventsClient *) calloc (EVENTS_LISTENERS, sizeof (EventsClient));
	for (unsigned int idx = 0; idx < EVENTS_LISTENERS; idx++) {
		test_check_unsigned_eq (events_client_open (&clients[idx], server.port, "listen", NULL), HTTP_STATUS_OK, NULL);
	}

	events_wait_count (&server, EVENTS_LISTENERS + 1);
	(void) test_wait_counter (&events_opened, EVENTS_LISTENERS + 1, TEST_WAIT_SECONDS * test_time_scale ());

	char *data = (char *) malloc (EVENTS_SLOW_SIZE);
	(void) memset (data, 'e', EVENTS_SLOW_SIZE);

	for (unsigned int number = 1; number <= EVENTS_SLOW_TOTAL; number++) {
		char id[EVENTS_ID_SIZE];
		(void) snprintf (id, sizeof (id), "%u", number);
		const HttpEvent event = { NULL, id, data, EVENTS_SLOW_SIZE };

		unsigned int streams = 0;
		test_check_unsigned_eq (
			http_cerver_events_publish (server.http_cerver, events_channel, &event, &streams), HTTP_EVENT_PUBLISH_TAKEN, NULL
		);
		test_check (streams >= EVENTS_LISTENERS, "a client that reads was closed");

		for (unsigned int idx = 0; idx < EVENTS_LISTENERS; idx++) {
			test_check_int_gt (events_client_event (&clients[idx]), EVENTS_SLOW_SIZE);
			test_check_int_eq (atoi (clients[idx].event + 4), (int) number, NULL);
		}
	}

	events_wait_closed (&server, HTTP_EVENTS_CLOSE_SLOW, 1);
	test_check_unsigned_eq (http_cerver_events_count (server.http_cerver, events_channel), EVENTS_LISTENERS, NULL);

	// it is cut, not ended: it has to ask for what it missed
	while (events_client_next (stuck) > 0);
	test_check_int_eq (events_client_next (stuck), -1, NULL);

	for (unsigned int idx = 0; idx < EVENTS_LISTENERS; idx++) events_client_close (&clients[idx]);
	events_client_close (stuck);

	events_wait_closed (&server, HTTP_EVENTS_CLOSE_CLIENT, EVENTS_LISTENERS);

	free (data);
	free (clients);
	free (stuck);

	events_server_stop (&server);

}

// the events leave while the handler still works, and a burst that is larger than the queue does not close a client
// that reads
static void events_test_burst (void) {

	EventsServer server;
	events_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	http_cerver_set_events_limits (server.http_cerver, 0, EVENTS_SMALL_QUEUE, 0, 0);
	events_server_run (&server);

	EventsClient client;
	test_check_unsigned_eq (events_client_open (&client, server.port, "working", NULL), HTTP_STATUS_OK, NULL);
	(void) test_wait_counter (&events_opened, 1, TEST_WAIT_SECONDS * test_time_scale ());

	for (unsigned int number = 1; number <= EVENTS_CUT; number++) events_publish_number (&server, number);
	for (unsigned int number = 1; number <= EVENTS_CUT; number++) events_client_check_number (&client, number);

	test_counter_add (&events_opened);

	for (unsigned int number = 1; number <= EVENTS_CUT; number++) events_publish_number (&server, number);
	for (unsigned int number = 1; number <= EVENTS_CUT; number++) events_client_check_number (&client, number);

	test_check_unsigned_eq ((unsigned int) events_closed (&server, HTTP_EVENTS_CLOSE_SLOW), 0, NULL);

	events_client_close (&client);
	events_wait_closed (&server, HTTP_EVENTS_CLOSE_CLIENT, 1);
	events_server_stop (&server);

}

// a client that can take what waits is not slow, it is only checked after a write
static void events_test_late (void) {

	EventsServer server;
	events_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	http_cerver_set_events_limits (server.http_cerver, 0, EVENTS_SLOW_QUEUE, 0, 0);
	events_server_run (&server);

	EventsClient client;
	test_check_unsigned_eq (events_client_open (&client, server.port, "late", NULL), HTTP_STATUS_OK, NULL);
	(void) test_wait_counter (&events_opened, 1, TEST_WAIT_SECONDS * test_time_scale ());

	// all but the last one, that is the one that waits
	const unsigned int sent = __atomic_load_n (&events_saved, __ATOMIC_SEQ_CST);
	for (unsigned int idx = 1; idx < sent; idx++) test_check_int_gt (events_client_event (&client), EVENTS_SLOW_SIZE);
	test_counter_add (&events_opened);

	test_check_int_gt (events_client_event (&client), EVENTS_SLOW_SIZE);
	test_check_unsigned_eq (http_cerver_events_close (server.http_cerver, events_channel), 1, NULL);
	test_check_int_eq (events_client_event (&client), 0, NULL);
	events_client_close (&client);

	events_wait_closed (&server, HTTP_EVENTS_CLOSE_APPLICATION, 1);
	events_server_stop (&server);

}

// the seconds that a request takes when the place it waits for is the one of the ends of the streams of the other loop
static double events_places_round (EventsServer *server, const unsigned int round) {

	// too large for the stack: valgrind takes a frame of more than 2 MB as another stack
	static EventsClient clients[EVENTS_PLACES_CLIENTS];
	unsigned int n_clients = 0;

	unsigned int opened = 0;
	while ((opened < EVENTS_PLACES) && (n_clients < EVENTS_PLACES_CLIENTS)) {
		const unsigned int before = __atomic_load_n (&events_opened, __ATOMIC_SEQ_CST);
		(void) events_client_open (&clients[n_clients++], server->port, "place", NULL);
		(void) test_wait_counter (&events_opened, before + 1, TEST_WAIT_SECONDS * test_time_scale ());
		opened = http_cerver_events_count (server->http_cerver, events_channel);
	}

	test_check_unsigned_eq (opened, EVENTS_PLACES, NULL);

	const unsigned int before = __atomic_load_n (&events_opened, __ATOMIC_SEQ_CST);
	const char hold[] = "GET /events/hold HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
	const int holder = events_connect_try (server->port, 0);
	(void) send (holder, hold, strlen (hold), MSG_NOSIGNAL);
	(void) test_wait_counter (&events_opened, before + 1, TEST_WAIT_SECONDS * test_time_scale ());

	(void) http_cerver_events_close (server->http_cerver, events_channel);
	(void) usleep (EVENTS_PLACES_PAUSE * test_time_scale ());

	// the loop of the request changes with the connections before it
	const int other = (round & 1) ? events_connect_try (server->port, 0) : -1;

	const char plain[] = "GET /events/plain HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
	const int fd = events_connect_try (server->port, 0);
	(void) send (fd, plain, strlen (plain), MSG_NOSIGNAL);
	test_check_unsigned_eq (
		test_wait_counter (&server->cerver->event_loops->n_parked, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, "it has no place"
	);
	(void) usleep (EVENTS_PLACES_PAUSE * test_time_scale ());

	const double start = test_wait_now ();
	test_counter_add (&events_rejected);

	char answer[EVENTS_ID_SIZE];
	test_check_int_gt ((int) recv (fd, answer, sizeof (answer), 0), 0);
	const double seconds = test_wait_now () - start;

	(void) close (fd);
	(void) close (holder);
	if (other > -1) (void) close (other);
	for (unsigned int idx = 0; idx < n_clients; idx++) events_client_close (&clients[idx]);

	return seconds;

}

// the end of a stream leaves its place in the thpool to the requests that wait, also to the ones of another loop
static void events_test_places (void) {

	EventsServer server;
	events_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_thpool_n_threads (server.cerver, 1);
	cerver_set_thpool_queue_size (server.cerver, EVENTS_PLACES);
	cerver_set_io_threads (server.cerver, EVENTS_PLACES_LOOPS);
	events_server_run (&server);

	unsigned int late = 0;
	for (unsigned int round = 0; round < EVENTS_PLACES_ROUNDS; round++) {
		if (events_places_round (&server, round) > (EVENTS_PLACES_LATE * test_time_scale ())) late += 1;
	}

	(void) printf ("events: %u of %d requests waited for a tick\n", late, EVENTS_PLACES_ROUNDS);
	test_check (late <= EVENTS_PLACES_MAX_LATE, "nobody told the loops that there was a place");

	events_server_stop (&server);

}

static void events_test_times (void) {

	const u32 heartbeat = test_milliseconds (EVENTS_SHORT_HEARTBEAT);

	EventsServer server;
	events_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	http_cerver_set_events_limits (server.http_cerver, 0, 0, heartbeat, EVENTS_LONG);
	events_server_run (&server);

	EventsClient client;
	test_check_unsigned_eq (events_client_open (&client, server.port, "listen", NULL), HTTP_STATUS_OK, NULL);

	const double start = test_wait_now ();
	for (unsigned int idx = 0; idx < 3; idx++) {
		test_check_int_gt (events_client_next (&client), 0);
		test_check_str_eq (client.event, ":\n\n", NULL);
	}
	test_check (((test_wait_now () - start) * 1000) >= (2 * heartbeat), "the comments came too soon");

	events_publish_number (&server, 1);
	events_client_check_number (&client, 1);
	events_client_close (&client);
	events_wait_closed (&server, HTTP_EVENTS_CLOSE_CLIENT, 1);

	// it is not ready in time
	test_check_unsigned_eq (events_client_open (&client, server.port, "never", NULL), HTTP_STATUS_OK, NULL);
	test_check_int_eq (events_client_event (&client), -1, NULL);
	events_client_close (&client);
	events_wait_closed (&server, HTTP_EVENTS_CLOSE_NOT_READY, 1);

	events_server_stop (&server);

	// the age of a stream: its client is told when it connects again
	events_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	http_cerver_set_events_limits (server.http_cerver, 0, 0, 0, heartbeat);
	events_server_run (&server);

	test_check_unsigned_eq (events_client_open (&client, server.port, "listen", NULL), HTTP_STATUS_OK, NULL);
	test_check_int_gt (events_client_event (&client), 0);
	test_check_int_eq (strncmp (client.event, "retry: ", strlen ("retry: ")), 0, NULL);
	const int retry = atoi (client.event + strlen ("retry: "));
	test_check ((retry >= 1000) && (retry < 5000), "the time to connect again");
	test_check_int_eq (events_client_event (&client), 0, NULL);
	events_client_close (&client);
	events_wait_closed (&server, HTTP_EVENTS_CLOSE_AGE, 1);

	events_server_stop (&server);

}

// the streams end when the cerver stops, and a reference is good after its cerver
static void events_test_stop (void) {

	EventsServer server;
	events_server_start (&server);

	EventsClient *clients = (EventsClient *) calloc (EVENTS_LISTENERS, sizeof (EventsClient));
	test_check_unsigned_eq (events_client_open (&clients[0], server.port, "keep", NULL), HTTP_STATUS_OK, NULL);
	for (unsigned int idx = 1; idx < EVENTS_LISTENERS; idx++) {
		test_check_unsigned_eq (events_client_open (&clients[idx], server.port, "listen", NULL), HTTP_STATUS_OK, NULL);
	}

	(void) test_wait_counter (&events_opened, EVENTS_LISTENERS, TEST_WAIT_SECONDS * test_time_scale ());
	events_publish_number (&server, 1);

	// the ones that are closed together do not come back together
	unsigned int different = 0;
	for (unsigned int idx = 0; idx < EVENTS_LISTENERS; idx++) {
		test_check_int_gt (clients[idx].retry, 0);

		unsigned int before = 0;
		while ((before < idx) && (clients[before].retry != clients[idx].retry)) before += 1;
		if (before == idx) different += 1;
	}

	test_check (different > (EVENTS_LISTENERS / 2), "each stream has its own time to connect again");

	const double start = test_wait_now ();
	events_server_stop (&server);
	test_check ((test_wait_now () - start) < (EVENTS_DRAIN_TIMEOUT * test_time_scale ()), "the streams held the stop");

	for (unsigned int idx = 0; idx < EVENTS_LISTENERS; idx++) {
		events_client_check_number (&clients[idx], 1);
		test_check_int_gt (events_client_event (&clients[idx]), 0);
		test_check_int_eq (strncmp (clients[idx].event, "retry: ", strlen ("retry: ")), 0, NULL);
		test_check_int_eq (events_client_event (&clients[idx]), 0, NULL);
		events_client_close (&clients[idx]);
	}

	free (clients);

	const HttpEvent event = { NULL, NULL, "late", 4 };
	test_check_ptr (events_kept);
	test_check_unsigned_eq (http_event_stream_send (events_kept, &event), HTTP_EVENT_SEND_CLOSED, NULL);
	test_check_unsigned_eq (http_event_stream_join (events_kept, "late"), 1, NULL);
	test_check_unsigned_eq (http_event_stream_ready (events_kept), 1, NULL);
	test_check_unsigned_eq (http_event_stream_wait (events_kept, 1), 1, NULL);
	http_event_stream_close (events_kept);
	http_event_stream_release (events_kept);

}

// a cerver that leaves still gives its events to the streams that are open, they end with the drain, after the delay
static void events_test_delay (void) {

	EventsServer server;
	events_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_stop_delay (server.cerver, EVENTS_STOP_DELAY);
	events_server_run (&server);

	EventsClient client;
	(void) memset (&client, 0, sizeof (EventsClient));
	test_check_unsigned_eq (events_client_open (&client, server.port, "listen", NULL), HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (
		test_wait_counter (&events_opened, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL
	);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);
	test_check_true (cerver_is_running (server.cerver));

	events_publish_number (&server, 1);
	events_client_check_number (&client, 1);

	events_publish_number (&server, 2);
	events_client_check_number (&client, 2);

	// the second request to stop ends the delay
	events_server_stop (&server);

	test_check_int_gt (events_client_event (&client), 0);
	test_check_int_eq (strncmp (client.event, "retry: ", strlen ("retry: ")), 0, NULL);
	test_check_int_eq (events_client_event (&client), 0, NULL);
	events_client_close (&client);

}

static void *events_storm_publisher (void *server_ptr) {

	EventsServer *server = (EventsServer *) server_ptr;

	const HttpEvent event = { "storm", NULL, "x", 1 };
	while (__atomic_load_n (&events_storming, __ATOMIC_SEQ_CST)) {
		(void) http_cerver_events_publish (server->http_cerver, events_channel, &event, NULL);
		(void) usleep (EVENTS_PUBLISH_PAUSE);
	}

	return NULL;

}

static void *events_storm_closer (void *server_ptr) {

	EventsServer *server = (EventsServer *) server_ptr;

	while (__atomic_load_n (&events_storming, __ATOMIC_SEQ_CST)) {
		(void) http_cerver_events_close (server->http_cerver, events_channel);
		(void) http_cerver_events_count (server->http_cerver, events_channel);
		(void) usleep (EVENTS_PUBLISH_PAUSE * EVENTS_THREADS);
	}

	return NULL;

}

// the clients join and leave while the channel is published and closed, and then the cerver stops
static void *events_storm_client (void *reader_ptr) {

	EventsReader *reader = (EventsReader *) reader_ptr;
	EventsClient *client = (EventsClient *) calloc (1, sizeof (EventsClient));

	for (unsigned int round = 0; round < EVENTS_STORM_ROUNDS; round++) {
		(void) events_client_open (client, reader->port, "listen", NULL);
		const unsigned int cut = (unsigned int) rand_r (&reader->seed) % EVENTS_THREADS;
		for (unsigned int idx = 0; (idx < cut) && (events_client_event (client) > 0); idx++);
		events_client_close (client);
	}

	free (client);

	return NULL;

}

static void events_test_storm (void) {

	EventsServer server;
	events_server_start (&server);

	__atomic_store_n (&events_stormed, true, __ATOMIC_SEQ_CST);
	__atomic_store_n (&events_storming, true, __ATOMIC_SEQ_CST);

	pthread_t publishers[2];
	pthread_t closer;
	test_check_int_eq (pthread_create (&publishers[0], NULL, events_storm_publisher, &server), 0, NULL);
	test_check_int_eq (pthread_create (&publishers[1], NULL, events_storm_publisher, &server), 0, NULL);
	test_check_int_eq (pthread_create (&closer, NULL, events_storm_closer, &server), 0, NULL);

	EventsReader readers[EVENTS_CLIENTS];
	for (unsigned int idx = 0; idx < EVENTS_CLIENTS; idx++) {
		readers[idx].port = server.port;
		readers[idx].seed = idx + 1;
		test_check_int_eq (pthread_create (&readers[idx].thread, NULL, events_storm_client, &readers[idx]), 0, NULL);
	}

	for (unsigned int idx = 0; idx < EVENTS_CLIENTS; idx++) (void) pthread_join (readers[idx].thread, NULL);

	// the application stops its threads before the teardown
	__atomic_store_n (&events_storming, false, __ATOMIC_SEQ_CST);
	(void) pthread_join (publishers[0], NULL);
	(void) pthread_join (publishers[1], NULL);
	(void) pthread_join (closer, NULL);

	// the handlers publish while the last streams end
	__atomic_store_n (&events_opened, 0, __ATOMIC_SEQ_CST);
	EventsClient *busy = (EventsClient *) calloc (2, sizeof (EventsClient));
	for (unsigned int idx = 0; idx < 2; idx++) {
		busy[idx].fd = events_connect_try (server.port, 0);
		const char request[] = "GET /events/busy HTTP/1.1\r\nHost: localhost\r\n\r\n";
		(void) send (busy[idx].fd, request, strlen (request), MSG_NOSIGNAL);
	}

	(void) test_wait_counter (&events_opened, 2, TEST_WAIT_SECONDS * test_time_scale ());

	EventsClient *clients = (EventsClient *) calloc (EVENTS_CLIENTS, sizeof (EventsClient));
	for (unsigned int idx = 0; idx < EVENTS_CLIENTS; idx++) {
		(void) events_client_open (&clients[idx], server.port, "listen", NULL);
	}

	events_server_stop (&server);

	test_check_unsigned_eq (__atomic_load_n (&events_rejected, __ATOMIC_SEQ_CST), 2, NULL);

	for (unsigned int idx = 0; idx < 2; idx++) events_client_close (&busy[idx]);
	free (busy);

	for (unsigned int idx = 0; idx < EVENTS_CLIENTS; idx++) events_client_close (&clients[idx]);
	free (clients);

}

#pragma endregion

void http_tests_events (void) {

	(void) printf ("Testing HTTP live events...\n");

	events_test_format ();
	events_test_rules ();
	events_test_times ();
	events_test_stop ();
	events_test_delay ();
	events_test_burst ();
	events_test_late ();
	events_test_places ();
	events_test_slow ();
	events_test_none_lost ();
	events_test_storm ();

	(void) printf ("Done!\n");

}
