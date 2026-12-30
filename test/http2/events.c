#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pthread.h>
#include <sys/socket.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/events.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "cerver/http/events/internal.h"
#include "cerver/http/http2/connection.h"

#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// the live events (http_event_stream_open ()) over HTTP/2: many streams of a connection, some of them closed to the
// events by their windows. The application saves a number and then publishes it, a client that misses one sees a hole

// the ports after the ones of the deferred responses
#define EVENTS_PORT_BASE					((1 << 13) + (1 << 12) + (1 << 10) + (1 << 9) + (1 << 7))

#define EVENTS_THREADS						(1 << 2)
#define EVENTS_DRAIN_TIMEOUT				2

#define EVENTS_STREAMS						(1 << 3)
#define EVENTS_TOTAL						(1 << 10)
#define EVENTS_CLIENTS						(1 << 2)
#define EVENTS_CUT							(1 << 6)
#define EVENTS_PUBLISH_PAUSE				400
// the most pauses that a handler waits for another event
#define EVENTS_OTHER_ATTEMPTS				(1 << 6)

// more than the window of a stream that its client does not open, and its queue
#define EVENTS_LARGE_SIZE					(1 << 13)
#define EVENTS_LARGE_TOTAL					(1 << 6)

// small events that take more than the queue of a stream, and less than the window of its client
#define EVENTS_BURST						((1 << 11) - (1 << 8))
#define EVENTS_BURST_ROUNDS					(1 << 4)

// a response that the output takes whole and the socket does not, and an event larger than the window of its stream
#define EVENTS_WINDOW_BUFFER				(1 << 14)
#define EVENTS_WINDOW_RESPONSE				(200 * (1 << 10))
#define EVENTS_WINDOW_SMALL					(1 << 6)
#define EVENTS_WINDOW_LARGE					(1 << 20)
#define EVENTS_WINDOW_EVENT					(1 << 10)
#define EVENTS_WINDOW_PAUSE					200000
#define EVENTS_WINDOW_SECONDS				1

#define EVENTS_WAIT							10000
#define EVENTS_LEFT_SECONDS					4
#define EVENTS_PATH_SIZE					(1 << 6)
#define EVENTS_ID_SIZE						(1 << 5)
#define EVENTS_TEXT_SIZE					(1 << 16)
#define EVENTS_ATTEMPTS						(1 << 11)
#define EVENTS_INTERVAL						(1 << 12)

static const char events_channel[] = "organization:42";

typedef struct EventsServer {

	Cerver *cerver;
	HttpCerver *http_cerver;
	pthread_t thread;
	u16 port;

} EventsServer;

// what a stream of the client got, without the frames
typedef struct EventsText {

	u32 stream_id;
	char text[EVENTS_TEXT_SIZE];
	size_t size;
	bool ended;
	bool reset;
	bool opened;
	u32 error;

} EventsText;

typedef struct EventsReader {

	pthread_t thread;
	u16 port;
	unsigned int seed;
	unsigned int requests;

} EventsReader;

static u16 events_port = EVENTS_PORT_BASE;

static unsigned int events_saved = 0;

// the streams that were ready: before it, the events are held, and dropped when the stream closes
static unsigned int events_live_count = 0;

// the queue of the client is full, and then its handler went on
static unsigned int events_filled = 0;

#pragma region handlers

// waits until something else is published: it always comes before what the client missed is sent, so without the events
// that are held the client would see it first
static void events_other_wait (const unsigned int saved) {

	for (unsigned int attempt = 0; attempt < EVENTS_OTHER_ATTEMPTS; attempt++) {
		if ((saved == EVENTS_TOTAL) || (__atomic_load_n (&events_saved, __ATOMIC_SEQ_CST) != saved)) break;
		(void) usleep (EVENTS_PUBLISH_PAUSE);
	}

}

static void events_live (const HttpReceive *receive, const HttpRequest *request) {

	const String *id = http_request_get_param_at_idx (request, 0);

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);
	(void) http_event_stream_join (stream, events_channel);

	const unsigned int saved = __atomic_load_n (&events_saved, __ATOMIC_SEQ_CST);

	events_other_wait (saved);

	HttpEventSend result = HTTP_EVENT_SEND_TAKEN;
	for (unsigned int number = (unsigned int) atoi (id->str) + 1; !result && (number <= saved); number++) {
		char text[EVENTS_ID_SIZE];
		(void) snprintf (text, sizeof (text), "%u", number);
		const HttpEvent event = { NULL, text, text, strlen (text) };

		result = http_event_stream_send (stream, &event);
		while ((result == HTTP_EVENT_SEND_FULL) && !http_event_stream_wait (stream, EVENTS_WAIT * test_time_scale ())) {
			result = http_event_stream_send (stream, &event);
		}
	}

	if (!result && !http_event_stream_ready (stream)) test_counter_add (&events_live_count);

}

