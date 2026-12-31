#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/listener.h>
#include <cerver/events/events.h>
#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include <cerver/http/core/context.h>
#include "cerver/http/core/handler.h"
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>

#include "cerver/http/http2/internal.h"
#include "cerver/http/websockets/internal.h"

#include "../handler.h"
#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// a connection of HTTP/2 in an event loop that runs in the thread of the test: its clock only moves when the test
// moves it, so a time of minutes takes none, and what a handler can not do with the public API is given to its stream

#define LOOP_TEST_PORT						8080
#define LOOP_TEST_QUEUE						2

#define LOOP_TEST_SERVER					0
#define LOOP_TEST_CLIENT					1

// where the clock starts, and the milliseconds that a timer can be late: the ticks of the wheel
#define LOOP_TEST_CLOCK_START				(1 << 20)
#define LOOP_TEST_LATE						(2 * EVENT_WHEEL_TICK)

// the steps that take everything that the loop can do without its client, and the milliseconds of each wait
#define LOOP_TEST_STEPS						(1 << 5)
#define LOOP_TEST_STEP_WAIT					1

#define LOOP_TEST_SEND_TIMEOUT				10000

// the seconds that a connection is kept idle: more than the ones that are left of the time to send when the second
// response of a test starts, and less than all of them
#define LOOP_TEST_KEEP_ALIVE				6
#define LOOP_TEST_KEEP_ALIVE_SHORT			1
#define LOOP_TEST_MILLISECONDS				1000

// a message of a WebSocket that leaves a large buffer, in one frame
#define LOOP_TEST_SOCKET_MESSAGE			((1 << 14) - CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE)

// a response that is deferred has less time to be sent than its connection
#define LOOP_TEST_DEFERRED_TIMEOUT			2000

// the times of the test of the stream that is starved, inside the first and the second send timeouts of its response
#define LOOP_TEST_STARVED_FIRST_READ		4000
#define LOOP_TEST_STARVED_FIRST_OPEN		5000
#define LOOP_TEST_STARVED_SECOND_READ		12000
#define LOOP_TEST_STARVED_SECOND_OPEN		15000

// the window of its streams, more than the bytes that rearm a response; the few bytes that open it again; and the
// bytes that its client reads at once, more than what waits in the output and in the sockets
#define LOOP_TEST_STARVED_WINDOW			(1 << 15)
#define LOOP_TEST_STARVED_FEW				100

// less than the room that a loop keeps for the next parts of a response that are joined
#define LOOP_TEST_SMALL_CAPACITY			(1 << 13)
#define LOOP_TEST_STARVED_READ				(1 << 20)
#define LOOP_TEST_STARVED_OPEN				(1 << 30)

// the time of a header block, and when the rest of the frame that starts it arrives
#define LOOP_TEST_HEADERS_TIMEOUT			10000
#define LOOP_TEST_HEADERS_SHORT				2000
#define LOOP_TEST_HEADERS_REST				8000
#define LOOP_TEST_HEADERS_FRAGMENT			(1 << 4)

// fewer bytes than the ones that a PING has
#define LOOP_TEST_PING_SHORT				4

#define LOOP_TEST_LARGE_SIZE				(1 << 24)
#define LOOP_TEST_HEAD_SIZE					(1 << 6)

// two responses that fit in the output of their connection, whose socket takes few bytes; what the client reads first
// is more than one of them, and when it does
#define LOOP_TEST_SOCKET_SIZE				(1 << 13)
#define LOOP_TEST_WAITS_SIZE				(3 << 15)
#define LOOP_TEST_WAITS_READ				(1 << 17)
#define LOOP_TEST_WAITS_SECOND				5000

// the bodies that are held: the window of their streams, the limit of their connection, the bytes that each one
// sends first, and the milliseconds between the bytes of the ones that are not held
#define LOOP_TEST_HOLD_WINDOW				(1 << 12)
#define LOOP_TEST_HOLD_LIMIT				(3 * LOOP_TEST_HOLD_WINDOW)
#define LOOP_TEST_HOLD_PART					2100
#define LOOP_TEST_HOLD_PAUSE				4000

// a header that is told apart from what the buffers of a loop had
#define LOOP_TEST_MARK						'M'
#define LOOP_TEST_MARK_SIZE					200

#define LOOP_TEST_STATUS_OK					200
#define LOOP_TEST_STATUS_TIMEOUT			408
#define LOOP_TEST_STATUS_UNAVAILABLE		503

static const char loop_test_text[] = "the body of a response";

// a head that says less bytes than the ones that follow it
static const char loop_test_length_name[] = "content-length";
static const char loop_test_length_value[] = "2";

static Cerver *loop_cerver = NULL;
static EventDispatcher loop_dispatcher;
static EventLoop *loop_events = NULL;

static u64 loop_now = 0;

// the request whose response a test completes
static CerverHttpContext *loop_context = NULL;

#pragma region loop

static u64 loop_test_clock (void) {

	return loop_now;

}

static void loop_test_step (void) {

	(void) event_loop_step (loop_events, LOOP_TEST_STEP_WAIT);

}

// the loop does everything that it can do without its client
static void loop_test_settle (void) {

	for (unsigned int steps = 0; steps < LOOP_TEST_STEPS; steps++) loop_test_step ();

}

static void loop_test_clock_move (const u64 when) {

	loop_now = LOOP_TEST_CLOCK_START + when;

	loop_test_settle ();

}

static void loop_test_text_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, loop_test_text, sizeof (loop_test_text) - 1);

}

static void loop_test_body_send (CerverHttpContext *context, const size_t size) {

	char *body = (char *) calloc (size, sizeof (char));
	test_check_ptr (body);

	(void) cerver_http_response_send_text (context, body, size);

	free (body);

}

static void loop_test_large_handler (CerverHttpContext *context) {

	loop_test_body_send (context, LOOP_TEST_LARGE_SIZE);

}

static void loop_test_waits_handler (CerverHttpContext *context) {

	loop_test_body_send (context, LOOP_TEST_WAITS_SIZE);

}

static void loop_test_bytes_give (CerverHttpContext *context, const char *data, const size_t size) {

	struct iovec bytes = { (void *) data, size };

	size_t sent = 0;
	int error = 0;
	test_check_unsigned_eq (http_connection_send (context->connection, &bytes, 1, &sent, &error), 0, NULL);

}

// a response that has more bytes after its end: too many to join the ones before them, so they are another part of
// its output
static void loop_test_after_handler (CerverHttpContext *context) {

	static const char after[HTTP_CONNECTION_OUTPUT_BATCH_SIZE] = { 0 };

	loop_test_text_handler (context);

	loop_test_bytes_give (context, after, sizeof (after));

}