// fills the queue of a client that does not open its window, and waits for it
static void events_fill (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);

	char *data = (char *) calloc (1, EVENTS_LARGE_SIZE + 1);
	(void) memset (data, 'f', EVENTS_LARGE_SIZE);
	const HttpEvent event = { NULL, NULL, data, EVENTS_LARGE_SIZE };
	while (http_event_stream_send (stream, &event) == HTTP_EVENT_SEND_TAKEN);
	free (data);

	__atomic_store_n (&events_filled, 1, __ATOMIC_SEQ_CST);

	const double start = test_wait_now ();
	test_check_unsigned_eq (http_event_stream_wait (stream, EVENTS_WAIT * test_time_scale ()), 1, NULL);
	test_check ((test_wait_now () - start) < (EVENTS_LEFT_SECONDS * test_time_scale ()), "the client left and its handler waited");

	__atomic_store_n (&events_filled, 2, __ATOMIC_SEQ_CST);

}

// a large response over a socket with a small buffer
static void events_window (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	const int buffer = EVENTS_WINDOW_BUFFER;
	(void) setsockopt (receive->http2->connection->socket->sock_fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof (buffer));

	char *body = (char *) malloc (EVENTS_WINDOW_RESPONSE);
	(void) memset (body, 'b', EVENTS_WINDOW_RESPONSE);

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, body, EVENTS_WINDOW_RESPONSE);
	(void) http_response_send (response, receive);
	http_response_delete (response);

	free (body);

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

static void events_server_start (EventsServer *server) {

	events_saved = 0;
	events_live_count = 0;

	server->port = events_port++;
	server->cerver = cerver_create_web ("http2-events", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_reusable_address_flags (server->cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (server->cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (server->cerver, EVENTS_THREADS);
	cerver_set_drain_timeout (server->cerver, EVENTS_DRAIN_TIMEOUT * test_time_scale ());

	server->http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (server->http_cerver, true), 0, NULL);

	HttpGroup *root = http_cerver_group_create (server->http_cerver, "");
	(void) http_group_get (root, "live/:id", events_live);
	(void) http_group_get (root, "plain", events_plain);
	(void) http_group_get (root, "fill", events_fill);
	(void) http_group_get (root, "window", events_window);

	test_check_int_eq (pthread_create (&server->thread, NULL, events_server_thread, server), 0, NULL);
	(void) close (raw_connect (server->port));

}

static void events_server_stop (EventsServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

static void *events_stop_thread (void *server_ptr) {

	events_server_stop ((EventsServer *) server_ptr);

	return NULL;

}

static void events_wait_count (const EventsServer *server, const unsigned int expected) {

	unsigned int found = expected + 1;
	for (unsigned int attempt = 0; (found != expected) && (attempt < EVENTS_ATTEMPTS * test_time_scale ()); attempt++) {
		found = http_cerver_events_count (server->http_cerver, events_channel);
		if (found != expected) (void) usleep (EVENTS_INTERVAL);
	}

	test_check_unsigned_eq (found, expected, NULL);

}

static size_t events_closed (const EventsServer *server, const HttpEventsClose reason) {

	return (size_t) __atomic_load_n (&server->http_cerver->events->n_closed[reason], __ATOMIC_RELAXED);

}

static void events_wait_closed (const EventsServer *server, const HttpEventsClose reason, const size_t expected) {

	for (unsigned int attempt = 0; (events_closed (server, reason) < expected) && (attempt < EVENTS_ATTEMPTS * test_time_scale ()); attempt++) {
		(void) usleep (EVENTS_INTERVAL);
	}

	test_check_unsigned_eq ((unsigned int) events_closed (server, reason), (unsigned int) expected, NULL);

}

static void events_wait_live (const unsigned int expected) {

	test_check_unsigned_eq (
		test_wait_counter (&events_live_count, expected, TEST_WAIT_SECONDS * test_time_scale ()), expected, NULL
	);

}

static void events_publish (const EventsServer *server, const unsigned int number, const char *data, const size_t length) {

	char id[EVENTS_ID_SIZE];
	(void) snprintf (id, sizeof (id), "%u", number);
	const HttpEvent event = { NULL, id, data ? data : id, data ? length : strlen (id) };

	__atomic_store_n (&events_saved, number, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (
		http_cerver_events_publish (server->http_cerver, events_channel, &event, NULL), HTTP_EVENT_PUBLISH_TAKEN, NULL
	);

}

#pragma endregion

#pragma region client

static void events_request (Http2TestClient *client, EventsText *text, const u32 stream_id, const unsigned int last) {

	(void) memset (text, 0, sizeof (EventsText));
	text->stream_id = stream_id;

	char path[EVENTS_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "/live/%u", last);

	http2_client_request (client, stream_id, "GET", path, NULL, 0, true);

}

// the first thing of a stream is the time to connect again
static void events_opened (EventsText *text) {

	char *end = text->opened ? NULL : strstr (text->text, "\n\n");
	if (end) {
		test_check_int_eq (strncmp (text->text, "retry: ", strlen ("retry: ")), 0, NULL);

		const size_t size = (size_t) (end - text->text) + 2;
		(void) memmove (text->text, text->text + size, text->size - size + 1);
		text->size -= size;
		text->opened = true;
	}

}

// takes a frame to the stream that it is of; returns false when none came in the time
static bool events_read (
	Http2TestClient *client, EventsText *texts, const unsigned int count, const bool opens, const int timeout
) {

	Http2TestFrame frame;
	const bool came = http2_client_next (client, &frame, timeout);

	if (came) {
		for (unsigned int idx = 0; idx < count; idx++) {
			EventsText *text = &texts[idx];
			if (text->stream_id != frame.header.stream_id) continue;

			if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
				test_check ((text->size + frame.header.length) < EVENTS_TEXT_SIZE, "too much text");
				(void) memcpy (text->text + text->size, frame.payload, frame.header.length);
				text->size += frame.header.length;
				text->text[text->size] = '\0';
				if (strncmp (text->text, "{", 1)) events_opened (text);

				// both windows are opened again, or only the one of the connection
				if (frame.header.length) {
					http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, (u32) frame.header.length);
					if (opens) http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, text->stream_id, (u32) frame.header.length);
				}
			}

			else if (frame.header.type == HTTP2_FRAME_TYPE_RST_STREAM) {
				text->reset = true;
			}

			if (((frame.header.type == HTTP2_FRAME_TYPE_DATA) || (frame.header.type == HTTP2_FRAME_TYPE_HEADERS))
				&& (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM)) text->ended = true;
		}

		http2_client_frame_delete (&frame);
	}

	return came;

}

// takes the first whole event out of the text; returns its number, 0 for none and for one without a number
static unsigned int events_take (EventsText *text, bool *taken) {

	unsigned int number = 0;

	char *end = strstr (text->text, "\n\n");
	*taken = (end != NULL);

	if (end) {
		if (!strncmp (text->text, "id: ", 4)) number = (unsigned int) atoi (text->text + 4);

		const size_t size = (size_t) (end - text->text) + 2;
		(void) memmove (text->text, text->text + size, text->size - size + 1);
		text->size -= size;
	}

	return number;

}

#pragma endregion

#pragma region tests

// many streams of a connection, an event for all of them, and a stream that its client resets
static void events_test_basic (void) {

	EventsServer server;
	events_server_start (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.auto_window = false;

	EventsText *texts = (EventsText *) calloc (EVENTS_STREAMS, sizeof (EventsText));
	for (unsigned int idx = 0; idx < EVENTS_STREAMS; idx++) events_request (&client, &texts[idx], 1 + (idx * 2), 0);

	events_wait_live (EVENTS_STREAMS);

	// the headers, and then the event in every one
	events_publish (&server, 1, NULL, 0);

	for (unsigned int idx = 0; idx < EVENTS_STREAMS; idx++) {
		while (!strstr (texts[idx].text, "\n\n")) {
			test_check_true (events_read (&client, texts, EVENTS_STREAMS, true, HTTP2_TEST_CLIENT_TIMEOUT));
		}

		test_check_str_eq (texts[idx].text, "id: 1\ndata: 1\n\n", NULL);
	}

	// the client leaves one, the other ones go on
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, texts[0].stream_id, HTTP2_ERROR_CANCEL);
	events_wait_closed (&server, HTTP_EVENTS_CLOSE_CLIENT, 1);
	events_wait_count (&server, EVENTS_STREAMS - 1);

	// the ones that the application closes end, and the connection is kept
	test_check_unsigned_eq (http_cerver_events_close (server.http_cerver, events_channel), EVENTS_STREAMS - 1, NULL);
	for (unsigned int idx = 1; idx < EVENTS_STREAMS; idx++) {
		while (!texts[idx].ended) test_check_true (events_read (&client, texts, EVENTS_STREAMS, true, HTTP2_TEST_CLIENT_TIMEOUT));
		test_check_false (texts[idx].reset);
	}

	(void) memset (&texts[0], 0, sizeof (EventsText));
	texts[0].stream_id = 1 + (EVENTS_STREAMS * 2);
	http2_client_request (&client, texts[0].stream_id, "GET", "/plain", NULL, 0, true);
	while (!texts[0].ended) test_check_true (events_read (&client, texts, 1, true, HTTP2_TEST_CLIENT_TIMEOUT));
	test_check_str_eq (texts[0].text, "{\"plain\": true}", NULL);

	free (texts);
	http2_client_close (&client);

	events_server_stop (&server);

}

// the frames that the client sent before were read by the server: the windows of what the client took are open again
static void events_windows_open (Http2TestClient *client) {

	static const u8 data[HTTP2_FRAME_PING_SIZE] = { 0 };
	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, data, HTTP2_FRAME_PING_SIZE);

	Http2TestFrame frame;
	test_check_true (http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT));
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_PING, NULL);
	test_check_true (frame.header.flags & HTTP2_FRAME_FLAG_ACK);
	http2_client_frame_delete (&frame);

}