// the head of a response of a stream as its connection takes it: the status, the flags, and each field with its lengths
static size_t loop_test_short_head (char *head) {

	const u32 status = LOOP_TEST_STATUS_OK;
	const u16 name = sizeof (loop_test_length_name) - 1;
	const u32 value = sizeof (loop_test_length_value) - 1;

	(void) memcpy (head, &status, sizeof (u32));
	head[sizeof (u32)] = 0;

	size_t size = HTTP_CONNECTION_HEAD_SIZE;
	(void) memcpy (head + size, &name, sizeof (u16));
	size += sizeof (u16);
	(void) memcpy (head + size, &value, sizeof (u32));
	size += sizeof (u32);
	(void) memcpy (head + size, loop_test_length_name, name);
	size += name;
	(void) memcpy (head + size, loop_test_length_value, value);

	return size + value;

}

// a response whose head says less bytes than its body
static void loop_test_longer_handler (CerverHttpContext *context) {

	char head[LOOP_TEST_HEAD_SIZE] = { 0 };
	const size_t size = loop_test_short_head (head);

	int error = 0;
	test_check_unsigned_eq (http_connection_send_head (context->connection, head, size, &error), 0, NULL);

	loop_test_bytes_give (context, loop_test_text, sizeof (loop_test_text) - 1);

	loop_test_text_handler (context);

}

static void loop_test_deferred_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);

	loop_context = context;

}

// the handlers of a WebSocket that ran
static unsigned int loop_test_socket_events = 0;

static void loop_test_on_open (CerverHttpWebSocket *web_socket) {

	(void) web_socket;

	loop_test_socket_events += 1;

}

static void loop_test_on_message (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *message, size_t length
) {

	(void) web_socket;
	(void) type;
	(void) message;
	(void) length;

	loop_test_socket_events += 1;

}

static void loop_test_on_close (CerverHttpWebSocket *web_socket, u16 code, const char *reason, size_t length) {

	(void) web_socket;
	(void) code;
	(void) reason;
	(void) length;

	loop_test_socket_events += 1;

}

static unsigned int loop_test_gone_count = 0;

static void loop_test_gone (CerverHttpContext *context, void *data) {

	test_check_ptr_eq (data, &loop_test_gone_count);
	test_check_true (cerver_http_context_client_is_gone (context));

	loop_test_gone_count += 1;

	(void) cerver_http_context_complete (context);

}

// GET /loop/gone: nothing is written, only its client ends it
static void loop_test_gone_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_on_client_gone (context, loop_test_gone, &loop_test_gone_count), 1, NULL);
	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);
	test_check_unsigned_eq (cerver_http_context_on_client_gone (context, loop_test_gone, &loop_test_gone_count), 0, NULL);

}

static void loop_test_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "loop");
	test_check_ptr (group);

	test_check_ptr (cerver_http_group_get (group, "text", loop_test_text_handler));
	test_check_ptr (cerver_http_group_post (group, "text", loop_test_text_handler));
	test_check_ptr (cerver_http_group_get (group, "large", loop_test_large_handler));
	test_check_ptr (cerver_http_group_get (group, "waits", loop_test_waits_handler));
	test_check_ptr (cerver_http_group_get (group, "gone", loop_test_gone_handler));

	CerverHttpEndpoint *deferred = cerver_http_group_get (group, "deferred", loop_test_deferred_handler);
	test_check_ptr (deferred);
	cerver_http_endpoint_set_send_timeout_milliseconds (deferred, LOOP_TEST_DEFERRED_TIMEOUT);

	CerverHttpWebSocketHandlers handlers;
	(void) memset (&handlers, 0, sizeof (CerverHttpWebSocketHandlers));
	handlers.on_open = loop_test_on_open;
	handlers.on_message = loop_test_on_message;
	handlers.on_close = loop_test_on_close;

	CerverHttpEndpoint *web_socket = cerver_http_group_web_socket_add (group, "socket", &handlers);
	test_check_ptr (web_socket);
	cerver_http_endpoint_set_pool (web_socket, HTTP_POOL_DEFAULT_NAME);

	test_check_ptr (cerver_http_group_get (group, "after", loop_test_after_handler));
	test_check_ptr (cerver_http_group_get (group, "longer", loop_test_longer_handler));

}

// a cerver that is not started: its loop runs in the test
static CerverHttp *loop_test_cerver_create (void) {

	loop_cerver = cerver_create (
		CERVER_TYPE_WEB, "http2-loop-test", LOOP_TEST_PORT, PROTOCOL_TCP, false, LOOP_TEST_QUEUE
	);
	test_check_ptr (loop_cerver);

	cerver_set_events_backend (loop_cerver, test_events_backend ());

	CerverHttp *http_cerver = cerver_http_get (loop_cerver);

	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);
	test_check_unsigned_eq (cerver_http_set_handlers_pool (http_cerver, HTTP_POOL_LOOP_NAME), 0, NULL);

	loop_test_routes (http_cerver);

	return http_cerver;

}

// starts the loop of the cerver, and a client whose settings were exchanged
static void loop_test_start (
	CerverHttp *http_cerver, Http2TestClient *client, const u16 *ids, const u32 *values, const unsigned int count
) {

	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);

	event_dispatcher_inline (&loop_dispatcher);

	loop_events = event_loop_create (loop_cerver, &loop_dispatcher);
	test_check_ptr (loop_events);

	loop_now = LOOP_TEST_CLOCK_START;
	event_loop_set_clock (loop_events, loop_test_clock);

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	const int size = LOOP_TEST_SOCKET_SIZE;
	test_check_int_eq (setsockopt (fds[LOOP_TEST_SERVER], SOL_SOCKET, SO_SNDBUF, &size, sizeof (size)), 0, NULL);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	test_check_unsigned_eq (event_loop_adopt (loop_events, fds[LOOP_TEST_SERVER], &address, CERVER_LISTENER_MAIN), 0, NULL);

	http2_client_adopt (client, fds[LOOP_TEST_CLIENT], loop_test_step);
	http2_client_start (client, ids, values, count);

	loop_test_settle ();

}

static Http2Stats loop_test_stats (void) {

	Http2Stats stats;
	(void) memset (&stats, 0, sizeof (Http2Stats));

	test_check_unsigned_eq (cerver_http_get_http2_stats (cerver_http_get (loop_cerver), &stats), 0, NULL);

	return stats;

}

static void loop_test_end (Http2TestClient *client) {

	http2_client_close (client);

	for (
		unsigned int steps = 0;
		(event_loop_connections (loop_events) || loop_events->n_ending) && (steps < LOOP_TEST_STEPS);
		steps++
	) {
		loop_test_step ();
	}

	test_check_unsigned_eq (event_loop_connections (loop_events), 0, NULL);
	test_check_unsigned_eq (loop_events->n_ending, 0, NULL);

	event_loop_delete (loop_events);
	loop_events = NULL;

	cerver_delete (loop_cerver);
	loop_cerver = NULL;

}

// reads the frames of a response that is still being sent until it took some bytes of it; the ones of the other
// streams are not expected, only their resets are told
static bool loop_test_read (Http2TestClient *client, const size_t bytes, const u32 stream_id) {

	bool reset = false;
	size_t received = 0;

	Http2TestFrame frame;
	while (received < bytes) {
		http2_client_expect (client, &frame);

		test_check_true (frame.header.type != HTTP2_FRAME_TYPE_GOAWAY);

		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) received += frame.header.length;

		if ((frame.header.type == HTTP2_FRAME_TYPE_RST_STREAM) && (frame.header.stream_id == stream_id)) {
			test_check_unsigned_eq (http2_frame_word_read (frame.payload), HTTP2_ERROR_CANCEL, NULL);

			reset = true;
		}

		http2_client_frame_delete (&frame);
	}

	return reset;

}

#pragma endregion

#pragma region times

// the time of an output that left is not the one of a connection without requests: a client that still reads what came
// after it is not idle, and it has its whole time once it read everything
static void test_loop_idle_output (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	cerver_http_set_send_timeout_milliseconds (http_cerver, LOOP_TEST_SEND_TIMEOUT);
	cerver_http_set_keep_alive_timeout (http_cerver, LOOP_TEST_KEEP_ALIVE);

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { LOOP_TEST_STARVED_READ };

	Http2TestClient client;
	loop_test_start (http_cerver, &client, ids, values, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, LOOP_TEST_STARVED_OPEN);

	// its frames wait for the client, with their time: the stream already ended for the cerver
	http2_client_request (&client, 1, "GET", "/loop/waits", NULL, 0, true);
	loop_test_settle ();

	// the ones of the second response follow them, and are still there when that time ends
	loop_test_clock_move (LOOP_TEST_WAITS_SECOND);
	http2_client_request (&client, 3, "GET", "/loop/waits", NULL, 0, true);
	loop_test_settle ();
	test_check_false (loop_test_read (&client, LOOP_TEST_WAITS_READ, 1));

	loop_test_clock_move (LOOP_TEST_SEND_TIMEOUT + LOOP_TEST_LATE);

	test_check_false (loop_test_read (&client, (2 * LOOP_TEST_WAITS_SIZE) - LOOP_TEST_WAITS_READ, 1));
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	const u64 read = LOOP_TEST_SEND_TIMEOUT + LOOP_TEST_LATE;
	loop_test_clock_move (read + (LOOP_TEST_KEEP_ALIVE * LOOP_TEST_MILLISECONDS) - LOOP_TEST_LATE);
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	loop_test_clock_move (read + (LOOP_TEST_KEEP_ALIVE * LOOP_TEST_MILLISECONDS) + LOOP_TEST_LATE);

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_GOAWAY, NULL);
	http2_client_frame_delete (&frame);

	loop_test_end (&client);

}

// a connection with a request that did not end is never idle, also when the time of an output that left ends later
// than the one of an idle connection
static void test_loop_idle_open (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	cerver_http_set_send_timeout_milliseconds (http_cerver, LOOP_TEST_SEND_TIMEOUT);
	cerver_http_set_keep_alive_timeout (http_cerver, LOOP_TEST_KEEP_ALIVE_SHORT);

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { LOOP_TEST_STARVED_OPEN };

	Http2TestClient client;
	loop_test_start (http_cerver, &client, ids, values, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, LOOP_TEST_STARVED_OPEN);

	http2_client_request (&client, 1, "GET", "/loop/deferred", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/loop/waits", NULL, 0, true);
	loop_test_settle ();
	test_check_ptr (loop_context);

	loop_test_clock_move (LOOP_TEST_WAITS_SECOND);
	http2_client_request (&client, 5, "GET", "/loop/waits", NULL, 0, true);
	loop_test_settle ();
	test_check_false (loop_test_read (&client, LOOP_TEST_WAITS_READ, 3));

	loop_test_clock_move (LOOP_TEST_SEND_TIMEOUT + LOOP_TEST_LATE);

	test_check_false (loop_test_read (&client, (2 * LOOP_TEST_WAITS_SIZE) - LOOP_TEST_WAITS_READ, 3));
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	loop_test_text_handler (loop_context);
	test_check_unsigned_eq (cerver_http_context_complete (loop_context), 0, NULL);
	loop_context = NULL;
	loop_test_settle ();

	// its headers are not decoded: the ones of the other responses were skipped
	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (frame.header.stream_id, 1, NULL);
	http2_client_frame_delete (&frame);

	loop_test_end (&client);

}

// opens the window of the first stream when the output has no place. What its client read left some, that is only
// taken with the next frame of the connection: the one of the second stream takes it
static void loop_test_starved_open (Http2TestClient *client, const u64 when) {

	loop_test_clock_move (when);

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, LOOP_TEST_STARVED_FEW);
	loop_test_settle ();

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, LOOP_TEST_STARVED_FEW);
	loop_test_settle ();

}

// the times of a stream that is starved: the one in which it moved, the ones that it gets because the other stream of
// its connection has the turns, and the one at whose end it is cancelled
#define LOOP_TEST_STARVED_TIMES				(HTTP2_OUTPUT_YIELDED_LIMIT + 2)