// a burst that is faster than the loop does not close a client that reads, only the one that does not
static void events_test_burst (void) {

	EventsServer server;
	events_server_start (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.auto_window = false;

	EventsText *text = (EventsText *) calloc (1, sizeof (EventsText));
	events_request (&client, text, 1, 0);

	// the first burst fits in its window, that it never opens again
	Http2TestClient stuck;
	http2_client_connect (&stuck, server.port);
	http2_client_request (&stuck, 1, "GET", "/live/0", NULL, 0, true);
	events_wait_live (2);

	for (unsigned int round = 0; round < EVENTS_BURST_ROUNDS; round++) {
		for (unsigned int number = 1; number <= EVENTS_BURST; number++) events_publish (&server, number, NULL, 0);

		for (unsigned int number = 1; number <= EVENTS_BURST; number++) {
			bool taken = false;
			unsigned int found = events_take (text, &taken);
			while (!taken) {
				test_check_true (events_read (&client, text, 1, true, HTTP2_TEST_CLIENT_TIMEOUT));
				test_check_false (text->reset);
				found = events_take (text, &taken);
			}

			test_check_unsigned_eq (found, number, NULL);
		}

		events_windows_open (&client);
	}

	events_wait_closed (&server, HTTP_EVENTS_CLOSE_SLOW, 1);
	events_wait_count (&server, 1);

	free (text);
	http2_client_close (&client);
	http2_client_close (&stuck);

	events_wait_closed (&server, HTTP_EVENTS_CLOSE_CLIENT, 1);

	events_server_stop (&server);

}

// the window of a stream opens while the output of its connection waits for the socket: its event leaves after it
static void events_test_window (void) {

	EventsServer server;
	events_server_start (&server);

	Http2TestClient client;
	http2_client_open (&client, server.port);

	const int buffer = EVENTS_WINDOW_BUFFER;
	(void) setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (buffer));

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { EVENTS_WINDOW_SMALL };
	http2_client_start (&client, ids, values, 1);
	client.auto_window = false;

	EventsText *text = (EventsText *) calloc (1, sizeof (EventsText));
	events_request (&client, text, 1, 0);
	events_wait_live (1);

	char *data = (char *) malloc (EVENTS_WINDOW_EVENT);
	(void) memset (data, 'w', EVENTS_WINDOW_EVENT);
	events_publish (&server, 1, data, EVENTS_WINDOW_EVENT);

	// a response that is in the output whole, and that the socket does not take
	http2_client_hold (&client);
	http2_client_request (&client, 3, "GET", "/window", NULL, 0, true);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, EVENTS_WINDOW_LARGE);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, EVENTS_WINDOW_LARGE);
	http2_client_flush (&client);
	(void) usleep (EVENTS_WINDOW_PAUSE * test_time_scale ());

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, EVENTS_WINDOW_LARGE);
	(void) usleep (EVENTS_WINDOW_PAUSE * test_time_scale ());

	// nothing else is sent: a frame would wake its connection
	size_t received = 0;
	double answered = test_wait_now ();
	while (!strstr (text->text, "\n\n")) {
		Http2TestFrame frame;
		test_check_true (http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT));

		if ((frame.header.type == HTTP2_FRAME_TYPE_DATA) && (frame.header.stream_id == 1)) {
			(void) memcpy (text->text + text->size, frame.payload, frame.header.length);
			text->size += frame.header.length;
			text->text[text->size] = '\0';
			events_opened (text);
		}

		else if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
			received += frame.header.length;
			answered = test_wait_now ();
		}

		http2_client_frame_delete (&frame);
	}

	const double seconds = test_wait_now () - answered;
	(void) printf ("events: %.3f seconds after the response\n", seconds);
	test_check (seconds < (EVENTS_WINDOW_SECONDS * test_time_scale ()), "the event waited with its window open");
	test_check_unsigned_eq ((unsigned int) received, EVENTS_WINDOW_RESPONSE, "the response was not before the event");

	free (data);
	free (text);
	http2_client_close (&client);

	events_wait_closed (&server, HTTP_EVENTS_CLOSE_CLIENT, 1);

	events_server_stop (&server);

}