// the response of a stream gets its whole time to be sent again when it moved since that time started. One that is
// starved by the other stream of its connection also gets it, a few times in a row, and then it is cancelled
static void test_loop_output_starved (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	cerver_http_set_send_timeout_milliseconds (http_cerver, LOOP_TEST_SEND_TIMEOUT);

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { LOOP_TEST_STARVED_WINDOW };

	Http2TestClient client;
	loop_test_start (http_cerver, &client, ids, values, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, LOOP_TEST_STARVED_OPEN);

	// the first response takes its whole window, and the second one fills the output of the connection
	http2_client_request (&client, 1, "GET", "/loop/large", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/loop/large", NULL, 0, true);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, LOOP_TEST_STARVED_OPEN);
	loop_test_settle ();

	// the client reads, so the time of the connection starts again. The window of the first stream opens when the
	// output is full: it is open at the end of its time, and nothing of it is sent
	loop_test_clock_move (LOOP_TEST_STARVED_FIRST_READ);
	test_check_false (loop_test_read (&client, LOOP_TEST_STARVED_READ, 1));

	loop_test_starved_open (&client, LOOP_TEST_STARVED_FIRST_OPEN);

	// it moved in its first time: it gets another one
	loop_test_clock_move (LOOP_TEST_SEND_TIMEOUT + LOOP_TEST_LATE);

	// the few bytes of its window are all that it sends in each one of the next ones
	for (u64 times = 2; times <= LOOP_TEST_STARVED_TIMES; times++) {
		const u64 passed = (times - 2) * (LOOP_TEST_SEND_TIMEOUT + LOOP_TEST_LATE);

		loop_test_clock_move (passed + LOOP_TEST_STARVED_SECOND_READ);
		test_check_false (loop_test_read (&client, LOOP_TEST_STARVED_READ, 1));
		test_check_true (loop_test_stats ().n_timeout_streams == 0);

		// it also reads later: its connection has its own time
		loop_test_clock_move (passed + LOOP_TEST_STARVED_SECOND_OPEN);
		test_check_false (loop_test_read (&client, LOOP_TEST_STARVED_READ, 1));

		loop_test_starved_open (&client, passed + LOOP_TEST_STARVED_SECOND_OPEN);

		loop_test_clock_move (times * (LOOP_TEST_SEND_TIMEOUT + LOOP_TEST_LATE));
	}

	test_check_true (loop_test_read (&client, LOOP_TEST_STARVED_READ, 1));

	const Http2Stats stats = loop_test_stats ();
	test_check_true (stats.n_timeout_streams == 1);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	loop_test_end (&client);

}

// what the other responses sent before a deferred one started to wait is not a turn that it gave: it is cancelled at the
// end of its first time
static void test_loop_output_deferred (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	cerver_http_set_send_timeout_milliseconds (http_cerver, LOOP_TEST_SEND_TIMEOUT);

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { LOOP_TEST_STARVED_READ };

	Http2TestClient client;
	loop_test_start (http_cerver, &client, ids, values, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, LOOP_TEST_STARVED_OPEN);

	http2_client_request (&client, 1, "GET", "/loop/deferred", NULL, 0, true);
	loop_test_settle ();
	test_check_ptr (loop_context);

	// the output of the connection is full, and its client does not read it
	http2_client_request (&client, 3, "GET", "/loop/large", NULL, 0, true);
	loop_test_settle ();

	// what was left of the output is taken with the next frame of the connection
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, LOOP_TEST_STARVED_FEW);
	loop_test_settle ();

	loop_test_waits_handler (loop_context);
	loop_test_settle ();
	test_check_true (loop_test_stats ().n_timeout_streams == 0);

	loop_test_clock_move (LOOP_TEST_DEFERRED_TIMEOUT + LOOP_TEST_LATE);

	const Http2Stats stats = loop_test_stats ();
	test_check_true (stats.n_timeout_streams == 1);
	test_check_true (stats.n_connection_errors == 0);

	test_check_unsigned_eq (cerver_http_context_complete (loop_context), 1, NULL);
	loop_context = NULL;
	loop_test_settle ();

	loop_test_end (&client);

}

// what the pool of a test does with the next job that it gets, and then it is the inline one again
typedef enum LoopTestPlace {

	LOOP_TEST_PLACE_RUNS		= 0,
	// it has no place for it
	LOOP_TEST_PLACE_FULL		= 1,
	// it takes it, and it never runs: it was drained
	LOOP_TEST_PLACE_DROPS		= 2

} LoopTestPlace;

static LoopTestPlace loop_test_place = LOOP_TEST_PLACE_RUNS;

static unsigned int loop_test_submit (EventDispatcher *dispatcher, HttpConnection *connection) {

	(void) dispatcher;

	const LoopTestPlace place = loop_test_place;
	loop_test_place = LOOP_TEST_PLACE_RUNS;

	switch (place) {
		case LOOP_TEST_PLACE_RUNS: http_connection_work (connection); break;
		case LOOP_TEST_PLACE_DROPS: http_connection_work_dropped (connection); break;

		default: break;
	}

	return (place == LOOP_TEST_PLACE_FULL) ? 1 : 0;

}

static void loop_test_status_check (Http2TestClient *client, const u32 stream_id, const unsigned int status) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check_true (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.status, status, NULL);
	http2_client_response_end (&response);

}

// a request that ended, whatever its pool did with it, left the part of its connection
static void loop_test_place_check (
	Http2TestClient *client, const Http2Connection *connection, const u32 stream_id,
	const LoopTestPlace place, const unsigned int status
) {

	loop_test_place = place;

	http2_client_request (client, stream_id, "GET", "/loop/text", NULL, 0, true);
	loop_test_settle ();

	// the pool has a place again for the one that waits
	event_loop_space (loop_events, EVENT_LOOP_LANE_DEFAULT);
	loop_test_settle ();

	loop_test_status_check (client, stream_id, status);

	test_check_unsigned_eq (connection->turns[EVENT_LOOP_LANE_DEFAULT].n_running, 0, NULL);

}

// the job of a WebSocket that the pool has, until the test runs it
static void *loop_test_job_owner = NULL;
static void (*loop_test_job_work) (void *owner) = NULL;

static unsigned int loop_test_submit_owner (
	EventDispatcher *dispatcher, void *owner, void (*work) (void *owner), void (*dropped) (void *owner)
) {

	(void) dispatcher;
	(void) dropped;

	const unsigned int retval = loop_test_job_owner ? 1 : 0;
	if (!retval) {
		loop_test_job_owner = owner;
		loop_test_job_work = work;
	}

	return retval;

}

// the pool has one job of the connection until it runs, and then none
static const EventTurn *loop_test_job_check (void) {

	loop_test_settle ();
	test_check_ptr (loop_test_job_owner);

	const CerverHttpWebSocket *web_socket = (const CerverHttpWebSocket *) loop_test_job_owner;
	const EventTurn *turn = &web_socket->tunnel->carrier->http2->turns[EVENT_LOOP_LANE_DEFAULT];
	test_check_unsigned_eq (turn->n_running, 1, NULL);

	void *owner = loop_test_job_owner;
	loop_test_job_owner = NULL;
	loop_test_job_work (owner);

	loop_test_settle ();
	test_check_unsigned_eq (turn->n_running, 0, NULL);

	return turn;

}

// opens a WebSocket in the first stream of the client, whose handlers run when the test runs the jobs of the pool
static Http2Stream *loop_test_socket_open (Http2TestClient *client) {

	loop_dispatcher.submit = loop_test_submit;
	loop_dispatcher.submit_owner = loop_test_submit_owner;
	loop_dispatcher.n_threads = 1;
	loop_dispatcher.in_loop = false;

	loop_test_socket_events = 0;

	const Http2TestField fields[] = {
		{ ":method", "CONNECT" }, { ":scheme", "http" }, { ":path", "/loop/socket" }, { ":authority", "localhost" },
		{ ":protocol", "websocket" }, { "sec-websocket-version", "13" }
	};
	http2_client_send_headers (client, 1, fields, sizeof (fields) / sizeof (Http2TestField), false);

	loop_test_settle ();

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	Http2TestFrame frame;
	http2_client_expect (client, &frame);
	http2_client_response_frame (client, &response, &frame);
	http2_client_frame_delete (&frame);
	test_check_unsigned_eq (response.status, LOOP_TEST_STATUS_OK, NULL);
	http2_client_response_end (&response);

	test_check_ptr (loop_test_job_owner);
	Http2Stream *stream = ((const CerverHttpWebSocket *) loop_test_job_owner)->tunnel->stream;

	// its on_open ()
	(void) loop_test_job_check ();
	test_check_unsigned_eq (loop_test_socket_events, 1, NULL);

	return stream;

}

static void loop_test_socket_send (
	Http2TestClient *client, const CerverHttpWebSocketOpcode opcode, const void *payload, const size_t size
) {

	u8 *bytes = (u8 *) malloc (CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE + size);
	test_check_ptr (bytes);

	http2_client_send_data (client, 1, bytes, raw_frame (bytes, true, false, opcode, payload, size, true), false);

	free (bytes);

}

// its client leaves, and its on_close () runs
static const EventTurn *loop_test_socket_end (Http2TestClient *client) {

	const unsigned int events = loop_test_socket_events;

	http2_client_send_word (client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	const EventTurn *turn = loop_test_job_check ();
	test_check_unsigned_eq (loop_test_socket_events, events + 1, NULL);

	return turn;

}

// a stream whose client does not open its window holds the bytes of its response, not room for more of them
static void test_loop_output_deferred_small (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { 0 };

	Http2TestClient client;
	loop_test_start (http_cerver, &client, ids, values, 1);

	http2_client_request (&client, 1, "GET", "/loop/deferred", NULL, 0, true);
	loop_test_settle ();
	test_check_ptr (loop_context);

	test_check_unsigned_eq (cerver_http_response_stream_begin (loop_context), 0, NULL);
	loop_test_settle ();

	test_check_unsigned_eq (cerver_http_response_stream_write (loop_context, loop_test_text, 1), 0, NULL);
	loop_test_settle ();

	const HttpConnectionOutput *output = loop_context->connection->output_head;
	test_check_ptr (output);
	test_check_true (output->capacity < LOOP_TEST_SMALL_CAPACITY);

	(void) cerver_http_context_complete (loop_context);
	loop_context = NULL;
	loop_test_settle ();

	loop_test_end (&client);

}

// the handlers of a WebSocket of a stream are of the part of its connection while they run in a pool
static void test_loop_turns_tunnel (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	(void) loop_test_socket_open (&client);

	loop_test_socket_send (&client, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, loop_test_text, sizeof (loop_test_text) - 1);
	(void) loop_test_job_check ();
	test_check_unsigned_eq (loop_test_socket_events, 2, NULL);

	// its on_close (), and the connection goes on without it
	const EventTurn *turn = loop_test_socket_end (&client);

	http2_client_request (&client, 3, "GET", "/loop/text", NULL, 0, true);
	loop_test_settle ();
	loop_test_status_check (&client, 3, LOOP_TEST_STATUS_OK);
	test_check_unsigned_eq (turn->n_running, 0, NULL);

	loop_test_end (&client);

}

// each output of a WebSocket of a stream counts its own progress and the turns that it gives up
static void test_loop_tunnel_output (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	Http2Stream *stream = loop_test_socket_open (&client);
	CerverHttpWebSocket *web_socket = stream->tunnel.web_socket;

	stream->yielded = HTTP2_OUTPUT_YIELDED_LIMIT;
	stream->framed_armed = stream->framed + HTTP2_OUTPUT_PROGRESS_BYTES;

	loop_test_socket_send (&client, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, NULL, 0);
	loop_test_settle ();

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);
	http2_client_frame_delete (&frame);

	test_check_unsigned_eq (stream->yielded, 0, NULL);
	test_check_true (stream->framed_armed < stream->framed);

	// a deadline that ends after its progress starts again, and counts from there
	stream->framed = stream->framed_armed + HTTP2_OUTPUT_PROGRESS_BYTES;
	test_check_true (web_socket->transport->output_waits (web_socket));
	test_check_unsigned_eq (stream->framed_armed, stream->framed, NULL);
	test_check_false (web_socket->transport->output_waits (web_socket));

	// with a window closed there is no other one, as much as its client took
	const i64 window = stream->send_window;
	stream->framed += HTTP2_OUTPUT_PROGRESS_BYTES;
	stream->send_window = 0;
	test_check_false (web_socket->transport->output_waits (web_socket));
	stream->send_window = window;
	test_check_true (web_socket->transport->output_waits (web_socket));

	// the end of a client that left is told by its stream, never by the deadline
	stream->reset = true;
	test_check_true (web_socket->transport->output_waits (web_socket));
	stream->reset = false;

	// the event of the PING
	(void) loop_test_job_check ();

	(void) loop_test_socket_end (&client);

	loop_test_end (&client);

}

// a WebSocket of a stream that waits for its client keeps no memory of a large message
static void test_loop_tunnel_rest (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	const HttpConnection *connection = loop_test_socket_open (&client)->connection;

	u8 *message = (u8 *) calloc (LOOP_TEST_SOCKET_MESSAGE, sizeof (u8));
	test_check_ptr (message);
	loop_test_socket_send (&client, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, message, LOOP_TEST_SOCKET_MESSAGE);
	free (message);

	(void) loop_test_job_check ();
	test_check_unsigned_eq (loop_test_socket_events, 2, NULL);

	test_check_true (connection->pending.size < LOOP_TEST_SOCKET_MESSAGE);
	test_check_true (connection->incoming.size < LOOP_TEST_SOCKET_MESSAGE);

	(void) loop_test_socket_end (&client);

	loop_test_end (&client);

}

// a request with a header full of a mark, in one frame or with the last byte of its block in a CONTINUATION frame. Its
// values are the ones of its stream, so none of them is in the table of the connection
static void loop_test_mark_request (Http2TestClient *client, const u32 stream_id, const bool pieces) {

	char mark[LOOP_TEST_MARK_SIZE + 1];
	(void) memset (mark, LOOP_TEST_MARK, LOOP_TEST_MARK_SIZE);
	mark[LOOP_TEST_MARK_SIZE] = '\0';

	char last[] = "0";
	last[0] = (char) (last[0] + stream_id);
	mark[0] = last[0];

	const Http2TestField fields[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/loop/text" }, { ":authority", "localhost" },
		{ "cookie", mark }, { "cookie", "last=1" }, { "x-mark", mark }, { "x-last", last }
	};
	const unsigned int count = sizeof (fields) / sizeof (Http2TestField);

	if (pieces) {
		size_t size = 0;
		const u8 *block = http2_client_block (client, fields, count, &size);

		http2_client_send_frame (
			client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, stream_id, block, size - 1
		);
		http2_client_send_frame (
			client, HTTP2_FRAME_TYPE_CONTINUATION, HTTP2_FRAME_FLAG_END_HEADERS, stream_id, block + size - 1, 1
		);
	}

	else http2_client_send_headers (client, stream_id, fields, count, true);

	loop_test_settle ();
	loop_test_status_check (client, stream_id, LOOP_TEST_STATUS_OK);

}