// a stream whose window is closed is slow, and the other one of the same connection gets everything
static void events_test_blocked (void) {

	EventsServer server;
	events_server_start (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.auto_window = false;

	EventsText *texts = (EventsText *) calloc (2, sizeof (EventsText));
	events_request (&client, &texts[0], 1, 0);
	events_wait_count (&server, 1);

	// the window of the second one opens only for it
	EventsText *open = &texts[1];
	events_request (&client, open, 3, 0);
	events_wait_live (2);

	char *data = (char *) malloc (EVENTS_LARGE_SIZE);
	(void) memset (data, 'e', EVENTS_LARGE_SIZE);

	for (unsigned int number = 1; number <= EVENTS_LARGE_TOTAL; number++) {
		events_publish (&server, number, data, EVENTS_LARGE_SIZE);

		bool taken = false;
		unsigned int found = events_take (open, &taken);
		while (!taken) {
			Http2TestFrame frame;
			test_check_true (http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT));

			if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
				http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, (u32) frame.header.length);

				if (frame.header.stream_id == open->stream_id) {
					http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, open->stream_id, (u32) frame.header.length);
					(void) memcpy (open->text + open->size, frame.payload, frame.header.length);
					open->size += frame.header.length;
					open->text[open->size] = '\0';
					events_opened (open);
				}
			}

			else if (frame.header.type == HTTP2_FRAME_TYPE_RST_STREAM) {
				test_check_unsigned_eq (frame.header.stream_id, texts[0].stream_id, "only the slow one is cut");
				texts[0].reset = true;
			}

			http2_client_frame_delete (&frame);

			found = events_take (open, &taken);
		}

		test_check_unsigned_eq (found, number, NULL);
	}

	events_wait_closed (&server, HTTP_EVENTS_CLOSE_SLOW, 1);
	while (!texts[0].reset) test_check_true (events_read (&client, texts, 2, true, HTTP2_TEST_CLIENT_TIMEOUT));
	test_check_unsigned_eq (http_cerver_events_count (server.http_cerver, events_channel), 1, NULL);

	free (data);
	free (texts);
	http2_client_close (&client);

	events_wait_closed (&server, HTTP_EVENTS_CLOSE_CLIENT, 1);

	events_server_stop (&server);

}