// a connection and a WebSocket that wait idle have no memory of the last thing that they received
static void test_loop_idle_received (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	Http2Stream *stream = loop_test_socket_open (&client);
	const Http2Connection *connection = stream->connection->carrier->http2;
	test_check_null_ptr (connection->block.bytes);

	loop_test_mark_request (&client, 3, false);
	test_check_null_ptr (connection->block.bytes);

	loop_test_mark_request (&client, 5, true);
	test_check_null_ptr (connection->block.bytes);

	const CerverHttpWebSocket *web_socket = stream->tunnel.web_socket;
	loop_test_socket_send (&client, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, loop_test_text, sizeof (loop_test_text) - 1);
	(void) loop_test_job_check ();
	test_check_unsigned_eq (loop_test_socket_events, 2, NULL);
	test_check_null_ptr (web_socket->receiver.message);

	(void) loop_test_socket_end (&client);

	loop_test_end (&client);

}

// a buffer of a loop that nobody uses has nothing of who used it; a loop that does not recycle has no buffer
static void loop_test_buffer_check (const void *bytes, const size_t size) {

	if (loop_events->recycle_limit) {
		test_check_ptr (bytes);

		bool clean = true;
		for (size_t idx = 0; clean && (idx < size); idx++) clean = !((const u8 *) bytes)[idx];
		test_check (clean, "the buffer of the loop has data of a connection");
	}

	else test_check_null_ptr (bytes);

}

static void loop_test_buffers_check (const Http2Buffers *buffers) {

	loop_test_buffer_check (buffers->literal.bytes, buffers->literal.size);
	loop_test_buffer_check (buffers->block.bytes, buffers->block.size);
	loop_test_buffer_check (buffers->head.bytes.bytes, buffers->head.bytes.size);
	loop_test_buffer_check (buffers->head.cookie.bytes, buffers->head.cookie.size);

}

static void loop_test_buffer_start (void *bytes, const size_t size) {

	if (bytes) (void) memset (bytes, 0, size);

}

// the buffers of the header blocks and of the messages go from a connection to another without their data
static void test_loop_buffers_clean (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	(void) loop_test_socket_open (&client);

	// the first ones ask for the buffers: from here all their bytes are known
	loop_test_mark_request (&client, 3, false);
	loop_test_socket_send (&client, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, loop_test_text, 1);
	(void) loop_test_job_check ();

	Http2Buffers *buffers = loop_events->http2_buffers;
	test_check_ptr (buffers);
	loop_test_buffer_start (buffers->literal.bytes, buffers->literal.size);
	loop_test_buffer_start (buffers->block.bytes, buffers->block.size);
	loop_test_buffer_start (buffers->head.bytes.bytes, buffers->head.bytes.size);
	loop_test_buffer_start (buffers->head.cookie.bytes, buffers->head.cookie.size);
	loop_test_buffer_start (loop_events->web_socket_message, CERVER_HTTP_WEB_SOCKET_MESSAGE_BUFFER_SIZE);

	loop_test_mark_request (&client, 5, false);
	loop_test_buffers_check (buffers);

	loop_test_mark_request (&client, 7, true);
	loop_test_buffers_check (buffers);

	// a long message and a short one in the same read
	u8 bytes[(2 * CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE) + sizeof (loop_test_text)];
	size_t length = raw_frame (
		bytes, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, loop_test_text, sizeof (loop_test_text) - 1, true
	);
	length += raw_frame (bytes + length, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, loop_test_text, 1, true);
	http2_client_send_data (&client, 1, bytes, length, false);
	(void) loop_test_job_check ();
	loop_test_buffer_check (loop_events->web_socket_message, CERVER_HTTP_WEB_SOCKET_MESSAGE_BUFFER_SIZE);

	(void) loop_test_socket_end (&client);

	loop_test_end (&client);

}

// a client that sends its close frame and leaves is not waited for, also when a handler still had a message of it
static void test_loop_tunnel_left (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	const Http2Connection *connection = loop_test_socket_open (&client)->connection->carrier->http2;

	// both were read together: the close waits for the handler of the message
	u8 bytes[(2 * CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE) + sizeof (loop_test_text)];
	size_t length = raw_frame (
		bytes, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, loop_test_text, sizeof (loop_test_text) - 1, true
	);
	length += raw_frame (bytes + length, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL, 0, true);
	http2_client_send_data (&client, 1, bytes, length, false);
	loop_test_settle ();
	test_check_ptr (loop_test_job_owner);

	// it ends at once, before that handler returns
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	loop_test_settle ();
	test_check_true (((const CerverHttpWebSocket *) loop_test_job_owner)->ending);

	void *owner = loop_test_job_owner;
	loop_test_job_owner = NULL;
	loop_test_job_work (owner);
	(void) loop_test_job_check ();

	test_check_unsigned_eq (loop_test_socket_events, 3, NULL);
	test_check_unsigned_eq (connection->n_streams, 0, NULL);

	loop_test_end (&client);

}

// the client of a deferred request resets its stream: who completes it is told once, and the other streams go on
static void test_loop_client_gone (void) {

	Http2TestClient client;
	loop_test_start (loop_test_cerver_create (), &client, NULL, NULL, 0);

	loop_test_gone_count = 0;

	http2_client_request (&client, 1, "GET", "/loop/gone", NULL, 0, true);
	loop_test_settle ();
	test_check_unsigned_eq (loop_test_gone_count, 0, NULL);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	loop_test_settle ();
	test_check_unsigned_eq (loop_test_gone_count, 1, NULL);

	http2_client_request (&client, 3, "GET", "/loop/text", NULL, 0, true);
	loop_test_settle ();
	loop_test_status_check (&client, 3, LOOP_TEST_STATUS_OK);
	test_check_unsigned_eq (loop_test_gone_count, 1, NULL);

	loop_test_end (&client);

}

static void test_loop_turns_count (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	test_check_unsigned_eq (cerver_http_set_handlers_pool (http_cerver, HTTP_POOL_DEFAULT_NAME), 0, NULL);

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	// the jobs go through the pool of the test, that has a thread for the loop
	loop_dispatcher.submit = loop_test_submit;
	loop_dispatcher.n_threads = 1;
	loop_dispatcher.in_loop = false;

	client.auto_window = true;

	// a deferred request leaves the pool when its handler returns, and it is not counted again when it is completed
	http2_client_request (&client, 1, "GET", "/loop/deferred", NULL, 0, true);
	loop_test_settle ();
	test_check_ptr (loop_context);

	const Http2Connection *connection = loop_context->connection->carrier->http2;
	const EventTurn *turn = &connection->turns[EVENT_LOOP_LANE_DEFAULT];
	test_check_unsigned_gt (turn->limit, 0);
	test_check_unsigned_eq (turn->n_running, 0, NULL);

	loop_test_text_handler (loop_context);
	test_check_unsigned_eq (cerver_http_context_complete (loop_context), 0, NULL);
	loop_context = NULL;
	loop_test_settle ();
	loop_test_status_check (&client, 1, LOOP_TEST_STATUS_OK);
	test_check_unsigned_eq (turn->n_running, 0, NULL);

	loop_test_place_check (&client, connection, 3, LOOP_TEST_PLACE_RUNS, LOOP_TEST_STATUS_OK);
	loop_test_place_check (&client, connection, 5, LOOP_TEST_PLACE_FULL, LOOP_TEST_STATUS_OK);
	loop_test_place_check (&client, connection, 7, LOOP_TEST_PLACE_DROPS, LOOP_TEST_STATUS_UNAVAILABLE);

	loop_test_end (&client);

}

// a client that reads nothing of a response that is larger than its socket, with all its windows open
static void loop_test_unread_start (Http2TestClient *client) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	cerver_http_set_send_timeout_milliseconds (http_cerver, LOOP_TEST_SEND_TIMEOUT);

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { LOOP_TEST_STARVED_OPEN };

	loop_test_start (http_cerver, client, ids, values, 1);
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, LOOP_TEST_STARVED_OPEN);

	http2_client_request (client, 1, "GET", "/loop/large", NULL, 0, true);
	loop_test_settle ();

}

// what a connection has for its client has the time to send to leave: it ends then, not before and not later
static void test_loop_output_unread (void) {

	Http2TestClient client;
	loop_test_unread_start (&client);

	loop_test_clock_move (LOOP_TEST_SEND_TIMEOUT - LOOP_TEST_LATE);
	test_check_unsigned_eq (event_loop_connections (loop_events), 1, NULL);

	loop_test_clock_move (LOOP_TEST_SEND_TIMEOUT + LOOP_TEST_LATE);
	test_check_unsigned_eq (event_loop_connections (loop_events), 0, NULL);

	loop_test_end (&client);

}

// a connection that failed has the same time for the frame that tells why, from when it failed
static void test_loop_failed_unread (void) {

	Http2TestClient client;
	loop_test_unread_start (&client);

	loop_test_clock_move (LOOP_TEST_WAITS_SECOND);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 0);
	loop_test_settle ();

	loop_test_clock_move (LOOP_TEST_WAITS_SECOND + LOOP_TEST_SEND_TIMEOUT - LOOP_TEST_LATE);
	test_check_unsigned_eq (event_loop_connections (loop_events), 1, NULL);

	loop_test_clock_move (LOOP_TEST_WAITS_SECOND + LOOP_TEST_SEND_TIMEOUT + LOOP_TEST_LATE);
	test_check_unsigned_eq (event_loop_connections (loop_events), 0, NULL);

	loop_test_end (&client);

}

// the time of a header block starts with the first byte of its first frame: the rest of the frame does not start it again
static void test_loop_block_pieces (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	cerver_http_set_headers_timeout_milliseconds (http_cerver, LOOP_TEST_HEADERS_TIMEOUT);

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	u8 bytes[HTTP2_FRAME_HEADER_SIZE + LOOP_TEST_HEADERS_FRAGMENT] = { 0 };
	const Http2Frame frame = {
		LOOP_TEST_HEADERS_FRAGMENT, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1
	};
	http2_frame_header_write (bytes, &frame);

	http2_client_send_raw (&client, bytes, 1);
	loop_test_settle ();

	loop_test_clock_move (LOOP_TEST_HEADERS_REST);
	http2_client_send_raw (&client, bytes + 1, sizeof (bytes) - 1);
	loop_test_settle ();
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	loop_test_clock_move (LOOP_TEST_HEADERS_TIMEOUT + LOOP_TEST_LATE);
	http2_client_expect_goaway (&client, HTTP2_ERROR_CANCEL);

	loop_test_end (&client);

}

// a frame that starts with the last bytes of the one before has its own time, never what was left of the other one
static void test_loop_frames_joined (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	cerver_http_set_headers_timeout_milliseconds (http_cerver, LOOP_TEST_HEADERS_TIMEOUT);

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	const size_t size = HTTP2_FRAME_HEADER_SIZE + HTTP2_FRAME_PING_SIZE;

	u8 bytes[2 * (HTTP2_FRAME_HEADER_SIZE + HTTP2_FRAME_PING_SIZE)] = { 0 };
	const Http2Frame frame = { HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, 0, 0 };
	http2_frame_header_write (bytes, &frame);
	http2_frame_header_write (bytes + size, &frame);

	http2_client_send_raw (&client, bytes, 1);
	loop_test_settle ();

	loop_test_clock_move (LOOP_TEST_HEADERS_REST);
	http2_client_send_raw (&client, bytes + 1, size);
	loop_test_settle ();

	Http2TestFrame answer;
	http2_client_expect (&client, &answer);
	test_check_unsigned_eq (answer.header.type, HTTP2_FRAME_TYPE_PING, NULL);
	http2_client_frame_delete (&answer);

	loop_test_clock_move (LOOP_TEST_HEADERS_REST + LOOP_TEST_HEADERS_TIMEOUT - LOOP_TEST_LATE);
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	loop_test_clock_move (LOOP_TEST_HEADERS_REST + LOOP_TEST_HEADERS_TIMEOUT + LOOP_TEST_LATE);
	http2_client_expect_goaway (&client, HTTP2_ERROR_CANCEL);

	loop_test_end (&client);

}

// the streams of a connection that failed end with it, also when its client does not read what is left for it
static void test_loop_failed_streams (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { LOOP_TEST_STARVED_READ };

	Http2TestClient client;
	loop_test_start (http_cerver, &client, ids, values, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, LOOP_TEST_STARVED_OPEN);

	http2_client_request (&client, 1, "GET", "/loop/waits", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/loop/deferred", NULL, 0, true);
	loop_test_settle ();

	test_check_ptr (loop_context);
	test_check_false (cerver_http_context_client_is_gone (loop_context));

	const u8 ping[LOOP_TEST_PING_SHORT] = { 0 };
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, ping, sizeof (ping));
	loop_test_settle ();

	test_check_true (cerver_http_context_client_is_gone (loop_context));
	test_check_unsigned_eq (cerver_http_context_complete (loop_context), 1, NULL);
	loop_context = NULL;

	loop_test_end (&client);

}