// the handler that waits for a client goes on when the client resets the stream
static void events_test_left (void) {

	EventsServer server;
	events_server_start (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.auto_window = false;

	events_filled = 0;
	http2_client_request (&client, 1, "GET", "/fill", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&events_filled, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	test_check_unsigned_eq (test_wait_counter (&events_filled, 2, TEST_WAIT_SECONDS * test_time_scale ()), 2, NULL);
	events_wait_closed (&server, HTTP_EVENTS_CLOSE_CLIENT, 1);

	http2_client_close (&client);
	events_server_stop (&server);

}

static void *events_reader_run (void *reader_ptr) {

	EventsReader *reader = (EventsReader *) reader_ptr;
	EventsText *text = (EventsText *) calloc (1, sizeof (EventsText));

	Http2TestClient client;
	http2_client_connect (&client, reader->port);
	client.auto_window = false;

	unsigned int last = 0;
	unsigned int highest = 0;
	u32 stream_id = 1;

	while (highest < EVENTS_TOTAL) {
		// half of the times the whole connection leaves
		if (stream_id >= (HTTP2_TEST_CLIENT_STREAM_IDS / 2)) {
			http2_client_close (&client);
			http2_client_connect (&client, reader->port);
			client.auto_window = false;
			stream_id = 1;
		}

		events_request (&client, text, stream_id, last);
		reader->requests += 1;

		const unsigned int cut = 1 + ((unsigned int) rand_r (&reader->seed) % EVENTS_CUT);
		unsigned int count = 0;
		while ((count < cut) && (highest < EVENTS_TOTAL) && !text->ended && !text->reset) {
			bool taken = false;
			const unsigned int number = events_take (text, &taken);

			if (number) {
				last = number;
				test_check (last <= (highest + 1), "an event was lost");
				if (last > highest) highest = last;
				count += 1;
			}

			else if (!taken) test_check_true (events_read (&client, text, 1, true, HTTP2_TEST_CLIENT_TIMEOUT));
		}

		if (!text->ended && !text->reset) {
			http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, HTTP2_ERROR_CANCEL);
		}

		stream_id += 2;
	}

	http2_client_close (&client);
	free (text);

	return NULL;

}

// the test that decides, with streams that the client resets
static void events_test_none_lost (void) {

	EventsServer server;
	events_server_start (&server);

	EventsReader readers[EVENTS_CLIENTS];
	for (unsigned int idx = 0; idx < EVENTS_CLIENTS; idx++) {
		readers[idx].port = server.port;
		readers[idx].seed = idx + 1;
		readers[idx].requests = 0;
		test_check_int_eq (pthread_create (&readers[idx].thread, NULL, events_reader_run, &readers[idx]), 0, NULL);
	}

	for (unsigned int number = 1; number <= EVENTS_TOTAL; number++) {
		events_publish (&server, number, NULL, 0);
		(void) usleep (EVENTS_PUBLISH_PAUSE);
	}

	unsigned int requests = 0;
	for (unsigned int idx = 0; idx < EVENTS_CLIENTS; idx++) {
		test_check_int_eq (pthread_join (readers[idx].thread, NULL), 0, NULL);
		requests += readers[idx].requests;
	}

	(void) printf ("events: %u streams of %d clients, none lost\n", requests, EVENTS_CLIENTS);

	events_wait_count (&server, 0);
	events_server_stop (&server);

}

static void events_test_stop (void) {

	EventsServer server;
	events_server_start (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.auto_window = false;
	client.keep_goaways = true;
	client.answer_pings = true;

	EventsText *texts = (EventsText *) calloc (EVENTS_STREAMS, sizeof (EventsText));
	for (unsigned int idx = 0; idx < EVENTS_STREAMS; idx++) events_request (&client, &texts[idx], 1 + (idx * 2), 0);
	events_wait_live (EVENTS_STREAMS);

	events_publish (&server, 1, NULL, 0);

	pthread_t stop;
	const double start = test_wait_now ();
	test_check_int_eq (pthread_create (&stop, NULL, events_stop_thread, &server), 0, NULL);

	for (unsigned int idx = 0; idx < EVENTS_STREAMS; idx++) {
		while (!texts[idx].ended) test_check_true (events_read (&client, texts, EVENTS_STREAMS, true, HTTP2_TEST_CLIENT_TIMEOUT));

		test_check_int_eq (strncmp (texts[idx].text, "id: 1\ndata: 1\n\nretry: ", strlen ("id: 1\ndata: 1\n\nretry: ")), 0, NULL);
	}

	http2_client_close (&client);
	test_check_int_eq (pthread_join (stop, NULL), 0, NULL);
	test_check ((test_wait_now () - start) < (EVENTS_DRAIN_TIMEOUT * test_time_scale ()), "the streams held the stop");

	free (texts);

}

#pragma endregion

void http2_tests_events (void) {

	(void) printf ("Testing HTTP/2 live events...\n");

	events_test_basic ();
	events_test_burst ();
	events_test_window ();
	events_test_blocked ();
	events_test_left ();
	events_test_none_lost ();
	events_test_stop ();

	(void) printf ("Done!\n");

}