static void loop_test_hold_open (Http2TestClient *client, const u32 stream_id, const char *body) {

	const Http2TestField fields[] = { { "content-length", "3000" } };
	http2_client_request (client, stream_id, "POST", "/loop/text", fields, 1, false);

	http2_client_send_data (client, stream_id, body, LOOP_TEST_HOLD_PART, false);

	loop_test_settle ();

}

// a body that is held back because its connection keeps too many bytes does not have the time of a client that sends
// nothing. Without a time for the whole request it has the one of the default: then it is answered with 408
static void test_loop_buffered_hold (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	cerver_http_set_request_timeout_milliseconds (http_cerver, 0);

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.initial_window_size = LOOP_TEST_HOLD_WINDOW;
	settings.max_buffered_size = LOOP_TEST_HOLD_LIMIT;
	test_check_unsigned_eq (cerver_http_set_http2_settings (http_cerver, &settings), 0, NULL);

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	const char body[LOOP_TEST_HOLD_PART] = { 0 };

	// two bodies fit in the limit, the third one is held
	loop_test_hold_open (&client, 1, body);
	loop_test_hold_open (&client, 3, body);
	loop_test_hold_open (&client, 5, body);

	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));
	test_check_true (client.stream_windows[1] == LOOP_TEST_HOLD_WINDOW);
	test_check_true (client.stream_windows[5] == (LOOP_TEST_HOLD_WINDOW - LOOP_TEST_HOLD_PART));

	// the first two send a byte at a time, so they are never late
	for (u64 when = LOOP_TEST_HOLD_PAUSE; when < HTTP2_BUFFERED_HOLD; when += LOOP_TEST_HOLD_PAUSE) {
		loop_test_clock_move (when);

		http2_client_send_data (&client, 1, body, 1, false);
		http2_client_send_data (&client, 3, body, 1, false);
		loop_test_settle ();
	}

	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	loop_test_clock_move (HTTP2_BUFFERED_HOLD + LOOP_TEST_LATE);

	Http2TestResponse response;
	http2_client_response_init (&response, 5);
	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	test_check_unsigned_eq (response.status, LOOP_TEST_STATUS_TIMEOUT, NULL);
	http2_client_response_end (&response);

	loop_test_end (&client);

}

// a frame has a time until it is known that it is of a body, that has the times of its request: its client can
// take longer to send it than a header block has
static void test_loop_body_pieces (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();
	cerver_http_set_request_timeout_milliseconds (http_cerver, 0);
	cerver_http_set_headers_timeout_milliseconds (http_cerver, LOOP_TEST_HEADERS_SHORT);

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	const char body[LOOP_TEST_HOLD_PART] = { 0 };
	loop_test_hold_open (&client, 1, body);
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	u8 bytes[HTTP2_FRAME_HEADER_SIZE + LOOP_TEST_HEADERS_FRAGMENT] = { 0 };
	const Http2Frame frame = { LOOP_TEST_HEADERS_FRAGMENT, HTTP2_FRAME_TYPE_DATA, 0, 1 };
	http2_frame_header_write (bytes, &frame);

	// the first byte of a header does not tell its type
	http2_client_send_raw (&client, bytes, 1);
	loop_test_settle ();

	http2_client_send_raw (&client, bytes + 1, HTTP2_FRAME_HEADER_SIZE);
	loop_test_settle ();

	loop_test_clock_move (LOOP_TEST_HEADERS_SHORT + LOOP_TEST_LATE);
	http2_client_send_raw (&client, bytes + HTTP2_FRAME_HEADER_SIZE + 1, 1);
	loop_test_settle ();

	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (event_loop_connections (loop_events), 1, NULL);

	loop_test_end (&client);

}

#pragma endregion

#pragma region output

static void loop_test_check_text (Http2TestClient *client, const u32 stream_id, const char *path) {

	Http2TestResponse response;
	http2_client_get (client, stream_id, path, &response);

	test_check_false (response.reset);
	test_check_unsigned_eq (response.status, LOOP_TEST_STATUS_OK, NULL);
	test_check_true (response.body_size == (sizeof (loop_test_text) - 1));
	test_check_true (!memcmp (response.body, loop_test_text, response.body_size));

	http2_client_response_end (&response);

}

// what a stream still has after the end of its response is dropped: no frame follows it
static void test_loop_output_after_end (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	loop_test_check_text (&client, 1, "/loop/after");
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	loop_test_check_text (&client, 3, "/loop/text");

	const Http2Stats stats = loop_test_stats ();
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	loop_test_end (&client);

}

// a body with more bytes than the ones that its head said is never sent: its stream is reset, and the others go on
static void test_loop_output_longer (void) {

	CerverHttp *http_cerver = loop_test_cerver_create ();

	Http2TestClient client;
	loop_test_start (http_cerver, &client, NULL, NULL, 0);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/loop/longer", &response);
	test_check_true (response.reset);
	test_check_unsigned_eq (response.status, LOOP_TEST_STATUS_OK, NULL);
	test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_INTERNAL_ERROR, NULL);
	test_check_true (response.body_size == 0);
	http2_client_response_end (&response);

	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	loop_test_check_text (&client, 3, "/loop/text");

	loop_test_end (&client);

}

#pragma endregion

void http2_tests_loop (void) {

	(void) printf ("\nTesting HTTP/2 loop...\n");

	test_run (test_loop_idle_output);
	test_run (test_loop_idle_open);
	test_run (test_loop_output_starved);
	test_run (test_loop_output_unread);
	test_run (test_loop_failed_unread);
	test_run (test_loop_output_deferred);
	test_run (test_loop_client_gone);
	test_run (test_loop_output_deferred_small);
	test_run (test_loop_turns_count);
	test_run (test_loop_turns_tunnel);
	test_run (test_loop_tunnel_output);
	test_run (test_loop_tunnel_rest);
	test_run (test_loop_idle_received);
	test_run (test_loop_buffers_clean);
	test_run (test_loop_tunnel_left);
	test_run (test_loop_buffered_hold);
	test_run (test_loop_body_pieces);
	test_run (test_loop_block_pieces);
	test_run (test_loop_frames_joined);
	test_run (test_loop_failed_streams);

	test_run (test_loop_output_after_end);
	test_run (test_loop_output_longer);

	(void) printf ("Done!\n");

}
