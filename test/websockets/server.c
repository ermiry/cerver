#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <dirent.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/events/events.h>
#include "cerver/events/internal.h"
#include <cerver/handler/events.h>

#include "cerver/http/core/connection.h"
#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/settings.h>
#include "cerver/http/core/types.h"
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include "cerver/http/routes/internal.h"
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/deflate.h>
#include <cerver/http/websockets/frame.h>
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/output.h"
#include "cerver/http/websockets/transport.h"
#include <cerver/http/websockets/registry.h>
#include <cerver/http/websockets/websocket.h>

#include "../handler.h"
#include "../test.h"
#include "raw.h"
#include "websocket.h"

// the ports of the servers, after the ones of the HTTP suites
#define SERVER_TEST_PORT_BASE				(11264)

#define SERVER_TEST_THREADS					4

// a guard for a test that hangs
#define SERVER_TEST_ALARM					(1 << 9)

// milliseconds of the pings and the timeouts of the endpoints that test them,
// with the scale of the run: under valgrind or a sanitizer a pong does not make it in 256 ms
#define SERVER_TEST_PING_INTERVAL			(test_milliseconds (1 << 8))
#define SERVER_TEST_PONG_TIMEOUT			(test_milliseconds (1 << 8))
#define SERVER_TEST_CLOSE_TIMEOUT			(test_milliseconds (1 << 9))
#define SERVER_TEST_SEND_TIMEOUT			(test_milliseconds (1 << 8))

#define SERVER_TEST_SMALL_MESSAGE			(1 << 10)
#define SERVER_TEST_LARGE_MESSAGE			300000

#define SERVER_TEST_TEXT_SIZE				(1 << 7)
#define SERVER_TEST_CODE_SIZE				(1 << 6)

// the senders of the test of the concurrent sends, and the messages of each one
#define SERVER_TEST_SENDERS					8
#define SERVER_TEST_SENDER_MESSAGES			(1 << 7)

#define SERVER_TEST_ROOM_CLIENTS			4

// a queue of the least size, the messages that fill it, and one that is bigger than all of it
#define SERVER_TEST_QUEUE_SIZE				CERVER_HTTP_WEB_SOCKET_MIN_QUEUE_SIZE
#define SERVER_TEST_QUEUE_MESSAGE			512
#define SERVER_TEST_QUEUE_BIG				(SERVER_TEST_QUEUE_SIZE * 3)
#define SERVER_TEST_QUEUE_CHARACTER			'q'

// the threads that fill a queue with messages of a few bytes, the messages of each one, and the most times that the
// memory of the queue is its size
#define SERVER_TEST_SMALL_SENDERS			4
#define SERVER_TEST_SMALL_MESSAGES			2000
#define SERVER_TEST_SMALL_SIZE				5
#define SERVER_TEST_SMALL_MEMORY			3

// a queue for the messages that join others: a small one, and one whose buffer is larger than the ones that they join
#define SERVER_TEST_JOIN_QUEUE_SIZE			(1 << 13)
#define SERVER_TEST_JOIN_SMALL				1
#define SERVER_TEST_JOIN_LARGE				(1 << 12)

// the messages of a queue that closes, and how many of them share the buffer that is being sent
#define SERVER_TEST_SHARED_SIZE				60
#define SERVER_TEST_SHARED_MESSAGES			3

// the connections that are opened to count the threads of the process
#define SERVER_TEST_THREADLESS				8

// the pool that runs the handlers of some connections, the messages that keep their order through it, and the
// time that one of its handlers waits
static const char *server_test_pool_name = { "sockets" };
#define SERVER_TEST_POOL_THREADS			2
#define SERVER_TEST_POOLED_MESSAGES			32
#define SERVER_TEST_POOLED_WAIT				(test_milliseconds (1 << 9))
#define SERVER_TEST_POOLED_HOLD				(test_milliseconds (1 << 10))

// the code of the close of a handler of that pool, and the part of that wait that a short closing handshake has
#define SERVER_TEST_POOLED_CODE				4001
#define SERVER_TEST_POOLED_BRIEF			4

// the time of the closing handshake of the others, far more than what their handlers take: an answer that waited for
// it is late
#define SERVER_TEST_POOLED_CLOSE_TIMEOUT	(test_milliseconds (1 << 13))
#define SERVER_TEST_POOLED_CLOSE_LATE		(((double) SERVER_TEST_POOLED_CLOSE_TIMEOUT) / (2 * SERVER_TEST_MILLISECONDS))

// the most bytes that a client of that pool sends in its last write
#define SERVER_TEST_POOLED_LAST_SIZE		(1 << 7)

// the times of a pong that a handler of the pool waits while its peer answers the pings
#define SERVER_TEST_HELD_TIMES				6
#define SERVER_TEST_MILLISECONDS			1000.0
#define SERVER_TEST_POOLED_TEXT_SIZE		16

// more rooms than the 16 that a connection could have
#define SERVER_TEST_MANY_ROOMS			40

// a socket buffer that fills fast
#define SERVER_TEST_SMALL_BUFFER			(1 << 12)

// the bytes of each message of a flood
#define SERVER_TEST_FLOOD_SIZE				(1 << 16)

// the most messages that a flood sends before its send fails
#define SERVER_TEST_FLOOD_MESSAGES			(1 << 12)

// the pieces of a streamed message
#define SERVER_TEST_STREAM_PIECES			5

// the codes of the closes that the server sends before the sends that it refuses
#define SERVER_TEST_REFUSED_BEGIN_CODE		4001
#define SERVER_TEST_REFUSED_STREAM_CODE		4002
#define SERVER_TEST_CLOSED_STREAM_CODE		4003

static const char *server_test_secret = { "secret" };
static const char *server_test_origin = { "https://cerver.test" };
static const char *server_test_upgrade_data = { "upgrade-data" };

// the decoded data of the requests that the authentication accepts, and what a connection without them sends
static const char *server_test_grants = { "grants" };
static const char *server_test_no_grants = { "none" };

// a protocol that the endpoints do not have
static const char *server_test_other_protocol = { "unknown" };

// the payloads of the control frames that the methods of the connection get
static const char *server_test_ping_data = { "ping-data" };
static const char *server_test_pong_data = { "pong-data" };

// the settings of the groups test: the compression of its group and of its endpoint,
// the limit of its subgroup and the close timeout of its endpoint
#define SERVER_TEST_SETTINGS_LEVEL			1
#define SERVER_TEST_SETTINGS_MIN_SIZE		16
#define SERVER_TEST_SETTINGS_OWN_LEVEL		9
#define SERVER_TEST_SETTINGS_MESSAGE		(1 << 12)
#define SERVER_TEST_SETTINGS_CLOSE_TIMEOUT	(1 << 7)

// milliseconds that the connections of the patient endpoint wait for the close of their peers,
// and the secs of the drain of the cerver that cuts them before
#define SERVER_TEST_PATIENT_CLOSE_TIMEOUT	(1 << 15)
#define SERVER_TEST_DRAIN_TIMEOUT			1

// the messages that wait before a close, that fit together in the default queue of a connection
#define SERVER_TEST_BURST_MESSAGES			12
#define SERVER_TEST_BURST_SIZE				(1 << 16)

// the socket buffers of that connection, that have no place for its messages: one of the loopback grows to some
// MiB, that would take all of them and the close at once
#define SERVER_TEST_BURST_BUFFER			(1 << 16)

// the times of the close timeout that its client does not read
#define SERVER_TEST_BURST_TIMES				3

// milliseconds that a client sends without a pause, and the most that the echo of another connection of the
// same loop takes meanwhile
#define SERVER_TEST_FLOODER_TIME			(test_milliseconds (1 << 11))
#define SERVER_TEST_FLOODER_ECHO			(test_milliseconds (1 << 9))

// the messages of it that arrive before the other connection sends, and the nanoseconds that each one works
#define SERVER_TEST_FLOODER_STARTED			8
#define SERVER_TEST_FLOODER_WORK			1000000L

// the receive buffer of its connection: more than what its loop takes in a read, so each read finds a full one
#define SERVER_TEST_FLOODER_BUFFER			(1 << 18)

#define SERVER_TEST_NANOSECONDS_PER_MILLISECOND	1000000L

// the secs over its close timeout that a connection whose queue overflowed has to end, far from the 32 of a send
#define SERVER_TEST_OVERFLOW_MARGIN			4.0

// the endpoints that a test counts or broadcasts to, of the cerver that was started last
static const CerverHttpEndpoint *server_test_strict = NULL;
static const CerverHttpEndpoint *server_test_hidden = NULL;

// the endpoints of the settings test, of the cerver that was started last
static const CerverHttpEndpoint *server_test_inherited = NULL;
static const CerverHttpEndpoint *server_test_own = NULL;

static const char *server_test_protocols[] = { "chat.v2", "chat" };
#define SERVER_TEST_N_PROTOCOLS				2

static u16 server_test_port = SERVER_TEST_PORT_BASE;

// what the methods of the connections saw, read and written atomically
typedef struct ServerTestCounters {

	unsigned int opened;
	unsigned int closed;
	unsigned int waits;
	unsigned int errors;
	unsigned int messages;
	unsigned int floods;
	unsigned int refused;
	unsigned int foreign;

	// what the sends of a connection with a small queue returned, and what its on_drain () saw
	unsigned int queue_taken;
	unsigned int queue_pressured;
	unsigned int queue_rejected;
	unsigned int queue_buffered;
	unsigned int queue_pings;
	unsigned int queue_big;
	unsigned int drains;
	unsigned int drains_with_data;

	// the data of the upgrades that were rejected after they set it
	unsigned int deleted;

	// the control frames that on_ping () and on_pong () were given
	unsigned int pings;
	unsigned int pongs;

	unsigned int last_code;
	unsigned int last_error;

	// the connections that the stats told as open and as ended inside the last on_close ()
	unsigned int close_connections;
	unsigned int close_ended;

	// the pings of the application that the queue of a connection took in one handler
	unsigned int pings_taken;

	// the handlers that wait for the test in a thread of the pool
	unsigned int holding;

	// the handlers that held the event loop of their connection, and are done
	unsigned int stalled;

	// the messages of a burst that came in their order and the ones that did not, the most events that a turn of
	// the loop told its handler, and the messages that it had when its ping came
	unsigned int turn_next;
	unsigned int turn_disorder;
	unsigned int turn_most;
	unsigned int turn_ping;

	// the messages of a burst that came after on_close (), what its handler does with one of them, and the
	// milliseconds that it takes with each one
	unsigned int turn_late;
	unsigned int turn_act;
	unsigned int turn_pause;

	// the sends of the handler of a burst after it closed its connection: the ones that were taken, and the
	// ones that were told that it is closed
	unsigned int turn_sent;
	unsigned int turn_refused;

	// the big messages that a job of a pool was given in their order and the ones that were not, and the most
	// bytes of the events of one of its jobs
	unsigned int bulk_next;
	unsigned int bulk_disorder;
	unsigned int bulk_most;

	// the messages that came whole in their pieces, the bytes of the one in course, and the pieces or the
	// messages that were not what was sent
	unsigned int pieces_done;
	unsigned int pieces_bytes;
	unsigned int pieces_bad;

	// the messages that a connection took before its close, and the broadcasts that another connection took from
	// a handler that is not its own
	unsigned int burst_taken;
	unsigned int spread_taken;
	unsigned int spreads;

} ServerTestCounters;

static ServerTestCounters counters;

typedef struct ServerTest {

	Cerver *cerver;
	CerverHttp *http_cerver;
	pthread_t thread;
	u16 port;

	unsigned int fds;

} ServerTest;

#pragma region handlers

static void server_test_on_open (CerverHttpWebSocket *web_socket) {

	(void) web_socket;

	test_counter_add (&counters.opened);

}

static void server_test_on_close (
	CerverHttpWebSocket *web_socket, u16 code, const char *reason, size_t length
) {

	(void) reason;
	(void) length;

	// the end of a connection is in the stats before its application is told
	CerverHttpWebSocketStats stats;
	if (!cerver_http_web_sockets_get_stats (cerver_http_web_socket_get_http (web_socket), &stats)) {
		__atomic_store_n (&counters.close_connections, (unsigned int) stats.n_connections, __ATOMIC_SEQ_CST);
		__atomic_store_n (&counters.close_ended, (unsigned int) stats.n_closed, __ATOMIC_SEQ_CST);
	}

	__atomic_store_n (&counters.last_code, (unsigned int) code, __ATOMIC_SEQ_CST);
	test_counter_add (&counters.closed);

}

static void server_test_on_error (CerverHttpWebSocket *web_socket, CerverHttpWebSocketError error) {

	(void) web_socket;

	__atomic_store_n (&counters.last_error, (unsigned int) error, __ATOMIC_SEQ_CST);
	test_counter_add (&counters.errors);

}

// sends the pieces of a message in its own frames
static void server_test_stream (CerverHttpWebSocket *web_socket) {

	test_check_unsigned_eq (cerver_http_web_socket_send_begin (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT), 0, NULL);
	for (unsigned int i = 0; i < SERVER_TEST_STREAM_PIECES; i++) {
		test_check_unsigned_eq (cerver_http_web_socket_send_write (web_socket, "piece", 5), 0, NULL);
	}

	test_check_unsigned_eq (cerver_http_web_socket_send_end (web_socket), 0, NULL);

}

// a stream that can not begin holds nothing: the next send of the thread returns its error,
// it waited forever for the message that the stream never started
static void server_test_refused_begin (CerverHttpWebSocket *web_socket) {

	(void) cerver_http_web_socket_close (web_socket, SERVER_TEST_REFUSED_BEGIN_CODE, "asked");

	const bool refused = cerver_http_web_socket_send_begin (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT)
		&& cerver_http_web_socket_send_text (web_socket, "late", 4);

	if (refused) test_counter_add (&counters.refused);

}

// the pieces and the end of a stream that could not begin are errors that do not abort its connection
static void server_test_refused_stream (CerverHttpWebSocket *web_socket) {

	(void) cerver_http_web_socket_close (web_socket, SERVER_TEST_REFUSED_STREAM_CODE, "asked");

	const bool refused = cerver_http_web_socket_send_begin (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT)
		&& cerver_http_web_socket_send_write (web_socket, "piece", 5)
		&& cerver_http_web_socket_send_end (web_socket)
		&& cerver_http_web_socket_send_text (web_socket, "late", 4);

	if (refused) test_counter_add (&counters.refused);

}

// a stream that is open when its connection is closed: its next pieces and its end are errors,
// its mutex is released by its end and the close of the connection stays clean
static void server_test_closed_stream (CerverHttpWebSocket *web_socket) {

	test_check_unsigned_eq (cerver_http_web_socket_send_begin (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT), 0, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_send_write (web_socket, "piece", 5), 0, NULL);

	(void) cerver_http_web_socket_close (web_socket, SERVER_TEST_CLOSED_STREAM_CODE, "asked");

	const bool refused = cerver_http_web_socket_send_write (web_socket, "piece", 5)
		&& cerver_http_web_socket_send_end (web_socket)
		&& cerver_http_web_socket_send_text (web_socket, "late", 4);

	if (refused) test_counter_add (&counters.refused);

}

// a thread that did not begin the stream writes a piece of it, and another message of its own: the stream is of
// who writes it, and no other message is taken while it is open
static void *server_test_foreign_thread (void *web_socket_ptr) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	const bool continued = (cerver_http_web_socket_send_write (web_socket, "foreign", 7) == CERVER_HTTP_WEB_SOCKET_SEND_QUEUED)
		&& (cerver_http_web_socket_send_text (web_socket, "other", 5) == CERVER_HTTP_WEB_SOCKET_SEND_BUSY)
		&& (cerver_http_web_socket_send_begin (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT) == CERVER_HTTP_WEB_SOCKET_SEND_BUSY);

	if (continued) test_counter_add (&counters.foreign);

	return NULL;

}

// a stream has no thread of its own: another thread writes one of its pieces, the one that began it writes the
// next one and ends it, and a message that is not of the stream waits for no one: it is not taken
static void server_test_foreign_stream (CerverHttpWebSocket *web_socket) {

	test_check_unsigned_eq (cerver_http_web_socket_send_begin (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT), 0, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_foreign_thread, web_socket), 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_http_web_socket_send_write (web_socket, "piece", 5), 0, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_send_end (web_socket), 0, NULL);

}

// the messages of a flood that were taken, and whether one goes on
static unsigned int server_test_flood_sent = 0;
static bool server_test_flooding = false;

// sends large messages to a client that never reads, until the queue of its connection takes no more: the
// first time that it is full is counted, and the flood goes on when the queue has no data again
static void server_test_flood (CerverHttpWebSocket *web_socket) {

	u8 *data = (u8 *) calloc (1, SERVER_TEST_FLOOD_SIZE);
	test_check_ptr (data);

	const bool first = !__atomic_exchange_n (&server_test_flooding, true, __ATOMIC_SEQ_CST);

	bool taken = true;
	while (taken && (__atomic_load_n (&server_test_flood_sent, __ATOMIC_SEQ_CST) < SERVER_TEST_FLOOD_MESSAGES)) {
		taken = cerver_http_web_socket_send_result_taken (
			cerver_http_web_socket_send_binary (web_socket, data, SERVER_TEST_FLOOD_SIZE)
		);

		if (taken) (void) __atomic_add_fetch (&server_test_flood_sent, 1, __ATOMIC_SEQ_CST);
	}

	free (data);

	if (first && !taken) test_counter_add (&counters.floods);

}

// the queue of a connection has no data again: its flood goes on
static void server_test_on_drain (CerverHttpWebSocket *web_socket) {

	if (__atomic_load_n (&server_test_flooding, __ATOMIC_SEQ_CST)) server_test_flood (web_socket);

}

// a text that is a command, the rest are echoed
static bool server_test_command (CerverHttpWebSocket *web_socket, const char *text) {

	bool command = true;
	char argument[SERVER_TEST_TEXT_SIZE] = { 0 };

	if (sscanf (text, "join:%63s", argument) == 1) {
		test_check_unsigned_eq (cerver_http_web_socket_join (web_socket, argument), 0, NULL);
		(void) cerver_http_web_socket_send_text (web_socket, "joined", 6);
	}

	else if (sscanf (text, "leave:%63s", argument) == 1) {
		test_check_unsigned_eq (cerver_http_web_socket_leave (web_socket, argument), 0, NULL);
		(void) cerver_http_web_socket_send_text (web_socket, "left", 4);
	}

	else if (!strcmp (text, "stream")) server_test_stream (web_socket);
	else if (!strcmp (text, "refused-begin")) server_test_refused_begin (web_socket);
	else if (!strcmp (text, "refused-stream")) server_test_refused_stream (web_socket);
	else if (!strcmp (text, "closed-stream")) server_test_closed_stream (web_socket);
	else if (!strcmp (text, "foreign-stream")) server_test_foreign_stream (web_socket);
	else if (!strcmp (text, "flood")) server_test_flood (web_socket);
	else if (!strcmp (text, "close")) (void) cerver_http_web_socket_close (web_socket, 4001, "asked");
	else command = false;

	return command;

}

static void server_test_on_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	test_counter_add (&counters.messages);

	char text[SERVER_TEST_TEXT_SIZE] = { 0 };
	const bool short_text = (type == CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT) && (size < SERVER_TEST_TEXT_SIZE);
	if (short_text) (void) memcpy (text, data, size);

	if (!short_text || !server_test_command (web_socket, text)) {
		(void) cerver_http_web_socket_send (web_socket, type, data, size);
	}

}

static const CerverHttpWebSocketHandlers server_test_echo_handlers = {
	NULL, server_test_on_open, server_test_on_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	server_test_on_drain
};

// the fragments are counted, and the size of the message is the answer at its end
static size_t server_test_fragment_size = 0;
static unsigned int server_test_fragment_pieces = 0;

static void server_test_on_fragment (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size,
	bool first, bool last
) {

	(void) type;
	(void) data;

	if (first) {
		server_test_fragment_size = 0;
		server_test_fragment_pieces = 0;
	}

	server_test_fragment_size += size;
	if (size) server_test_fragment_pieces += 1;

	if (last) {
		char answer[SERVER_TEST_TEXT_SIZE];
		const int length = snprintf (answer, SERVER_TEST_TEXT_SIZE, "%u:%zu", server_test_fragment_pieces, server_test_fragment_size);
		(void) cerver_http_web_socket_send_text (web_socket, answer, (size_t) length);
	}

}

static const CerverHttpWebSocketHandlers server_test_stream_handlers = {
	NULL, server_test_on_open, NULL, server_test_on_fragment,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

static bool server_test_header_is (
	const CerverHttpContext *context, const char *name, const char *value
) {

	return cerver_http_view_equals (cerver_http_request_header_with_name (context, name), value);

}

// the data of an upgrade that is rejected is deleted by cerver
static void server_test_delete_data (void *data) {

	free (data);

	test_counter_add (&counters.deleted);

}

// the ways of rejecting an upgrade: with a status (409), with the default one (403),
// with a response of its own (404) and after setting the data of the connection (403, the data is deleted)
static void server_test_upgrade_reject (
	CerverHttpContext *context, CerverHttpWebSocketUpgrade *upgrade
) {

	if (server_test_header_is (context, "X-Reject", "yes")) {
		upgrade->status = HTTP_STATUS_CONFLICT;
	}

	else if (server_test_header_is (context, "X-Reject", "answer")) {
		(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_NOT_FOUND);
	}

	else if (server_test_header_is (context, "X-Reject", "data")) {
		upgrade->data = strdup (server_test_upgrade_data);
		upgrade->delete_data = server_test_delete_data;
	}

}

// the protocol of an upgrade that is accepted: the last one of the server, none,
// or one that the client did not offer, that is none too
static const char *server_test_upgrade_protocol (const CerverHttpContext *context) {

	const char *protocol = server_test_protocols[1];

	if (server_test_header_is (context, "X-Protocol", "none")) protocol = NULL;
	else if (server_test_header_is (context, "X-Protocol", "other")) protocol = server_test_other_protocol;

	return protocol;

}

// rejects the upgrades with X-Reject, the others get their data and the last protocol they offered
static bool server_test_on_upgrade (
	CerverHttpContext *context, CerverHttpWebSocketUpgrade *upgrade
) {

	// the default status of a rejection
	test_check_int_eq (upgrade->status, HTTP_STATUS_FORBIDDEN, NULL);

	bool accepted = cerver_http_view_is_missing (cerver_http_request_header_with_name (context, "X-Reject"));
	if (accepted) {
		upgrade->data = strdup (server_test_upgrade_data);
		upgrade->delete_data = free;
		upgrade->protocol = server_test_upgrade_protocol (context);

		// the headers of the 101: a name can be repeated, the ones of the handshake are of cerver
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "Set-Cookie", "first=1; Path=/"), 0, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "Set-Cookie", "second=2"), 0, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "X-Upgraded", "yes"), 0, NULL);

		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "Upgrade", "h2c"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "connection", "close"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "Sec-WebSocket-Accept", "other"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "Sec-WebSocket-Protocol", "other"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "Sec-WebSocket-Extensions", "other"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "Content-Length", "5"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "Transfer-Encoding", "chunked"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "X-Split", "a\r\nX-Other: b"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "X Space", "a"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, NULL, "a"), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (upgrade, "X-Null", NULL), 1, NULL);
		test_check_unsigned_eq (cerver_http_web_socket_upgrade_add_header (NULL, "X-Null", "a"), 1, NULL);
	}

	else {
		server_test_upgrade_reject (context, upgrade);
	}

	return accepted;

}

// the connection takes the grants of its request when its upgrade asks for them
static bool server_test_adopt_upgrade (
	CerverHttpContext *context, CerverHttpWebSocketUpgrade *upgrade
) {

	upgrade->adopt_decoded_data = !cerver_http_view_is_missing (
		cerver_http_request_header_with_name (context, "X-Adopt")
	);

	return true;

}

// sends the grants that the connection adopted
static void server_test_adopt_open (CerverHttpWebSocket *web_socket) {

	test_counter_add (&counters.opened);

	const char *grants = (const char *) cerver_http_web_socket_get_decoded_data (web_socket);
	if (!grants) grants = server_test_no_grants;

	(void) cerver_http_web_socket_send_text (web_socket, grants, strlen (grants));

}

static const CerverHttpWebSocketHandlers server_test_adopt_handlers = {
	server_test_adopt_upgrade, server_test_adopt_open, server_test_on_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// the control frames of the peer: the ping was already answered by cerver
static void server_test_on_ping (CerverHttpWebSocket *web_socket, const void *data, size_t size) {

	(void) web_socket;

	test_check_unsigned_eq (size, strlen (server_test_ping_data), NULL);
	test_check (!memcmp (data, server_test_ping_data, size), "the data of the ping is wrong");

	test_counter_add (&counters.pings);

}

static void server_test_on_pong (CerverHttpWebSocket *web_socket, const void *data, size_t size) {

	(void) web_socket;

	test_check_unsigned_eq (size, strlen (server_test_pong_data), NULL);
	test_check (!memcmp (data, server_test_pong_data, size), "the data of the pong is wrong");

	test_counter_add (&counters.pongs);

}

static const CerverHttpWebSocketHandlers server_test_control_handlers = {
	NULL, server_test_on_open, server_test_on_message, NULL,
	server_test_on_ping, server_test_on_pong, server_test_on_close, server_test_on_error,
	NULL
};

// a before middleware that answers the upgrades with X-Stop, the connection never starts
static CerverHttpMiddlewareResult server_test_guard (CerverHttpContext *context) {

	CerverHttpMiddlewareResult result = HTTP_MIDDLEWARE_RESULT_CONTINUE;

	if (!cerver_http_view_is_missing (cerver_http_request_header_with_name (context, "X-Stop"))) {
		(void) cerver_http_response_send_json_key_value (
			context, HTTP_STATUS_TOO_MANY_REQUESTS, "error", "stopped"
		);

		result = HTTP_MIDDLEWARE_RESULT_STOP;
	}

	return result;

}

// sends its data, its protocol and the query of its request
static void server_test_upgrade_open (CerverHttpWebSocket *web_socket) {

	test_counter_add (&counters.opened);

	const String *query = cerver_http_web_socket_get_query (web_socket);

	char text[SERVER_TEST_TEXT_SIZE];
	const int length = snprintf (
		text, SERVER_TEST_TEXT_SIZE, "%s:%s:%s",
		(const char *) cerver_http_web_socket_get_data (web_socket),
		cerver_http_web_socket_get_protocol (web_socket) ? cerver_http_web_socket_get_protocol (web_socket) : "none",
		query ? query->str : "none"
	);

	(void) cerver_http_web_socket_send_text (web_socket, text, (size_t) length);

}

static const CerverHttpWebSocketHandlers server_test_upgrade_handlers = {
	server_test_on_upgrade, server_test_upgrade_open, server_test_on_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// closes the connection as soon as it opens
static void server_test_closer_open (CerverHttpWebSocket *web_socket) {

	test_counter_add (&counters.opened);
	test_check_unsigned_eq (cerver_http_web_socket_close (web_socket, 4000, "bye"), 0, NULL);

}

static const CerverHttpWebSocketHandlers server_test_closer_handlers = {
	NULL, server_test_closer_open, server_test_on_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

static unsigned int server_test_authenticate (CerverHttpContext *context) {

	const bool authorized = cerver_http_view_equals (
		cerver_http_request_header (context, HTTP_HEADER_AUTHORIZATION), server_test_secret
	);

	// the grants of the request, a connection can adopt them in its upgrade
	if (authorized) {
		cerver_http_request_set_decoded_data (context, strdup (server_test_grants), free);
	}

	return authorized ? 0 : 1;

}

static void server_test_plain_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

#pragma endregion

#pragma region server

// a group that sets every setting that a group has, a subgroup that changes three of them
// and an endpoint of the subgroup that changes two more
static void server_test_settings_routes (CerverHttpGroup *ws) {

	CerverHttpGroup *settings = cerver_http_group_subgroup_add (ws, "settings");
	test_check_ptr (settings);

	CerverHttpWebSocketDeflateOptions options;
	cerver_http_web_socket_deflate_options_init (&options);
	options.enabled = true;
	options.level = SERVER_TEST_SETTINGS_LEVEL;
	options.min_size = SERVER_TEST_SETTINGS_MIN_SIZE;

	cerver_http_web_socket_settings_set_max_message (cerver_http_group_get_web_socket_settings (settings), SERVER_TEST_SMALL_MESSAGE);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_protocols (
			cerver_http_group_get_web_socket_settings (settings), server_test_protocols, SERVER_TEST_N_PROTOCOLS
		), 0, NULL
	);
	cerver_http_web_socket_settings_set_compression_options (cerver_http_group_get_web_socket_settings (settings), &options);
	cerver_http_web_socket_settings_set_origin_check (cerver_http_group_get_web_socket_settings (settings), true);
	cerver_http_web_socket_settings_set_ping_milliseconds (
		cerver_http_group_get_web_socket_settings (settings), SERVER_TEST_PING_INTERVAL, SERVER_TEST_PONG_TIMEOUT
	);
	cerver_http_web_socket_settings_set_send_timeout_milliseconds (
		cerver_http_group_get_web_socket_settings (settings), SERVER_TEST_SEND_TIMEOUT
	);

	server_test_inherited = cerver_http_group_web_socket_add (settings, "inherited", NULL);
	test_check_ptr (server_test_inherited);

	CerverHttpGroup *inner = cerver_http_group_subgroup_add (settings, "inner");
	test_check_ptr (inner);

	cerver_http_web_socket_settings_set_max_message (cerver_http_group_get_web_socket_settings (inner), SERVER_TEST_SETTINGS_MESSAGE);
	cerver_http_web_socket_settings_set_origin_check (cerver_http_group_get_web_socket_settings (inner), false);
	cerver_http_web_socket_settings_set_compression (cerver_http_group_get_web_socket_settings (inner), false);

	CerverHttpEndpoint *own = cerver_http_group_web_socket_add (inner, "own", NULL);
	test_check_ptr (own);

	options.level = SERVER_TEST_SETTINGS_OWN_LEVEL;
	cerver_http_web_socket_settings_set_compression_options (cerver_http_endpoint_get_web_socket_settings (own), &options);
	cerver_http_web_socket_settings_set_close_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (own), SERVER_TEST_SETTINGS_CLOSE_TIMEOUT
	);

	server_test_own = own;

	// the endpoint of the subgroup that sets nothing has the compression of its subgroup
	test_check_ptr (cerver_http_group_web_socket_add (inner, "plain", NULL));

}

// fills the queue of a connection from its own event loop, where nothing leaves it meanwhile: every send is
// taken until one is over half of the queue, those are taken with pressure, and then one does not fit. A ping
// is not held by a queue that is full
static void server_test_queue_fill (CerverHttpWebSocket *web_socket) {

	char message[SERVER_TEST_QUEUE_MESSAGE];
	(void) memset (message, SERVER_TEST_QUEUE_CHARACTER, SERVER_TEST_QUEUE_MESSAGE);

	unsigned int pressured = 0;

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_QUEUED;
	while (cerver_http_web_socket_send_result_taken (result)) {
		result = cerver_http_web_socket_send_binary (web_socket, message, SERVER_TEST_QUEUE_MESSAGE);

		if (result == CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE) {
			pressured += 1;

			test_counter_add (&counters.queue_pressured);
		}

		// the pressure never goes back while the queue only grows
		else if ((result == CERVER_HTTP_WEB_SOCKET_SEND_QUEUED) && !pressured) {
			test_counter_add (&counters.queue_taken);
		}
	}

	if (result == CERVER_HTTP_WEB_SOCKET_SEND_REJECTED) {
		__atomic_store_n (
			&counters.queue_buffered, (unsigned int) cerver_http_web_socket_get_buffered_size (web_socket), __ATOMIC_SEQ_CST
		);

		if (!cerver_http_web_socket_ping (web_socket, "full", 4)) test_counter_add (&counters.queue_pings);

		test_counter_add (&counters.queue_rejected);
	}

}

// a message bigger than the whole queue is taken by a queue without data
static void server_test_queue_big (CerverHttpWebSocket *web_socket) {

	char *message = (char *) malloc (SERVER_TEST_QUEUE_BIG);
	test_check_ptr (message);
	(void) memset (message, SERVER_TEST_QUEUE_CHARACTER, SERVER_TEST_QUEUE_BIG);

	if (
		!cerver_http_web_socket_get_buffered_size (web_socket)
		&& cerver_http_web_socket_send_result_taken (
			cerver_http_web_socket_send_binary (web_socket, message, SERVER_TEST_QUEUE_BIG)
		)
	) {
		test_counter_add (&counters.queue_big);
	}

	free (message);

}

// sends a message from the event loop, where nothing leaves the queue meanwhile
static void server_test_queue_send (
	CerverHttpWebSocket *web_socket, const size_t size, const CerverHttpWebSocketSendResult expected
) {

	char message[SERVER_TEST_JOIN_LARGE];
	(void) memset (message, SERVER_TEST_QUEUE_CHARACTER, sizeof (message));

	test_check_unsigned_eq (cerver_http_web_socket_send_binary (web_socket, message, size), expected, NULL);

}

// the frames that wait have these lengths, in this order, and the backend has the first one
static void server_test_queue_expect (
	CerverHttpWebSocket *web_socket, const size_t *lengths, const unsigned int count
) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	(void) pthread_mutex_lock (&output->mutex);

	test_check_true (output->sending);

	const CerverHttpWebSocketOutputFrame *frame = output->first;
	for (unsigned int index = 0; index < count; index++) {
		test_check (frame != NULL, "a frame of the queue is missing");
		test_check_unsigned_eq (frame->length, lengths[index], NULL);

		if (index == (count - 1)) test_check_true (frame == output->last);

		frame = frame->next;
	}

	test_check (!frame, "the queue has more frames");

	(void) pthread_mutex_unlock (&output->mutex);

}

// a small message does not join the one that the backend has, that is the only one of the queue: it waits after it,
// and the next one joins it
static void server_test_queue_sending (CerverHttpWebSocket *web_socket) {

	const size_t small = SERVER_TEST_JOIN_SMALL + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE;

	server_test_queue_send (web_socket, SERVER_TEST_JOIN_SMALL, CERVER_HTTP_WEB_SOCKET_SEND_QUEUED);
	server_test_queue_send (web_socket, SERVER_TEST_JOIN_SMALL, CERVER_HTTP_WEB_SOCKET_SEND_QUEUED);
	const size_t second[] = { small, small };
	server_test_queue_expect (web_socket, second, 2);

	server_test_queue_send (web_socket, SERVER_TEST_JOIN_SMALL, CERVER_HTTP_WEB_SOCKET_SEND_QUEUED);
	const size_t third[] = { small, 2 * small };
	server_test_queue_expect (web_socket, third, 2);

}

// a small message does not join a control frame, nor one of a large buffer
static void server_test_queue_join (CerverHttpWebSocket *web_socket) {

	const size_t small = SERVER_TEST_JOIN_SMALL + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE;
	const size_t large = SERVER_TEST_JOIN_LARGE + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE + sizeof (u16);

	server_test_queue_send (web_socket, SERVER_TEST_JOIN_SMALL, CERVER_HTTP_WEB_SOCKET_SEND_QUEUED);
	const size_t sent[] = { small };
	server_test_queue_expect (web_socket, sent, 1);

	// a ping is the last one of the queue
	test_check_unsigned_eq (cerver_http_web_socket_ping (web_socket, "full", 4), 0, NULL);
	server_test_queue_send (web_socket, SERVER_TEST_JOIN_SMALL, CERVER_HTTP_WEB_SOCKET_SEND_QUEUED);
	const size_t control[] = { small, 4 + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE, small };
	server_test_queue_expect (web_socket, control, 3);

	server_test_queue_send (web_socket, SERVER_TEST_JOIN_SMALL, CERVER_HTTP_WEB_SOCKET_SEND_QUEUED);
	const size_t joined[] = { small, 4 + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE, 2 * small };
	server_test_queue_expect (web_socket, joined, 3);

	// over half of the queue: on_drain () is told once it has no data
	server_test_queue_send (web_socket, SERVER_TEST_JOIN_LARGE, CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE);
	server_test_queue_send (web_socket, SERVER_TEST_JOIN_SMALL, CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE);
	const size_t all[] = { small, 4 + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE, 2 * small, large, small };
	server_test_queue_expect (web_socket, all, 5);

}

// what the backend was asked to send, by the connection whose sends are held
static const char *server_test_held_data = NULL;
static size_t server_test_held_length = 0;

static unsigned int server_test_held_send (CerverHttpWebSocket *web_socket, const char *data, const size_t length) {

	(void) web_socket;

	server_test_held_data = data;
	server_test_held_length = length;

	return 0;

}

static CerverHttpWebSocketSendResult server_test_shared_send (CerverHttpWebSocket *web_socket, const u32 number) {

	u8 message[SERVER_TEST_SHARED_SIZE] = { 0 };
	(void) memcpy (message, &number, sizeof (u32));

	return cerver_http_web_socket_send_binary (web_socket, message, SERVER_TEST_SHARED_SIZE);

}

// a message that does not fit closes the connection while the backend has some that share a buffer: they stay in the
// queue with the close after them, and the ones that waited are dropped. The sends are held, so nothing else leaves
static void server_test_queue_shared (CerverHttpWebSocket *web_socket) {

	const CerverHttpWebSocketTransport *transport = web_socket->transport;

	CerverHttpWebSocketTransport held = *transport;
	held.send = server_test_held_send;
	web_socket->transport = &held;

	// the first one goes alone and the next ones wait for it; it is told as sent, and its client never gets it
	for (u32 number = 0; number <= SERVER_TEST_SHARED_MESSAGES; number++) {
		test_check_true (cerver_http_web_socket_send_result_taken (server_test_shared_send (web_socket, number)));
	}

	// as its loop tells it
	EventCompletion completion;
	(void) memset (&completion, 0, sizeof (EventCompletion));
	completion.operation = EVENT_OPERATION_SEND;
	completion.result = (int) server_test_held_length;
	web_socket->source.methods->completed (&web_socket->source, &completion);

	const size_t length = SERVER_TEST_SHARED_SIZE + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE;
	const size_t shared = SERVER_TEST_SHARED_MESSAGES * length;
	const size_t sending[] = { shared };
	server_test_queue_expect (web_socket, sending, 1);

	while (cerver_http_web_socket_send_result_taken (server_test_shared_send (web_socket, 0)));

	const size_t closing[] = { shared, sizeof (u16) + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE };
	server_test_queue_expect (web_socket, closing, 2);

	// the backend gets what it was asked to send
	web_socket->transport = transport;
	test_check_unsigned_eq (transport->send (web_socket, server_test_held_data, server_test_held_length), 0, NULL);

}

static void server_test_queue_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	if ((size == 4) && !memcmp (data, "fill", 4)) server_test_queue_fill (web_socket);
	else if ((size == 3) && !memcmp (data, "big", 3)) server_test_queue_big (web_socket);
	else if ((size == 7) && !memcmp (data, "sending", 7)) server_test_queue_sending (web_socket);
	else if ((size == 4) && !memcmp (data, "join", 4)) server_test_queue_join (web_socket);
	else if ((size == 6) && !memcmp (data, "shared", 6)) server_test_queue_shared (web_socket);
	else (void) cerver_http_web_socket_send (web_socket, type, data, size);

}

// the queue has no data again: this is told once for each time that a send met its pressure
static void server_test_queue_drain (CerverHttpWebSocket *web_socket) {

	if (cerver_http_web_socket_get_buffered_size (web_socket)) test_counter_add (&counters.drains_with_data);

	test_counter_add (&counters.drains);

}

// the handlers of an endpoint with a pool run in its threads: one of them can wait, the event loop of its
// connection goes on with the others meanwhile
static void server_test_pooled_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	const bool holds = (size == 4) && !memcmp (data, "hold", 4);

	if (holds || ((size == 4) && !memcmp (data, "wait", 4))) {
		test_counter_add (&counters.waits);

		const unsigned int milliseconds = holds ? SERVER_TEST_POOLED_HOLD : SERVER_TEST_POOLED_WAIT;
		const struct timespec wait = { milliseconds / 1000, (long) (milliseconds % 1000) * 1000000L };

		(void) nanosleep (&wait, NULL);

		(void) cerver_http_web_socket_send_text (web_socket, "waited", 6);
	}

	else if ((size == 5) && !memcmp (data, "leave", 5)) {
		(void) cerver_http_web_socket_close (web_socket, SERVER_TEST_POOLED_CODE, NULL);
	}

	else {
		(void) cerver_http_web_socket_send (web_socket, type, data, size);
	}

}

static const CerverHttpWebSocketHandlers server_test_pooled_handlers = {
	NULL, server_test_on_open, server_test_pooled_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// the pings that an application sends in one handler, more than the reserve of the control frames has place
// for: the loop sends none while its handler runs
#define SERVER_TEST_PINGS					16
#define SERVER_TEST_PINGS_FIT				(															\
	CERVER_HTTP_WEB_SOCKET_CONTROL_RESERVE																	\
	/ (CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE + CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE)				\
)

static void server_test_pings_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) type;
	(void) data;
	(void) size;

	u8 payload[CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE] = { 0 };

	for (unsigned int i = 0; i < SERVER_TEST_PINGS; i++) {
		if (!cerver_http_web_socket_ping (web_socket, payload, CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE)) {
			test_counter_add (&counters.pings_taken);
		}
	}

	test_counter_add (&counters.messages);

}

static const CerverHttpWebSocketHandlers server_test_pings_handlers = {
	NULL, server_test_on_open, server_test_pings_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// a handler of a pool that waits until the test lets it go: nothing of its connection is read meanwhile
static pthread_mutex_t server_test_hold_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t server_test_hold_cond = PTHREAD_COND_INITIALIZER;
static bool server_test_hold_released = false;

static void server_test_hold_set (const bool released) {

	(void) pthread_mutex_lock (&server_test_hold_mutex);

	server_test_hold_released = released;

	(void) pthread_cond_broadcast (&server_test_hold_cond);

	(void) pthread_mutex_unlock (&server_test_hold_mutex);

}

static void server_test_held_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) web_socket;
	(void) type;
	(void) data;
	(void) size;

	test_counter_add (&counters.holding);

	(void) pthread_mutex_lock (&server_test_hold_mutex);

	while (!server_test_hold_released) (void) pthread_cond_wait (&server_test_hold_cond, &server_test_hold_mutex);

	(void) pthread_mutex_unlock (&server_test_hold_mutex);

	test_counter_add (&counters.messages);

}

static const CerverHttpWebSocketHandlers server_test_held_handlers = {
	NULL, server_test_on_open, server_test_held_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// a handler that holds the event loop of its connection for longer than the times of a pong and of a close: the
// loop falls behind, and what its peers sent meanwhile waits in their sockets
#define SERVER_TEST_LATE_TIMES				3

static void server_test_late_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	if ((size == 5) && !memcmp (data, "stall", 5)) {
		const unsigned int stall = SERVER_TEST_LATE_TIMES * SERVER_TEST_PONG_TIMEOUT;
		const struct timespec wait = { stall / 1000, (long) (stall % 1000) * 1000000L };

		test_counter_add (&counters.holding);

		(void) nanosleep (&wait, NULL);

		test_counter_add (&counters.stalled);
	}

	else if ((size == 5) && !memcmp (data, "close", 5)) {
		(void) cerver_http_web_socket_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	}

	else {
		(void) cerver_http_web_socket_send (web_socket, type, data, size);
	}

}

static const CerverHttpWebSocketHandlers server_test_late_handlers = {
	NULL, server_test_on_open, server_test_late_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

static const CerverHttpWebSocketHandlers server_test_queue_handlers = {
	NULL, server_test_on_open, server_test_queue_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	server_test_queue_drain
};

// the buffer of the socket of a connection, that does not grow by itself after this
static void server_test_socket_buffer (const CerverHttpWebSocket *web_socket, const int option, const int size) {

	test_check_int_eq (setsockopt (web_socket->source.handle.fd, SOL_SOCKET, option, &size, sizeof (int)), 0, NULL);

}

// a frame that does not fit in the socket of its connection, whose buffer is made small first: its time is the send
// timeout of its endpoint. With "hold" its handler keeps the loop of the connection for some send timeouts right
// after it, and with "long" the frame is a longer one
#define SERVER_TEST_FRAME_SIZE				((size_t) 1 << 22)
#define SERVER_TEST_FRAME_LONG_TIMEOUT		(4 * SERVER_TEST_SEND_TIMEOUT)
#define SERVER_TEST_FRAME_LONG_SIZE			((size_t) 1 << 23)
#define SERVER_TEST_FRAME_BUFFER			(1 << 16)
#define SERVER_TEST_FRAME_HOLD_TIMES		3

static u8 *server_test_frame_bytes = NULL;

static void server_test_frame_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) type;

	const bool is_long = (size == 4) && !memcmp (data, "long", 4);

	server_test_socket_buffer (web_socket, SO_SNDBUF, SERVER_TEST_FRAME_BUFFER);

	(void) cerver_http_web_socket_send (
		web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, server_test_frame_bytes,
		is_long ? SERVER_TEST_FRAME_LONG_SIZE : SERVER_TEST_FRAME_SIZE
	);

	if ((size == 4) && !memcmp (data, "hold", 4)) {
		const unsigned int hold = SERVER_TEST_FRAME_HOLD_TIMES * SERVER_TEST_SEND_TIMEOUT;
		const struct timespec wait = { hold / 1000, (long) (hold % 1000) * 1000000L };

		(void) nanosleep (&wait, NULL);
	}

}

static const CerverHttpWebSocketHandlers server_test_frame_handlers = {
	NULL, server_test_on_open, server_test_frame_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// the connections that keep their loop busy: each message takes some milliseconds and is answered
static unsigned int server_test_busy_cost = 0;

static void server_test_busy_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	const unsigned int cost = __atomic_load_n (&server_test_busy_cost, __ATOMIC_SEQ_CST);
	if (cost) {
		const struct timespec wait = { 0, (long) cost * 1000000L };

		(void) nanosleep (&wait, NULL);
	}

	(void) cerver_http_web_socket_send (web_socket, type, data, size);

}

static const CerverHttpWebSocketHandlers server_test_busy_handlers = {
	NULL, NULL, server_test_busy_message, NULL,
	NULL, NULL, NULL, NULL,
	NULL
};

// messages that are more than what the sockets take, each one filled with its number, and the close behind them
static void server_test_burst_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) type;
	(void) data;
	(void) size;

	server_test_socket_buffer (web_socket, SO_SNDBUF, SERVER_TEST_BURST_BUFFER);

	u8 *message = (u8 *) malloc (SERVER_TEST_BURST_SIZE);
	test_check_ptr (message);

	for (unsigned int i = 0; i < SERVER_TEST_BURST_MESSAGES; i++) {
		(void) memset (message, (int) i, SERVER_TEST_BURST_SIZE);

		if (cerver_http_web_socket_send_result_taken (
			cerver_http_web_socket_send_binary (web_socket, message, SERVER_TEST_BURST_SIZE)
		)) {
			test_counter_add (&counters.burst_taken);
		}
	}

	free (message);

	test_check_unsigned_eq (cerver_http_web_socket_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL), 0, NULL);

}

static const CerverHttpWebSocketHandlers server_test_burst_handlers = {
	NULL, server_test_on_open, server_test_burst_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

static void server_test_flooded_open (CerverHttpWebSocket *web_socket) {

	server_test_socket_buffer (web_socket, SO_RCVBUF, SERVER_TEST_FLOODER_BUFFER);

	test_counter_add (&counters.opened);

}

// a handler that works less fast than its client sends: there is always more to read
static void server_test_flooded_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) web_socket;
	(void) type;
	(void) data;
	(void) size;

	const struct timespec work = { 0, SERVER_TEST_FLOODER_WORK };
	(void) nanosleep (&work, NULL);

	test_counter_add (&counters.messages);

}

static const CerverHttpWebSocketHandlers server_test_flooded_handlers = {
	NULL, server_test_flooded_open, server_test_flooded_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// broadcasts messages bigger than the queue of the connections of the strict endpoint until none takes one: the
// first one is taken by a queue without data, the next one overflows it. The rest of the messages are echoed
static void server_test_spread_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	if ((size == 6) && !memcmp (data, "spread", 6)) {
		char *message = (char *) malloc (SERVER_TEST_QUEUE_BIG);
		test_check_ptr (message);
		(void) memset (message, SERVER_TEST_QUEUE_CHARACTER, SERVER_TEST_QUEUE_BIG);

		const CerverHttpWebSocketTarget target = { NULL, server_test_strict, NULL };

		while (cerver_http_web_socket_broadcast (
			cerver_http_web_socket_get_http (web_socket), &target,
			CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, message, SERVER_TEST_QUEUE_BIG
		)) {
			test_counter_add (&counters.spread_taken);
		}

		free (message);

		test_counter_add (&counters.spreads);
	}

	else {
		(void) cerver_http_web_socket_send (web_socket, type, data, size);
	}

}

static const CerverHttpWebSocketHandlers server_test_spread_handlers = {
	NULL, server_test_on_open, server_test_spread_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// an on_open () of a pool that waits until the test lets it go
static void server_test_hidden_open (CerverHttpWebSocket *web_socket) {

	(void) web_socket;

	test_counter_add (&counters.holding);

	(void) pthread_mutex_lock (&server_test_hold_mutex);

	while (!server_test_hold_released) (void) pthread_cond_wait (&server_test_hold_cond, &server_test_hold_mutex);

	(void) pthread_mutex_unlock (&server_test_hold_mutex);

	test_counter_add (&counters.opened);

}

static const CerverHttpWebSocketHandlers server_test_hidden_handlers = {
	NULL, server_test_hidden_open, server_test_on_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// the application keeps the connection from its on_open () to its on_close (); its data is deleted with it, so
// the count of the deletes is the one of the connections that were released
static void server_test_kept_open (CerverHttpWebSocket *web_socket) {

	cerver_http_web_socket_set_data (web_socket, strdup (server_test_upgrade_data), server_test_delete_data);

	(void) cerver_http_web_socket_retain (web_socket);

	test_counter_add (&counters.opened);

}

static void server_test_kept_close (
	CerverHttpWebSocket *web_socket, u16 code, const char *reason, size_t length
) {

	server_test_on_close (web_socket, code, reason, length);

	cerver_http_web_socket_release (web_socket);

}

static const CerverHttpWebSocketHandlers server_test_kept_handlers = {
	NULL, server_test_kept_open, server_test_on_message, NULL,
	NULL, NULL, server_test_kept_close, server_test_on_error,
	NULL
};

// the endpoints of the tests of what a connection does to its loop, to the others and to its application
static void server_test_loop_routes (CerverHttpGroup *ws) {

	// its close timeout is short, and its close waits behind its messages for longer
	CerverHttpEndpoint *burst = cerver_http_group_web_socket_add (ws, "burst", &server_test_burst_handlers);
	cerver_http_web_socket_settings_set_close_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (burst), SERVER_TEST_PONG_TIMEOUT
	);

	test_check_ptr (cerver_http_group_web_socket_add (ws, "flooded", &server_test_flooded_handlers));
	test_check_ptr (cerver_http_group_web_socket_add (ws, "spread", &server_test_spread_handlers));
	test_check_ptr (cerver_http_group_web_socket_add (ws, "kept", &server_test_kept_handlers));

	// its on_open () waits in the pool, so the loop of its connection goes on
	CerverHttpEndpoint *hidden = cerver_http_group_web_socket_add (ws, "hidden", &server_test_hidden_handlers);
	cerver_http_endpoint_set_pool (hidden, server_test_pool_name);

	server_test_hidden = hidden;

}

// the messages of a burst, all in one write: many times the events of a turn of the loop, with a ping and a
// message in three fragments among them, where a turn ends
#define SERVER_TEST_TURN_MESSAGES			1000
#define SERVER_TEST_TURN_FRAGMENTED		31
#define SERVER_TEST_TURN_INDEX_SIZE		2
#define SERVER_TEST_TURN_BYTE_BITS			0xFF
#define SERVER_TEST_TURN_BYTE_SHIFT		8

// the events of a turn, the same value of CERVER_HTTP_WEB_SOCKET_TURN_EVENTS, that only loop.c knows
#define SERVER_TEST_TURN_EVENTS				(1 << 5)

// the messages of the burst of a handler that takes its time with each one: a turn lasts the time of a pong
// and of a close, and the loop moves its timers once for each two of them, so the burst is the turns of some
// steps of the loop; and the message of the second turn where the handler acts
#define SERVER_TEST_TURN_PACED_MESSAGES		256
#define SERVER_TEST_TURN_PAUSE				(SERVER_TEST_PONG_TIMEOUT >> 5)
#define SERVER_TEST_TURN_ACT_AT				40

// the most milliseconds that a test waits for a burst of that handler, some times what it takes
#define SERVER_TEST_TURN_WAIT				((SERVER_TEST_TURN_PACED_MESSAGES * SERVER_TEST_TURN_PAUSE) << 2)

// what the handler of a burst does when it gets the message where it acts
typedef enum ServerTestTurnAct {

	SERVER_TEST_TURN_ACT_NONE = 0,

	// it closes its connection
	SERVER_TEST_TURN_ACT_CLOSE = 1

} ServerTestTurnAct;

static void server_test_turn_seen (CerverHttpWebSocket *web_socket) {

	const unsigned int turn = web_socket->turn;
	if (turn > __atomic_load_n (&counters.turn_most, __ATOMIC_SEQ_CST)) {
		__atomic_store_n (&counters.turn_most, turn, __ATOMIC_SEQ_CST);
	}

}

// each message has its place in the burst
static void server_test_turn_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) type;

	const u8 *bytes = (const u8 *) data;
	const unsigned int index = (size == SERVER_TEST_TURN_INDEX_SIZE) ?
		(((unsigned int) bytes[0] << SERVER_TEST_TURN_BYTE_SHIFT) | bytes[1]) : SERVER_TEST_TURN_MESSAGES;

	if (index != __atomic_load_n (&counters.turn_next, __ATOMIC_SEQ_CST)) test_counter_add (&counters.turn_disorder);

	if (__atomic_load_n (&counters.closed, __ATOMIC_SEQ_CST)) test_counter_add (&counters.turn_late);

	test_counter_add (&counters.turn_next);

	server_test_turn_seen (web_socket);

	if (__atomic_load_n (&counters.turn_act, __ATOMIC_SEQ_CST) == SERVER_TEST_TURN_ACT_CLOSE) {
		if (index == SERVER_TEST_TURN_ACT_AT) {
			test_check_unsigned_eq (
				cerver_http_web_socket_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL), 0, NULL
			);
		}

		// the messages that were read before the close are still told, but nothing is sent after it
		else if (index > SERVER_TEST_TURN_ACT_AT) {
			const CerverHttpWebSocketSendResult result = cerver_http_web_socket_send_binary (web_socket, data, size);

			if (cerver_http_web_socket_send_result_taken (result)) test_counter_add (&counters.turn_sent);
			else if (result == CERVER_HTTP_WEB_SOCKET_SEND_CLOSED) test_counter_add (&counters.turn_refused);
		}
	}

	const unsigned int pause = __atomic_load_n (&counters.turn_pause, __ATOMIC_SEQ_CST);
	if (pause) {
		const struct timespec wait = {
			pause / (unsigned int) SERVER_TEST_MILLISECONDS,
			(long) (pause % (unsigned int) SERVER_TEST_MILLISECONDS) * SERVER_TEST_NANOSECONDS_PER_MILLISECOND
		};

		(void) nanosleep (&wait, NULL);
	}

}

static void server_test_turn_ping (CerverHttpWebSocket *web_socket, const void *data, size_t size) {

	(void) data;
	(void) size;

	__atomic_store_n (&counters.turn_ping, __atomic_load_n (&counters.turn_next, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);

	server_test_turn_seen (web_socket);

}

static const CerverHttpWebSocketHandlers server_test_turn_handlers = {
	NULL, server_test_on_open, server_test_turn_message, NULL,
	server_test_turn_ping, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// the frames of a message of a burst, that is its place in it: one frame, or three when it is fragmented (a
// byte, the rest, and an empty end). With a compressor the message is compressed, with the context of the ones
// before it
static size_t server_test_turn_frames (
	u8 *buffer, const unsigned int index, const bool fragmented, CerverHttpWebSocketDeflate *deflate
) {

	const u8 place[SERVER_TEST_TURN_INDEX_SIZE] = {
		(u8) ((index >> SERVER_TEST_TURN_BYTE_SHIFT) & SERVER_TEST_TURN_BYTE_BITS), (u8) (index & SERVER_TEST_TURN_BYTE_BITS)
	};

	const u8 *payload = place;
	size_t payload_size = SERVER_TEST_TURN_INDEX_SIZE;
	if (deflate) {
		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_compress (
				deflate, place, SERVER_TEST_TURN_INDEX_SIZE, true, &payload, &payload_size
			), 0, NULL
		);
	}

	const bool compressed = (deflate != NULL);

	size_t size = 0;
	if (fragmented) {
		size += raw_frame (buffer, false, compressed, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, payload, 1, true);
		size += raw_frame (
			buffer + size, false, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, payload + 1, payload_size - 1, true
		);
		size += raw_frame (buffer + size, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, NULL, 0, true);
	}

	else {
		size = raw_frame (buffer, true, compressed, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, payload, payload_size, true);
	}

	return size;

}

// the frames of a burst: a message for each place, one of them fragmented where a turn ends, and a ping before
// the message of the middle
static size_t server_test_turn_burst (u8 *buffer, const unsigned int messages, CerverHttpWebSocketDeflate *deflate) {

	size_t size = 0;

	for (unsigned int index = 0; index < messages; index++) {
		if (index == (messages >> 1)) {
			size += raw_frame (buffer + size, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, NULL, 0, true);
		}

		size += server_test_turn_frames (buffer + size, index, index == SERVER_TEST_TURN_FRAGMENTED, deflate);
	}

	return size;

}

// compressed messages of many times their bytes in the socket, as many as some batches of a job of a pool
#define SERVER_TEST_BULK_MESSAGES			64
#define SERVER_TEST_BULK_SIZE				(1 << 16)

// each message is filled with its place; the events of the job that has it are the ones of its batch
static void server_test_bulk_message (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) type;

	const unsigned int next = __atomic_load_n (&counters.bulk_next, __ATOMIC_SEQ_CST);
	if ((size != SERVER_TEST_BULK_SIZE) || (((const u8 *) data)[0] != (u8) next)) test_counter_add (&counters.bulk_disorder);

	test_counter_add (&counters.bulk_next);

	const unsigned int batch = (unsigned int) web_socket->events.running.size;
	if (batch > __atomic_load_n (&counters.bulk_most, __ATOMIC_SEQ_CST)) {
		__atomic_store_n (&counters.bulk_most, batch, __ATOMIC_SEQ_CST);
	}

}

static const CerverHttpWebSocketHandlers server_test_bulk_handlers = {
	NULL, server_test_on_open, server_test_bulk_message, NULL,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

// the messages that a connection of pieces gets: the bytes of each one, that is filled with its place
#define SERVER_TEST_PIECES_MAX				64

static unsigned int server_test_pieces_sizes[SERVER_TEST_PIECES_MAX];

// the pieces of a message add up to what was sent, every byte is the place of its message, and its end comes
static void server_test_pieces_fragment (
	CerverHttpWebSocket *web_socket,
	CerverHttpWebSocketOpcode type, const void *data, size_t size, bool first, bool last
) {

	(void) web_socket;
	(void) type;

	const unsigned int done = __atomic_load_n (&counters.pieces_done, __ATOMIC_SEQ_CST);

	if (first) __atomic_store_n (&counters.pieces_bytes, 0, __ATOMIC_SEQ_CST);

	bool same = true;
	for (size_t i = 0; same && (i < size); i++) same = (((const u8 *) data)[i] == (u8) done);
	if (!same) test_counter_add (&counters.pieces_bad);

	const unsigned int bytes = __atomic_add_fetch (&counters.pieces_bytes, (unsigned int) size, __ATOMIC_SEQ_CST);

	if (last) {
		const unsigned int expected = (done < SERVER_TEST_PIECES_MAX) ?
			__atomic_load_n (&server_test_pieces_sizes[done], __ATOMIC_SEQ_CST) : 0;

		if ((done >= SERVER_TEST_PIECES_MAX) || (bytes != expected)) test_counter_add (&counters.pieces_bad);

		test_counter_add (&counters.pieces_done);
	}

}

static const CerverHttpWebSocketHandlers server_test_pieces_handlers = {
	NULL, server_test_on_open, NULL, server_test_pieces_fragment,
	NULL, NULL, server_test_on_close, server_test_on_error,
	NULL
};

static void server_test_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *ws = cerver_http_group_create (http_cerver, "ws");
	test_check_ptr (ws);

	// the endpoints without their own handlers take the ones of the group
	cerver_http_group_set_web_socket (ws, &server_test_echo_handlers);

	test_check_ptr (cerver_http_group_web_socket_add (ws, "echo", NULL));

	CerverHttpEndpoint *plain = cerver_http_group_get (ws, "plain", server_test_plain_handler);
	cerver_http_endpoint_set_web_socket (plain, &server_test_echo_handlers);

	CerverHttpEndpoint *auth = cerver_http_group_web_socket_add (ws, "auth", NULL);
	cerver_http_endpoint_set_auth (auth, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (auth, server_test_authenticate);

	CerverHttpEndpoint *origin = cerver_http_group_web_socket_add (ws, "origin", NULL);
	cerver_http_web_socket_settings_set_origin_check (cerver_http_endpoint_get_web_socket_settings (origin), true);

	CerverHttpEndpoint *protocols = cerver_http_group_web_socket_add (ws, "protocols", NULL);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_protocols (
			cerver_http_endpoint_get_web_socket_settings (protocols), server_test_protocols, SERVER_TEST_N_PROTOCOLS
		), 0, NULL
	);

	CerverHttpEndpoint *upgrade = cerver_http_group_web_socket_add (ws, "upgrade", &server_test_upgrade_handlers);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_protocols (
			cerver_http_endpoint_get_web_socket_settings (upgrade), server_test_protocols, SERVER_TEST_N_PROTOCOLS
		), 0, NULL
	);

	CerverHttpEndpoint *adopt = cerver_http_group_web_socket_add (ws, "adopt", &server_test_adopt_handlers);
	cerver_http_endpoint_set_auth (adopt, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (adopt, server_test_authenticate);

	CerverHttpEndpoint *guarded = cerver_http_group_web_socket_add (ws, "guarded", NULL);
	test_check_unsigned_eq (cerver_http_endpoint_add_before (guarded, server_test_guard), 0, NULL);

	test_check_ptr (cerver_http_group_web_socket_add (ws, "control", &server_test_control_handlers));

	// its connections wait for the close of their peers longer than the drain of the cerver of its test
	CerverHttpEndpoint *patient = cerver_http_group_web_socket_add (ws, "patient", NULL);
	cerver_http_web_socket_settings_set_close_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (patient), SERVER_TEST_PATIENT_CLOSE_TIMEOUT
	);

	server_test_settings_routes (ws);

	// more protocols than an endpoint has, and one that is not a token: the list stays as it was
	static const char *many[CERVER_HTTP_WEB_SOCKET_MAX_PROTOCOLS + 1] = {
		"p0", "p1", "p2", "p3", "p4", "p5", "p6", "p7", "p8", "p9", "p10", "p11", "p12", "p13", "p14", "p15", "p16"
	};

	static const char *spaced[] = { "chat", "not a token" };

	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_protocols (
			cerver_http_endpoint_get_web_socket_settings (upgrade), many, CERVER_HTTP_WEB_SOCKET_MAX_PROTOCOLS + 1
		), 1, NULL
	);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_protocols (cerver_http_endpoint_get_web_socket_settings (upgrade), spaced, 2), 1, NULL
	);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_protocols (
			cerver_http_endpoint_get_web_socket_settings (upgrade), many, CERVER_HTTP_WEB_SOCKET_MAX_PROTOCOLS
		), 0, NULL
	);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_protocols (
			cerver_http_endpoint_get_web_socket_settings (upgrade), server_test_protocols, SERVER_TEST_N_PROTOCOLS
		), 0, NULL
	);

	CerverHttpEndpoint *compressed = cerver_http_group_web_socket_add (ws, "compressed", NULL);
	cerver_http_web_socket_settings_set_compression (cerver_http_endpoint_get_web_socket_settings (compressed), true);

	CerverHttpEndpoint *small = cerver_http_group_web_socket_add (ws, "small", NULL);
	cerver_http_web_socket_settings_set_max_message (cerver_http_endpoint_get_web_socket_settings (small), SERVER_TEST_SMALL_MESSAGE);

	CerverHttpEndpoint *ping = cerver_http_group_web_socket_add (ws, "ping", NULL);
	cerver_http_web_socket_settings_set_ping_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (ping), SERVER_TEST_PING_INTERVAL, SERVER_TEST_PONG_TIMEOUT
	);

	CerverHttpEndpoint *slow = cerver_http_group_web_socket_add (ws, "slow", NULL);
	cerver_http_web_socket_settings_set_send_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (slow), SERVER_TEST_SEND_TIMEOUT
	);

	test_check_ptr (cerver_http_group_web_socket_add (ws, "stream", &server_test_stream_handlers));

	// the handlers of this endpoint run in a pool of threads, like its requests
	test_check_ptr (cerver_http_pool_create (http_cerver, server_test_pool_name, SERVER_TEST_POOL_THREADS));
	CerverHttpEndpoint *pooled = cerver_http_group_web_socket_add (ws, "pooled", &server_test_pooled_handlers);
	cerver_http_endpoint_set_pool (pooled, server_test_pool_name);
	cerver_http_web_socket_settings_set_close_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (pooled), SERVER_TEST_POOLED_CLOSE_TIMEOUT
	);

	// the same with a closing handshake shorter than the wait of its handler
	CerverHttpEndpoint *brief = cerver_http_group_web_socket_add (ws, "brief", &server_test_pooled_handlers);
	cerver_http_endpoint_set_pool (brief, server_test_pool_name);
	cerver_http_web_socket_settings_set_close_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (brief), SERVER_TEST_POOLED_WAIT / SERVER_TEST_POOLED_BRIEF
	);

	// messages in pieces, compressed or not: with its handlers in the loop, and in the pool
	CerverHttpEndpoint *pieces = cerver_http_group_web_socket_add (ws, "pieces", &server_test_pieces_handlers);
	cerver_http_web_socket_settings_set_compression (cerver_http_endpoint_get_web_socket_settings (pieces), true);

	CerverHttpEndpoint *chunks = cerver_http_group_web_socket_add (ws, "chunks", &server_test_pieces_handlers);
	cerver_http_endpoint_set_pool (chunks, server_test_pool_name);
	cerver_http_web_socket_settings_set_compression (cerver_http_endpoint_get_web_socket_settings (chunks), true);

	// compressed messages, with its handlers in the pool
	CerverHttpEndpoint *bulk = cerver_http_group_web_socket_add (ws, "bulk", &server_test_bulk_handlers);
	cerver_http_endpoint_set_pool (bulk, server_test_pool_name);
	cerver_http_web_socket_settings_set_compression (cerver_http_endpoint_get_web_socket_settings (bulk), true);

	test_check_ptr (cerver_http_group_web_socket_add (ws, "pings", &server_test_pings_handlers));

	// its peer must answer its pings and its close soon, and one of its handlers can hold its loop
	CerverHttpEndpoint *late = cerver_http_group_web_socket_add (ws, "late", &server_test_late_handlers);
	CerverHttpWebSocketSettings *late_settings = cerver_http_endpoint_get_web_socket_settings (late);
	cerver_http_web_socket_settings_set_ping_milliseconds (late_settings, SERVER_TEST_PING_INTERVAL, SERVER_TEST_PONG_TIMEOUT);
	cerver_http_web_socket_settings_set_close_timeout_milliseconds (late_settings, SERVER_TEST_PONG_TIMEOUT);

	// the same without pings: the connection that holds the loop of the other one
	test_check_ptr (cerver_http_group_web_socket_add (ws, "turn", &server_test_turn_handlers));

	// the times of its pongs and of its closes are short, and its handler can take longer with what was read
	CerverHttpEndpoint *paced = cerver_http_group_web_socket_add (ws, "paced", &server_test_turn_handlers);
	CerverHttpWebSocketSettings *paced_settings = cerver_http_endpoint_get_web_socket_settings (paced);
	cerver_http_web_socket_settings_set_ping_milliseconds (paced_settings, SERVER_TEST_PING_INTERVAL, SERVER_TEST_PONG_TIMEOUT);
	cerver_http_web_socket_settings_set_close_timeout_milliseconds (paced_settings, SERVER_TEST_PONG_TIMEOUT);

	CerverHttpEndpoint *packed = cerver_http_group_web_socket_add (ws, "packed", &server_test_turn_handlers);
	cerver_http_web_socket_settings_set_compression (cerver_http_endpoint_get_web_socket_settings (packed), true);

	// the frames whose time is a send timeout of one tick of the loops, and of some of them
	CerverHttpEndpoint *frame = cerver_http_group_web_socket_add (ws, "frame", &server_test_frame_handlers);
	cerver_http_web_socket_settings_set_send_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (frame), SERVER_TEST_SEND_TIMEOUT
	);

	CerverHttpEndpoint *frame_long = cerver_http_group_web_socket_add (ws, "frame-long", &server_test_frame_handlers);
	cerver_http_web_socket_settings_set_send_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (frame_long), SERVER_TEST_FRAME_LONG_TIMEOUT
	);

	test_check_ptr (cerver_http_group_web_socket_add (ws, "busy", &server_test_busy_handlers));

	CerverHttpEndpoint *staller = cerver_http_group_web_socket_add (ws, "staller", &server_test_late_handlers);
	cerver_http_web_socket_settings_set_ping_milliseconds (cerver_http_endpoint_get_web_socket_settings (staller), 0, 0);

	// its handlers wait in the pool, and its peer must answer its pings soon
	CerverHttpEndpoint *held = cerver_http_group_web_socket_add (ws, "held", &server_test_held_handlers);
	cerver_http_endpoint_set_pool (held, server_test_pool_name);
	cerver_http_web_socket_settings_set_ping_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (held), SERVER_TEST_PING_INTERVAL, SERVER_TEST_PONG_TIMEOUT
	);

	// a queue of the least size, that rejects what does not fit; and one that closes its connection instead
	CerverHttpEndpoint *queue = cerver_http_group_web_socket_add (ws, "queue", &server_test_queue_handlers);
	CerverHttpWebSocketSettings *queue_settings = cerver_http_endpoint_get_web_socket_settings (queue);
	test_check_unsigned_eq (cerver_http_web_socket_settings_set_queue_size (queue_settings, SERVER_TEST_QUEUE_SIZE), 0, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_settings_set_queue_size (queue_settings, SERVER_TEST_QUEUE_SIZE - 1), 1, NULL);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_overflow (queue_settings, (CerverHttpWebSocketOverflow) 64), 1, NULL
	);

	CerverHttpEndpoint *join = cerver_http_group_web_socket_add (ws, "join", &server_test_queue_handlers);
	test_check_unsigned_eq (cerver_http_web_socket_settings_set_queue_size (
		cerver_http_endpoint_get_web_socket_settings (join), SERVER_TEST_JOIN_QUEUE_SIZE
	), 0, NULL);

	CerverHttpEndpoint *strict = cerver_http_group_web_socket_add (ws, "strict", &server_test_queue_handlers);
	CerverHttpWebSocketSettings *strict_settings = cerver_http_endpoint_get_web_socket_settings (strict);
	test_check_unsigned_eq (cerver_http_web_socket_settings_set_queue_size (strict_settings, SERVER_TEST_QUEUE_SIZE), 0, NULL);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_overflow (strict_settings, CERVER_HTTP_WEB_SOCKET_OVERFLOW_CLOSE), 0, NULL
	);
	server_test_strict = strict;

	server_test_loop_routes (ws);

	test_check_ptr (cerver_http_group_web_socket_add (ws, "closer", &server_test_closer_handlers));

	// every connection of the cerver waits this for the close frame of its peer
	cerver_http_web_socket_settings_set_close_timeout_milliseconds (
		cerver_http_group_get_web_socket_settings (ws), SERVER_TEST_CLOSE_TIMEOUT
	);

	test_check_unsigned_eq (cerver_http_add_origin_to_whitelist (http_cerver, server_test_origin), 0, NULL);

}

static void *server_test_thread (void *server_ptr) {

	ServerTest *server = (ServerTest *) server_ptr;

	(void) cerver_start (server->cerver);

	return NULL;

}

// the stop of the backend of the loops, and the one of the test in its place: when the test asks for it, the
// next handle that is stopped has a read asked first, as the socket of an upgrade that the loop still reads
static unsigned int (*server_test_backend_stop) (EventBackend *backend, EventHandle *handle) = NULL;
static unsigned int server_test_stop_busy = 0;
static unsigned int server_test_stops_busy = 0;
static unsigned int server_test_stops_pending = 0;

// the handle of a connection whose 101 was sent: the stop that gives its socket to its WebSocket
static bool server_test_stop_is_upgrade (const EventHandle *handle) {

	return (handle->type == EVENT_HANDLE_TYPE_CONNECTION)
		&& ((const HttpConnection *) handle->owner)->receive.upgraded;

}

static unsigned int server_test_stop_with_read (EventBackend *backend, EventHandle *handle) {

	unsigned int asked = 1;
	const bool busy = server_test_stop_is_upgrade (handle) && __atomic_compare_exchange_n (
		&server_test_stop_busy, &asked, 0, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
	);

	if (busy) (void) event_backend_receive (backend, handle);

	const unsigned int pending = server_test_backend_stop (backend, handle);

	if (busy) {
		if (pending) test_counter_add (&server_test_stops_pending);

		test_counter_add (&server_test_stops_busy);
	}

	return pending;

}

// the loops exist when their cerver starts and their threads do not yet: they read their backend after this
static void *server_test_stop_set (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	const EventLoopGroup *group = __atomic_load_n (&event_data->cerver->event_loops, __ATOMIC_SEQ_CST);
	for (unsigned int idx = 0; group && (idx < group->n_loops); idx++) {
		EventBackend *backend = group->loops[idx]->backend;

		if (backend->stop != server_test_stop_with_read) {
			server_test_backend_stop = backend->stop;
			backend->stop = server_test_stop_with_read;
		}
	}

	cerver_event_data_delete (event_data);

	return NULL;

}

// the event loops of the next cerver of the tests, 0 for the ones of the run
static unsigned int server_test_loops = 0;

static ServerTest *server_test_start (const unsigned int max_connections) {

	(void) memset (&counters, 0, sizeof (ServerTestCounters));

	ServerTest *server = (ServerTest *) calloc (1, sizeof (ServerTest));
	test_check_ptr (server);

	server->fds = raw_open_fds ();
	server->port = server_test_port++;

	Cerver *cerver = cerver_create_web ("websocket-test", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_io_threads (cerver, server_test_loops ? server_test_loops : test_io_threads ());
	cerver_set_reusable_address_flags (cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (cerver, SERVER_TEST_THREADS);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	if (max_connections) cerver_http_set_web_socket_max_connections (http_cerver, max_connections);

	server_test_routes (http_cerver);

	test_check_unsigned_eq (
		cerver_event_register (cerver, CERVER_EVENT_STARTED, server_test_stop_set, NULL, NULL, false, false), 0, NULL
	);

	server->cerver = cerver;
	server->http_cerver = http_cerver;

	test_check_int_eq (pthread_create (&server->thread, NULL, server_test_thread, server), 0, NULL);

	// the first connection waits until it listens
	(void) close (raw_connect (server->port));

	return server;

}

static void server_test_stop (ServerTest *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	// every connection and its thread ended with the cerver
	if (raw_open_fds () != server->fds) raw_print_fds ();
	test_check_unsigned_eq (raw_open_fds (), server->fds, NULL);

	free (server);

}

// waits until the server ended the connections it opened
static void server_test_wait_closed (const unsigned int expected) {

	test_check_unsigned_eq (test_wait_counter (&counters.closed, expected, TEST_WAIT_SECONDS), expected, NULL);

}

static unsigned int server_test_status (const u16 port, const char *path, const char *headers) {

	const int fd = raw_connect (port);

	char response[RAW_RESPONSE_SIZE];
	const unsigned int status = (unsigned int) raw_upgrade (fd, path, headers, response);
	(void) close (fd);

	return status;

}

// the status of a request that is sent as it is, like an upgrade that is not valid
static unsigned int server_test_request_status (const u16 port, const char *request) {

	const int fd = raw_connect (port);

	char response[RAW_RESPONSE_SIZE];
	const unsigned int status = (unsigned int) raw_request (fd, request, strlen (request), response);
	(void) close (fd);

	return status;

}

// the places that the upgrades and the connections of the cerver have taken
static unsigned int server_test_reserved (const ServerTest *server) {

	CerverHttpWebSocketRegistry *registry = server->http_cerver->web_sockets;

	(void) pthread_mutex_lock (&registry->mutex);
	const unsigned int reserved = registry->reserved;
	(void) pthread_mutex_unlock (&registry->mutex);

	return reserved;

}

// waits until the places that the upgrades reserved are the expected ones: an upgrade that is rejected
// gives its place back when its request ends, after its client got the response
static unsigned int server_test_wait_reserved (const ServerTest *server, const unsigned int expected) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	unsigned int reserved = server_test_reserved (server);
	while ((reserved != expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		reserved = server_test_reserved (server);
	}

	return reserved;

}

// a frame of the server, it must arrive
static void server_test_expect_frame (
	RawReader *reader, const u8 opcode, const void *data, const size_t size
) {

	RawFrame frame;
	test_check (raw_read_frame (reader, &frame, RAW_TIMEOUT), "the frame did not arrive");
	test_check_int_eq (frame.opcode, opcode, NULL);
	test_check_unsigned_eq (frame.size, size, NULL);
	test_check ((!size || !memcmp (frame.data, data, size)), "the payload is wrong");
	test_check_true (frame.fin);
	raw_frame_delete (&frame);

}

// the close frame of the server, and the end of its connection
static void server_test_expect_close (RawReader *reader, const u16 code) {

	RawFrame frame;
	test_check (raw_read_frame (reader, &frame, RAW_TIMEOUT), "the close frame did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (raw_close_code (&frame), code, NULL);
	raw_frame_delete (&frame);

	test_check (raw_wait_end (reader, RAW_TIMEOUT), "the server did not end the connection");

}

#pragma endregion

#pragma region tests

// the statuses of the upgrades over TCP
static void test_server_handshake (void) {

	ServerTest *server = server_test_start (0);
	const u16 port = server->port;

	test_check_unsigned_eq (server_test_status (port, "/ws/echo", NULL), 101, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/auth", NULL), 401, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/auth", "Authorization: secret\r\n"), 101, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/origin", "Origin: https://other.test\r\n"), 403, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/origin", NULL), 403, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/origin", "Origin: https://cerver.test\r\n"), 101, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/upgrade", "X-Reject: yes\r\n"), 409, NULL);

	// the protocol of the response is the first one of the server that the client offered
	const int fd = raw_connect (port);
	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (raw_upgrade (fd, "/ws/protocols", "Sec-WebSocket-Protocol: other, chat, chat.v2\r\n", response), 101, NULL);
	test_check (strstr (response, "Sec-WebSocket-Protocol: chat.v2\r\n") != NULL, "the protocol is not the first one of the server");
	(void) close (fd);

	// echo, auth, origin and protocols were accepted
	server_test_wait_closed (4);

	CerverHttpWebSocketStats stats;
	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (server->http_cerver, &stats), 0, NULL);
	test_check_unsigned_eq (stats.n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTION_ORIGIN], 2, NULL);
	test_check_unsigned_eq (stats.n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTION_APPLICATION], 1, NULL);

	server_test_stop (server);

}

// echoes of every size, around the limits of the encodings of the length
static void test_server_echo (void) {

	static const size_t sizes[] = { 0, 1, 125, 126, 127, 1000, 65535, 65536, SERVER_TEST_LARGE_MESSAGE };

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	u8 *data = (u8 *) malloc (SERVER_TEST_LARGE_MESSAGE);
	test_check_ptr (data);
	for (size_t i = 0; i < SERVER_TEST_LARGE_MESSAGE; i++) data[i] = (u8) ('a' + (i % 26));

	for (size_t i = 0; i < (sizeof (sizes) / sizeof (sizes[0])); i++) {
		raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, data, sizes[i]);
		server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, data, sizes[i]);

		raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, data, sizes[i]);
		server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, data, sizes[i]);
	}

	raw_send_close (fd, 1000, "done");
	server_test_expect_close (&reader, 1000);
	server_test_wait_closed (1);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), 1000, NULL);

	raw_reader_end (&reader);
	(void) close (fd);
	free (data);

	server_test_stop (server);

}

// the frames that came with the request, and a frame sent one byte at a time
static void test_server_pipelined (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_connect (server->port);

	char request[RAW_RESPONSE_SIZE];
	size_t length = (size_t) snprintf (request, RAW_RESPONSE_SIZE, RAW_UPGRADE_FORMAT, "/ws/echo", "");
	length += raw_frame ((u8 *) request + length, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "first", 5, true);
	length += raw_frame ((u8 *) request + length, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "second", 6, true);
	raw_send (fd, request, length);

	RawReader reader;
	raw_reader_init (&reader, fd);

	// the response is read by the reader too, as the first bytes are not a frame
	char response[RAW_RESPONSE_SIZE] = { 0 };
	size_t received = 0;
	while (!strstr (response, "\r\n\r\n") && (received < (RAW_RESPONSE_SIZE - 1))) {
		test_check (recv (fd, response + received, 1, 0) == 1, "the response did not arrive");
		received += 1;
	}

	test_check (!strncmp (response, "HTTP/1.1 101", 12), "the upgrade was not accepted");
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "first", 5);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "second", 6);

	const int enabled = 1;
	(void) setsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof (int));

	u8 frame[CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE + SERVER_TEST_TEXT_SIZE];
	const size_t size = raw_frame (frame, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "byte by byte", 12, true);
	for (size_t i = 0; i < size; i++) raw_send (fd, frame + i, 1);

	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "byte by byte", 12);

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// a fragmented message with a ping between its fragments, the pong arrives first
static void test_server_fragments (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_frame (fd, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "Hel", 3);
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, "ping", 4);
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, "lo", 2);

	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, "ping", 4);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "Hello", 5);

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// the server closes, the client answers, the server ends the TCP connection
static void test_server_close_server (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/closer", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	RawFrame frame;
	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the close did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (raw_close_code (&frame), 4000, NULL);
	test_check ((frame.size == 5) && !memcmp (frame.data + 2, "bye", 3), "the reason is wrong");
	raw_frame_delete (&frame);

	raw_send_close (fd, 4000, NULL);
	test_check (raw_wait_end (&reader, RAW_TIMEOUT), "the server did not end the connection");
	server_test_wait_closed (1);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), 4000, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	// a client that never answers ends with the close timeout of the server
	const int silent = raw_open (server->port, "/ws/closer", NULL);
	RawReader silent_reader;
	raw_reader_init (&silent_reader, silent);
	test_check (raw_wait_end (&silent_reader, RAW_TIMEOUT), "the close timeout did not end the connection");
	server_test_wait_closed (2);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_CLOSE_TIMEOUT, NULL);

	raw_reader_end (&reader);
	raw_reader_end (&silent_reader);
	(void) close (fd);
	(void) close (silent);

	server_test_stop (server);

}

// a broken frame is answered with its close code and the end of the connection,
// that reports a protocol error and that code: only the error of the last case was checked
static void server_test_protocol_error (
	const u16 port, const char *path, const u8 *bytes, const size_t size,
	const u16 code, const unsigned int closed
) {

	const int fd = raw_open (port, path, NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send (fd, bytes, size);
	server_test_expect_close (&reader, code);

	raw_reader_end (&reader);
	(void) close (fd);

	server_test_wait_closed (closed);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), closed, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_PROTOCOL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), code, NULL);

	// the next case must set them again
	__atomic_store_n (&counters.last_error, CERVER_HTTP_WEB_SOCKET_ERROR_NONE, __ATOMIC_SEQ_CST);
	__atomic_store_n (&counters.last_code, 0, __ATOMIC_SEQ_CST);

}

static void test_server_protocol_errors (void) {

	ServerTest *server = server_test_start (0);
	const u16 port = server->port;

	u8 buffer[SERVER_TEST_SMALL_MESSAGE * 2];
	size_t size = raw_frame (buffer, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "unmasked", 8, false);
	server_test_protocol_error (port, "/ws/echo", buffer, size, 1002, 1);

	size = raw_frame (buffer, true, false, 0x3, "reserved", 8, true);
	server_test_protocol_error (port, "/ws/echo", buffer, size, 1002, 2);

	size = raw_frame (buffer, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "\xC0\xAF", 2, true);
	server_test_protocol_error (port, "/ws/echo", buffer, size, 1007, 3);

	size = raw_frame (buffer, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, "alone", 5, true);
	server_test_protocol_error (port, "/ws/echo", buffer, size, 1002, 4);

	size = raw_frame (buffer, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, "\x03\xED", 2, true);
	server_test_protocol_error (port, "/ws/echo", buffer, size, 1002, 5);

	size = raw_frame (buffer, true, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "a", 1, true);
	server_test_protocol_error (port, "/ws/echo", buffer, size, 1002, 6);

	u8 large[SERVER_TEST_SMALL_MESSAGE + 1];
	(void) memset (large, 'x', sizeof (large));
	size = raw_frame (buffer, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, large, sizeof (large), true);
	server_test_protocol_error (port, "/ws/small", buffer, size, 1009, 7);

	// a length that is not the shortest encoding of its value: 5 bytes in the 16 bits form
	static const u8 long_length[] = { 0x81, 0xFE, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 'H', 'e', 'l', 'l', 'o' };
	server_test_protocol_error (port, "/ws/echo", long_length, sizeof (long_length), 1002, 8);

	// none of them was a message for its connection
	test_check_unsigned_eq (__atomic_load_n (&counters.messages, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_stop (server);

}

// a client that leaves without a close: a reset, a close of the socket and in the middle of a frame
static void test_server_abrupt (void) {

	ServerTest *server = server_test_start (0);

	// a reset is an error of its receive, the end of the connection of the peer is not an error
	int fd = raw_open (server->port, "/ws/echo", NULL);
	raw_reset (fd);
	server_test_wait_closed (1);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_RECEIVE, NULL);

	fd = raw_open (server->port, "/ws/echo", NULL);
	(void) close (fd);
	server_test_wait_closed (2);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 1, NULL);

	fd = raw_open (server->port, "/ws/echo", NULL);
	u8 buffer[CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE + SERVER_TEST_TEXT_SIZE];
	const size_t size = raw_frame (buffer, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "never ends", 10, true);
	raw_send (fd, buffer, size / 2);
	(void) shutdown (fd, SHUT_WR);
	server_test_wait_closed (3);
	(void) close (fd);

	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.messages, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_stop (server);

}

// the pings of the server: answered, the connection lives, and not answered, it ends
static void test_server_ping (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/ping", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	for (unsigned int i = 0; i < 3; i++) {
		RawFrame frame;
		test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the ping did not arrive");
		test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, NULL);
		raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, frame.data, frame.size);
		raw_frame_delete (&frame);
	}

	test_check_unsigned_eq (__atomic_load_n (&counters.closed, __ATOMIC_SEQ_CST), 0, NULL);

	// the pings that are not answered end the connection
	test_check (raw_wait_end (&reader, RAW_TIMEOUT), "the connection was not ended without its pongs");
	server_test_wait_closed (1);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_PONG_TIMEOUT, NULL);

	raw_reader_end (&reader);
	(void) close (fd);

	server_test_stop (server);

}

typedef struct ServerTestSender {

	CerverHttpWebSocket *web_socket;
	unsigned int id;

} ServerTestSender;

static void *server_test_sender (void *sender_ptr) {

	const ServerTestSender *sender = (const ServerTestSender *) sender_ptr;

	char text[SERVER_TEST_TEXT_SIZE];
	for (unsigned int i = 0; i < SERVER_TEST_SENDER_MESSAGES; i++) {
		// the size of each message changes, so a frame mixed with another one is noticed
		const int length = snprintf (
			text, SERVER_TEST_TEXT_SIZE, "%u:%u:%.*s",
			sender->id, i, (int) (i % 64), "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
		);

		test_check_unsigned_eq (cerver_http_web_socket_send_text (sender->web_socket, text, (size_t) length), 0, NULL);
	}

	return NULL;

}

static void server_test_take (CerverHttpWebSocket *web_socket, void *args) {

	*((CerverHttpWebSocket **) args) = cerver_http_web_socket_retain (web_socket);

}

// keeps only the first connection that it is given
static void server_test_take_first (CerverHttpWebSocket *web_socket, void *args) {

	CerverHttpWebSocket **taken = (CerverHttpWebSocket **) args;
	if (!*taken) *taken = cerver_http_web_socket_retain (web_socket);

}

// many threads send to the same connection, every message arrives whole and in the order of its thread
static void test_server_concurrent_sends (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	CerverHttpWebSocket *web_socket = NULL;
	cerver_http_web_socket_for_each (server->http_cerver, NULL, server_test_take, &web_socket);
	test_check_ptr (web_socket);

	pthread_t threads[SERVER_TEST_SENDERS];
	ServerTestSender senders[SERVER_TEST_SENDERS];
	for (unsigned int i = 0; i < SERVER_TEST_SENDERS; i++) {
		senders[i].web_socket = web_socket;
		senders[i].id = i;
		test_check_int_eq (pthread_create (&threads[i], NULL, server_test_sender, &senders[i]), 0, NULL);
	}

	RawReader reader;
	raw_reader_init (&reader, fd);

	unsigned int next[SERVER_TEST_SENDERS] = { 0 };
	for (unsigned int n = 0; n < (SERVER_TEST_SENDERS * SERVER_TEST_SENDER_MESSAGES); n++) {
		RawFrame frame;
		test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "a message did not arrive");
		test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, NULL);

		char text[SERVER_TEST_TEXT_SIZE] = { 0 };
		(void) memcpy (text, frame.data, frame.size);
		unsigned int id = 0;
		unsigned int sequence = 0;
		test_check_int_eq (sscanf (text, "%u:%u:", &id, &sequence), 2, NULL);
		test_check (id < SERVER_TEST_SENDERS, "the message is broken");
		test_check_unsigned_eq (sequence, next[id], NULL);
		test_check_unsigned_eq (strlen (strrchr (text, ':') + 1), sequence % 64, NULL);
		next[id] += 1;

		raw_frame_delete (&frame);
	}

	for (unsigned int i = 0; i < SERVER_TEST_SENDERS; i++) {
		test_check_int_eq (pthread_join (threads[i], NULL), 0, NULL);
	}

	raw_send_close (fd, 1000, NULL);
	server_test_expect_close (&reader, 1000);
	server_test_wait_closed (1);

	// a send of a connection that ended fails without touching its socket
	test_check_unsigned_eq (cerver_http_web_socket_send_text (web_socket, "late", 4), CERVER_HTTP_WEB_SOCKET_SEND_CLOSED, NULL);
	test_check_int_eq (cerver_http_web_socket_get_state (web_socket), CERVER_HTTP_WEB_SOCKET_STATE_CLOSED, NULL);
	cerver_http_web_socket_release (web_socket);

	raw_reader_end (&reader);
	(void) close (fd);

	server_test_stop (server);

}

// the rooms and the broadcasts
// the connections of a room that the application sees, of every room without one
static unsigned int server_test_count (CerverHttp *http_cerver, const char *room) {

	CerverHttpWebSocketTarget target = { room, NULL, NULL };

	return cerver_http_web_socket_count (http_cerver, room ? &target : NULL);

}

// a message for the connections of a room, of an endpoint, and but one: each one that is not NULL
static unsigned int server_test_broadcast (
	CerverHttp *http_cerver,
	const char *room, const CerverHttpEndpoint *endpoint, const CerverHttpWebSocket *except,
	const CerverHttpWebSocketOpcode type, const char *text
) {

	CerverHttpWebSocketTarget target = { room, endpoint, except };

	return cerver_http_web_socket_broadcast (http_cerver, &target, type, text, strlen (text));

}

// the limits of the rooms of a connection that is in blue, and the closes that it can not send:
// none of these branches had a test
static void server_test_rooms_limits (CerverHttp *http_cerver, CerverHttpWebSocket *web_socket) {

	// joining a room again changes nothing
	test_check_true (cerver_http_web_socket_in_room (web_socket, "blue"));
	test_check_unsigned_eq (cerver_http_web_socket_join (web_socket, "blue"), 0, NULL);
	test_check_unsigned_eq (server_test_count (http_cerver, "blue"), 1, NULL);

	test_check_false (cerver_http_web_socket_in_room (web_socket, "green"));
	test_check_unsigned_eq (cerver_http_web_socket_leave (web_socket, "green"), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_join (web_socket, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_join (NULL, "green"), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_leave (web_socket, NULL), 1, NULL);

	// the longest name of a room fits with its end, a longer one does not
	char name[CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE + 1];
	(void) memset (name, 'r', CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE);
	name[CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE] = '\0';
	test_check_unsigned_eq (cerver_http_web_socket_join (web_socket, name), 1, NULL);

	name[CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE - 1] = '\0';
	test_check_unsigned_eq (cerver_http_web_socket_join (web_socket, name), 0, NULL);
	test_check_unsigned_eq (server_test_count (http_cerver, name), 1, NULL);

	// it is in two rooms: a connection has no limit of them, it joins many more
	test_check_unsigned_eq (cerver_http_web_socket_get_rooms_count (web_socket), 2, NULL);

	for (unsigned int i = 2; i < SERVER_TEST_MANY_ROOMS; i++) {
		(void) snprintf (name, sizeof (name), "room-%u", i);
		test_check_unsigned_eq (cerver_http_web_socket_join (web_socket, name), 0, NULL);
	}

	test_check_unsigned_eq (cerver_http_web_socket_get_rooms_count (web_socket), SERVER_TEST_MANY_ROOMS, NULL);
	test_check_true (cerver_http_web_socket_in_room (web_socket, "room-2"));

	// a room that is left by its only connection is gone, and an empty name is of no room
	test_check_unsigned_eq (cerver_http_web_socket_leave (web_socket, "room-2"), 0, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_join (web_socket, ""), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_join (web_socket, "one-more"), 0, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_get_rooms_count (web_socket), SERVER_TEST_MANY_ROOMS, NULL);
	test_check_unsigned_eq (server_test_count (http_cerver, "one-more"), 1, NULL);
	test_check_unsigned_eq (server_test_count (http_cerver, "room-2"), 0, NULL);
	test_check_true (cerver_http_web_socket_in_room (web_socket, "blue"));

	// the codes that an endpoint does not send and a reason that does not fit: the connection stays open
	char reason[CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE + 2];
	(void) memset (reason, 'r', CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE + 1);
	reason[CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE + 1] = '\0';

	test_check_unsigned_eq (cerver_http_web_socket_close (web_socket, 999, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_NO_STATUS, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, reason), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, "\xC3"), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_close (NULL, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL), 1, NULL);
	test_check_int_eq (cerver_http_web_socket_get_state (web_socket), CERVER_HTTP_WEB_SOCKET_STATE_OPEN, NULL);

}

static void test_server_rooms (void) {

	ServerTest *server = server_test_start (0);
	CerverHttp *http_cerver = server->http_cerver;

	int fds[SERVER_TEST_ROOM_CLIENTS];
	RawReader readers[SERVER_TEST_ROOM_CLIENTS];
	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		fds[i] = raw_open (server->port, "/ws/echo", NULL);
		raw_reader_init (&readers[i], fds[i]);

		const char *join = (i < 3) ? "join:red" : "join:blue";
		raw_send_frame (fds[i], true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, join, strlen (join));
		server_test_expect_frame (&readers[i], CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "joined", 6);
	}

	test_check_unsigned_eq (server_test_count (http_cerver, NULL), 4, NULL);
	test_check_unsigned_eq (server_test_count (http_cerver, "red"), 3, NULL);
	test_check_unsigned_eq (server_test_count (http_cerver, "blue"), 1, NULL);
	test_check_unsigned_eq (server_test_count (http_cerver, "green"), 0, NULL);

	test_check_unsigned_eq (server_test_broadcast (http_cerver, "red", NULL, NULL, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "red"), 3, NULL);
	for (unsigned int i = 0; i < 3; i++) server_test_expect_frame (&readers[i], CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "red", 3);

	RawFrame frame;
	test_check_false (raw_read_frame (&readers[3], &frame, SERVER_TEST_PING_INTERVAL));

	raw_send_frame (fds[1], true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "leave:red", 9);
	server_test_expect_frame (&readers[1], CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "left", 4);
	test_check_unsigned_eq (server_test_count (http_cerver, "red"), 2, NULL);

	test_check_unsigned_eq (
		cerver_http_web_socket_broadcast (http_cerver, NULL, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, "all", 3), 4, NULL
	);
	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		server_test_expect_frame (&readers[i], CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, "all", 3);
	}

	// every connection is of the echo endpoint
	CerverHttpWebSocket *any = NULL;
	CerverHttpWebSocketTarget blue = { "blue", NULL, NULL };
	cerver_http_web_socket_for_each (http_cerver, &blue, server_test_take, &any);
	test_check_ptr (any);
	const CerverHttpEndpoint *endpoint = cerver_http_web_socket_get_endpoint (any);

	server_test_rooms_limits (http_cerver, any);

	test_check_unsigned_eq (server_test_broadcast (http_cerver, NULL, endpoint, NULL, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "echo"), 4, NULL);
	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		server_test_expect_frame (&readers[i], CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "echo", 4);
	}

	// the sender is left out
	CerverHttpWebSocket *sender = NULL;
	cerver_http_web_socket_for_each (http_cerver, &blue, server_test_take, &sender);
	test_check_unsigned_eq (server_test_broadcast (http_cerver, NULL, NULL, sender, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "others"), 3, NULL);
	cerver_http_web_socket_release (sender);
	for (unsigned int i = 0; i < 3; i++) server_test_expect_frame (&readers[i], CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "others", 6);

	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		raw_reader_end (&readers[i]);
		(void) close (fds[i]);
	}

	server_test_wait_closed (SERVER_TEST_ROOM_CLIENTS);
	test_check_unsigned_eq (server_test_count (http_cerver, NULL), 0, NULL);
	test_check_unsigned_eq (server_test_broadcast (http_cerver, NULL, endpoint, NULL, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "none"), 0, NULL);

	// a connection that ended left its rooms, and it joins no other one
	test_check_false (cerver_http_web_socket_in_room (any, "blue"));
	test_check_unsigned_eq (cerver_http_web_socket_join (any, "late"), 1, NULL);
	test_check_unsigned_eq (server_test_count (http_cerver, "late"), 0, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_close (any, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL), 1, NULL);
	cerver_http_web_socket_release (any);

	server_test_stop (server);

}

// the threads of the process
static unsigned int server_test_threads (void) {

	unsigned int threads = 0;

	DIR *tasks = opendir ("/proc/self/task");
	test_check_ptr (tasks);

	for (const struct dirent *entry = readdir (tasks); entry; entry = readdir (tasks)) {
		if (entry->d_name[0] != '.') threads += 1;
	}

	(void) closedir (tasks);

	return threads;

}

// a connection has no thread of its own: the event loops of its cerver run every one of them
static void test_server_threadless (void) {

	ServerTest *server = server_test_start (0);

	// the threads of the cerver exist after its first connection
	const int first = raw_open (server->port, "/ws/echo", NULL);
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	const unsigned int threads = server_test_threads ();

	int fds[SERVER_TEST_THREADLESS];
	for (unsigned int i = 0; i < SERVER_TEST_THREADLESS; i++) fds[i] = raw_open (server->port, "/ws/echo", NULL);

	test_check_unsigned_eq (
		test_wait_counter (&counters.opened, SERVER_TEST_THREADLESS + 1, TEST_WAIT_SECONDS),
		SERVER_TEST_THREADLESS + 1, NULL
	);

	// the threads of the process do not grow with the connections. A pool of the cerver can start one of its
	// threads with the first jobs of their handlers, and a thread of a cerver that ended before can leave between
	// the two counts: with a thread for each connection there would be as many more as connections
	test_check (
		server_test_threads () < (threads + SERVER_TEST_THREADLESS), "a connection has a thread of its own"
	);

	for (unsigned int i = 0; i < SERVER_TEST_THREADLESS; i++) (void) close (fds[i]);
	(void) close (first);

	server_test_wait_closed (SERVER_TEST_THREADLESS + 1);

	server_test_stop (server);

}

// the socket of an upgrade goes to its WebSocket only without operations of the backend. With one that the
// kernel still has (io_uring), the connection is closed after its 101, no WebSocket is told and the cerver
// goes on; a backend that has none of its own (epoll) drops the read and the WebSocket opens
static void test_server_upgrade_busy (void) {

	ServerTest *server = server_test_start (0);

	__atomic_store_n (&server_test_stops_busy, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_test_stops_pending, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_test_stop_busy, 1, __ATOMIC_SEQ_CST);

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	test_check_unsigned_eq (test_wait_counter (&server_test_stops_busy, 1, TEST_WAIT_SECONDS), 1, NULL);

	const unsigned int pending = __atomic_load_n (&server_test_stops_pending, __ATOMIC_SEQ_CST);

	if (test_events_backend () == CERVER_EVENTS_BACKEND_URING) {
		test_check_unsigned_eq (pending, 1, "the read that was asked was not an operation of the backend");
	}

	if (pending) {
		test_check (raw_wait_end (&reader, RAW_TIMEOUT), "the connection of the upgrade was not closed");
		test_check_unsigned_eq (__atomic_load_n (&counters.opened, __ATOMIC_SEQ_CST), 0, NULL);
	}

	else {
		test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);
	}

	raw_reader_end (&reader);
	(void) close (fd);

	const unsigned int opened = pending ? 0 : 1;
	if (opened) server_test_wait_closed (opened);

	// the next upgrade has its WebSocket
	const int next = raw_open (server->port, "/ws/echo", NULL);
	test_check_unsigned_eq (test_wait_counter (&counters.opened, opened + 1, TEST_WAIT_SECONDS), opened + 1, NULL);

	(void) close (next);
	server_test_wait_closed (opened + 1);

	server_test_stop (server);

}

// the control frames have a reserve of their own, that the pings of the application do not pass: the ones
// that it has no place for are not taken
static void test_server_control_reserve (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/pings", NULL);
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "ping", 4);
	test_check_unsigned_eq (test_wait_counter (&counters.messages, 1, TEST_WAIT_SECONDS), 1, NULL);

	test_check_unsigned_eq (__atomic_load_n (&counters.pings_taken, __ATOMIC_SEQ_CST), SERVER_TEST_PINGS_FIT, NULL);
	test_check (SERVER_TEST_PINGS_FIT < SERVER_TEST_PINGS, "every ping of the test fits in the reserve");

	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// the time that a peer has to answer a ping does not run while nothing of its connection is read: its pong
// waits in its socket while a handler of its pool works, and the connection goes on when it returns
static void test_server_held_pong (void) {

	server_test_hold_set (false);

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/held", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "hold", 4);
	test_check_unsigned_eq (test_wait_counter (&counters.holding, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the pings of the server are answered at once, for some times the time of a pong
	unsigned int pings = 0;
	const double until = test_wait_now () + ((double) (SERVER_TEST_HELD_TIMES * SERVER_TEST_PONG_TIMEOUT) / SERVER_TEST_MILLISECONDS);
	while (test_wait_now () < until) {
		RawFrame frame;
		if (raw_read_frame (&reader, &frame, (int) SERVER_TEST_PING_INTERVAL)) {
			if (frame.opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PING) {
				raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, frame.data, frame.size);

				pings += 1;
			}

			raw_frame_delete (&frame);
		}
	}

	test_check (pings >= 1, "the server sent no ping while the handler waited");
	test_check_unsigned_eq (__atomic_load_n (&counters.closed, __ATOMIC_SEQ_CST), 0, "the connection ended while its handler waited");
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_hold_set (true);

	test_check_unsigned_eq (test_wait_counter (&counters.messages, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the connection still works
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "after", 5);
	test_check_unsigned_eq (test_wait_counter (&counters.messages, 2, TEST_WAIT_SECONDS), 2, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// the next frame of a server that is not one of its pings, that are answered; false when none came
static bool server_test_late_read (RawReader *reader, const int fd, RawFrame *frame, const u8 opcode) {

	bool found = false;

	const double until = test_wait_now () + TEST_WAIT_SECONDS;
	while (!found && (test_wait_now () < until)) {
		if (raw_read_frame (reader, frame, (int) SERVER_TEST_PING_INTERVAL)) {
			if (frame->opcode == opcode) {
				found = true;
			}

			else {
				if (frame->opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PING) {
					raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, frame->data, frame->size);
				}

				raw_frame_delete (frame);
			}
		}
	}

	return found;

}

// another connection of the same loop holds it for longer than the time of a pong and of a close
static void server_test_late_stall (const int staller, const unsigned int times) {

	raw_send_frame (staller, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "stall", 5);
	test_check_unsigned_eq (test_wait_counter (&counters.holding, times, TEST_WAIT_SECONDS), times, NULL);

}

// a loop that fell behind comes back after the time that it gave a peer: the pong and the close that the peer
// sent in time are already in its socket, and the loop reads them before its timers expire. The connection
// does not end with a pong timeout, and its closing handshake ends with its code and without an error
static void test_server_late (void) {

	// one loop: the connection that holds it and the one that waits are of the same one
	server_test_loops = 1;
	ServerTest *server = server_test_start (0);
	server_test_loops = 0;

	const int staller = raw_open (server->port, "/ws/staller", NULL);
	const int fd = raw_open (server->port, "/ws/late", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	test_check_unsigned_eq (test_wait_counter (&counters.opened, 2, TEST_WAIT_SECONDS), 2, NULL);

	// the ping of the server: its loop is held before its pong is sent, that waits in the socket
	RawFrame ping;
	test_check (
		server_test_late_read (&reader, fd, &ping, CERVER_HTTP_WEB_SOCKET_OPCODE_PING), "the server sent no ping"
	);

	server_test_late_stall (staller, 1);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, ping.data, ping.size);
	raw_frame_delete (&ping);

	test_check_unsigned_eq (test_wait_counter (&counters.stalled, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the connection goes on: its echo answers
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "alive", 5);

	RawFrame echo;
	test_check (
		server_test_late_read (&reader, fd, &echo, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT),
		"the connection ended when its loop came back late with its pong in its socket"
	);
	raw_frame_delete (&echo);

	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.closed, __ATOMIC_SEQ_CST), 0, NULL);

	// the close of the server: its loop is held before the answer of the peer is sent
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "close", 5);

	RawFrame close_frame;
	test_check (
		server_test_late_read (&reader, fd, &close_frame, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE), "the server sent no close"
	);
	raw_frame_delete (&close_frame);

	server_test_late_stall (staller, 2);

	raw_send_close (fd, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);

	server_test_wait_closed (1);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	raw_reader_end (&reader);
	(void) close (fd);
	(void) close (staller);
	server_test_wait_closed (2);

	server_test_stop (server);

}

// the connections that keep a loop busy, the milliseconds of each one of their messages, the times that a test of a
// frame is repeated, what a slow client reads each time and its pause in microseconds, and the ticks of the loops
// that the end of a frame can be late: the one of its timer and one more
#define SERVER_TEST_FRAME_BUSY				32
#define SERVER_TEST_FRAME_BUSY_COST			2
#define SERVER_TEST_FRAME_ROUNDS			8
#define SERVER_TEST_FRAME_SLOW_SIZE			(1 << 15)
#define SERVER_TEST_FRAME_SLOW_PAUSE		(test_milliseconds (10) * 1000)
#define SERVER_TEST_FRAME_LATE				(2 * SERVER_TEST_SEND_TIMEOUT)
#define SERVER_TEST_FRAME_READ_SIZE			(1 << 16)
#define SERVER_TEST_FRAME_WAIT				(test_milliseconds (5000))

static int server_test_frame_busy_fds[SERVER_TEST_FRAME_BUSY];
static bool server_test_frame_busy_on = false;
static pthread_t server_test_frame_busy_id;

// each connection sends a message again as soon as its answer comes: its loop always has something ready
static void *server_test_frame_busy_thread (void *unused) {

	(void) unused;

	char bytes[SERVER_TEST_FRAME_SLOW_SIZE];

	for (unsigned int idx = 0; idx < SERVER_TEST_FRAME_BUSY; idx++) {
		raw_send_frame (server_test_frame_busy_fds[idx], true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "busy", 4);
	}

	while (__atomic_load_n (&server_test_frame_busy_on, __ATOMIC_SEQ_CST)) {
		struct pollfd waits[SERVER_TEST_FRAME_BUSY];
		for (unsigned int idx = 0; idx < SERVER_TEST_FRAME_BUSY; idx++) {
			waits[idx].fd = server_test_frame_busy_fds[idx];
			waits[idx].events = POLLIN;
			waits[idx].revents = 0;
		}

		if (poll (waits, SERVER_TEST_FRAME_BUSY, SERVER_TEST_FRAME_BUSY_COST) > 0) {
			for (unsigned int idx = 0; idx < SERVER_TEST_FRAME_BUSY; idx++) {
				if (
					(waits[idx].revents & POLLIN)
					&& (recv (server_test_frame_busy_fds[idx], bytes, sizeof (bytes), MSG_DONTWAIT) > 0)
				) {
					raw_send_frame (server_test_frame_busy_fds[idx], true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "busy", 4);
				}
			}
		}
	}

	return NULL;

}

static void server_test_frame_busy_start (const ServerTest *server) {

	__atomic_store_n (&server_test_busy_cost, SERVER_TEST_FRAME_BUSY_COST, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; idx < SERVER_TEST_FRAME_BUSY; idx++) {
		server_test_frame_busy_fds[idx] = raw_open (server->port, "/ws/busy", NULL);
	}

	__atomic_store_n (&server_test_frame_busy_on, true, __ATOMIC_SEQ_CST);
	test_check_int_eq (pthread_create (&server_test_frame_busy_id, NULL, server_test_frame_busy_thread, NULL), 0, NULL);

	// the loop is already in its turns
	(void) usleep (SERVER_TEST_SEND_TIMEOUT * 1000);

}

static void server_test_frame_busy_end (void) {

	__atomic_store_n (&server_test_frame_busy_on, false, __ATOMIC_SEQ_CST);
	test_check_int_eq (pthread_join (server_test_frame_busy_id, NULL), 0, NULL);

	for (unsigned int idx = 0; idx < SERVER_TEST_FRAME_BUSY; idx++) (void) close (server_test_frame_busy_fds[idx]);

	__atomic_store_n (&server_test_busy_cost, 0, __ATOMIC_SEQ_CST);

}

// a client with a small buffer asks for its frame
static int server_test_frame_ask (const ServerTest *server, const char *path, const char *command) {

	const int fd = raw_open (server->port, path, NULL);

	const int room = SERVER_TEST_FRAME_BUFFER;
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &room, sizeof (int)), 0, NULL);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, command, strlen (command));

	return fd;

}

// reads what comes of a frame, everything at once or some bytes with a pause after them, until its end, the end of
// its connection, or some seconds without anything
// returns the bytes
static size_t server_test_frame_read (const int fd, const size_t expected, const bool slow) {

	char *bytes = (char *) malloc (SERVER_TEST_FRAME_READ_SIZE);
	test_check_ptr (bytes);

	size_t total = 0;
	bool reading = true;
	while (reading && (total < expected)) {
		struct pollfd wait = { fd, POLLIN, 0 };
		if (poll (&wait, 1, SERVER_TEST_FRAME_WAIT) <= 0) reading = false;

		else {
			const ssize_t received = recv (fd, bytes, slow ? SERVER_TEST_FRAME_SLOW_SIZE : SERVER_TEST_FRAME_READ_SIZE, 0);

			if (received <= 0) reading = false;
			else total += (size_t) received;

			if (slow) (void) usleep (SERVER_TEST_FRAME_SLOW_PAUSE);
		}
	}

	free (bytes);

	return total;

}

// the milliseconds until the connection of a frame ends, that some seconds are waited for
static unsigned int server_test_frame_ended (const double start, const unsigned int closed) {

	test_check_unsigned_eq (
		test_wait_counter (&counters.closed, closed, TEST_WAIT_SECONDS * test_time_scale ()), closed,
		"the connection did not end"
	);

	return (unsigned int) ((test_wait_now () - start) * 1000);

}

// a frame of 2 + 8 bytes of header
#define SERVER_TEST_FRAME_HEADER			10

static ServerTest *server_test_frame_start (void) {

	// the thread of its loop reads them: they are there before it starts
	server_test_frame_bytes = (u8 *) calloc (1, SERVER_TEST_FRAME_LONG_SIZE);
	test_check_ptr (server_test_frame_bytes);

	// one loop: the connection of the frame and the ones that keep it busy are of the same one
	server_test_loops = 1;
	ServerTest *server = server_test_start (0);
	server_test_loops = 0;

	return server;

}

static void server_test_frame_stop (ServerTest *server) {

	server_test_stop (server);

	free (server_test_frame_bytes);
	server_test_frame_bytes = NULL;

}

// a handler that takes longer than the send timeout holds the loop of a frame that had just started: its peer read
// everything that came, so the frame goes on when the loop comes back and it is sent whole. The time of a frame
// is of its peer, what its loop works is not counted
static void test_server_frame_held (void) {

	ServerTest *server = server_test_frame_start ();

	for (unsigned int round = 0; round < SERVER_TEST_FRAME_ROUNDS; round++) {
		const int fd = server_test_frame_ask (server, "/ws/frame", "hold");

		test_check_unsigned_eq (
			server_test_frame_read (fd, SERVER_TEST_FRAME_SIZE + SERVER_TEST_FRAME_HEADER, false),
			SERVER_TEST_FRAME_SIZE + SERVER_TEST_FRAME_HEADER, "the frame of a peer that reads ended with its loop held"
		);

		test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

		(void) close (fd);
		server_test_wait_closed (round + 1);
	}

	server_test_frame_stop (server);

}

// the same with a loop that always has the messages of other connections: each turn of the loop takes its frame a
// little further, and it is sent whole, long after its send timeout
static void test_server_frame_turns (void) {

	ServerTest *server = server_test_frame_start ();

	server_test_frame_busy_start (server);

	const int fd = server_test_frame_ask (server, "/ws/frame", "send");

	test_check_unsigned_eq (
		server_test_frame_read (fd, SERVER_TEST_FRAME_SIZE + SERVER_TEST_FRAME_HEADER, false),
		SERVER_TEST_FRAME_SIZE + SERVER_TEST_FRAME_HEADER, "the frame of a peer that reads ended with its loop busy"
	);

	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_frame_busy_end ();

	(void) close (fd);
	server_test_wait_closed (1);

	server_test_frame_stop (server);

}

// a peer that does not read ends with the error of the send, also with its loop held: when the loop comes back the
// socket had taken what fits in it, so the frame gets its time once more, and then nothing left
static void test_server_frame_held_unread (void) {

	ServerTest *server = server_test_frame_start ();

	const double start = test_wait_now ();
	const int fd = server_test_frame_ask (server, "/ws/frame", "hold");

	const unsigned int ended = server_test_frame_ended (start, 1);

	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_SEND, NULL);
	test_check (ended >= (SERVER_TEST_FRAME_HOLD_TIMES * SERVER_TEST_SEND_TIMEOUT), "it ended before its loop came back");
	test_check (
		ended <= (((SERVER_TEST_FRAME_HOLD_TIMES + 1) * SERVER_TEST_SEND_TIMEOUT) + SERVER_TEST_FRAME_LATE),
		"it took more than one send timeout after its loop came back"
	);

	(void) close (fd);

	server_test_frame_stop (server);

}

// and with a loop that never stops working: what the loop works is not counted, so only what its socket takes
// keeps the frame, and it took nothing after the first time. It ends in two send timeouts and the turns of its loop
static void test_server_frame_turns_unread (void) {

	ServerTest *server = server_test_frame_start ();

	server_test_frame_busy_start (server);

	const double start = test_wait_now ();
	const int fd = server_test_frame_ask (server, "/ws/frame", "send");

	const unsigned int ended = server_test_frame_ended (start, 1);

	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_SEND, NULL);
	test_check (ended < SERVER_TEST_FRAME_WAIT, "a peer that does not read kept its frame while its loop worked");

	server_test_frame_busy_end ();

	(void) close (fd);

	server_test_frame_stop (server);

}

// with a loop that is on time nothing changes: a peer that does not read ends after its send timeout, and one that
// reads slowly and never stops too, at most one tick later than before
static void test_server_frame_on_time (void) {

	ServerTest *server = server_test_frame_start ();

	double start = test_wait_now ();
	int fd = server_test_frame_ask (server, "/ws/frame-long", "send");

	unsigned int ended = server_test_frame_ended (start, 1);

	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_SEND, NULL);
	test_check (ended >= SERVER_TEST_FRAME_LONG_TIMEOUT, "a peer that does not read ended before its send timeout");
	test_check (
		ended <= (SERVER_TEST_FRAME_LONG_TIMEOUT + SERVER_TEST_FRAME_LATE), "a peer that does not read ended late"
	);

	(void) close (fd);

	// the slow one takes longer than the send timeout for its frame
	start = test_wait_now ();
	fd = server_test_frame_ask (server, "/ws/frame-long", "long");

	test_check (
		server_test_frame_read (fd, SERVER_TEST_FRAME_LONG_SIZE + SERVER_TEST_FRAME_HEADER, true)
			< (SERVER_TEST_FRAME_LONG_SIZE + SERVER_TEST_FRAME_HEADER),
		"a slow peer got its whole frame with its loop on time"
	);

	ended = server_test_frame_ended (start, 2);

	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 2, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_SEND, NULL);
	test_check (ended >= SERVER_TEST_FRAME_LONG_TIMEOUT, "a slow peer ended before its send timeout");
	test_check (ended <= (SERVER_TEST_FRAME_LONG_TIMEOUT + SERVER_TEST_FRAME_LATE), "a slow peer ended late");

	(void) close (fd);

	server_test_frame_stop (server);

}

// a client sends messages and what ends its connection in one write, so they come in the same read
static void server_test_pooled_send (
	const int fd,
	const char *const *messages, const unsigned int n_messages, const u8 *last, const size_t last_size
) {

	u8 bytes[SERVER_TEST_POOLED_LAST_SIZE];
	size_t size = 0;
	for (unsigned int index = 0; index < n_messages; index++) {
		size += raw_frame (
			bytes + size, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, messages[index], strlen (messages[index]), true
		);
	}

	(void) memcpy (bytes + size, last, last_size);

	raw_send (fd, bytes, size + last_size);

}

static int server_test_pooled_last (
	const ServerTest *server, RawReader *reader, const char *path,
	const char *const *messages, const unsigned int n_messages, const u8 *last, const size_t last_size
) {

	const int fd = raw_open (server->port, path, NULL);
	raw_reader_init (reader, fd);

	server_test_pooled_send (fd, messages, n_messages, last, last_size);

	return fd;

}

static void server_test_pooled_ended (RawReader *reader, const int fd, const unsigned int closed) {

	raw_reader_end (reader);
	(void) close (fd);

	server_test_wait_closed (closed);

}

// the messages that came before the close of a client are answered before it is, also when their handlers run in
// a pool: the close frame waits for what they send, and not more than the time of a closing handshake
static void test_server_pooled_close (void) {

	ServerTest *server = server_test_start (0);

	static const char *const messages[] = { "wait", "one", "two" };
	static const char *const leaving[] = { "wait", "leave" };
	static const char *const holding[] = { "hold" };

	const u8 normal[] = { 0x03, 0xE8 };
	u8 last[SERVER_TEST_POOLED_LAST_SIZE];
	const size_t last_size = raw_frame (
		last, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, normal, sizeof (normal), true
	);

	RawReader reader;

	const double start = test_wait_now ();

	// a client that ends its side behind its close still reads the answers
	int fd = server_test_pooled_last (server, &reader, "/ws/pooled", messages, 3, last, last_size);
	(void) shutdown (fd, SHUT_WR);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "waited", 6);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "one", 3);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "two", 3);
	server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
	server_test_pooled_ended (&reader, fd, 1);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);

	// a handler that closes answers with its own code
	fd = server_test_pooled_last (server, &reader, "/ws/pooled", leaving, 2, last, last_size);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "waited", 6);
	server_test_expect_close (&reader, SERVER_TEST_POOLED_CODE);
	server_test_pooled_ended (&reader, fd, 2);

	// none of them waited for the time of the closing handshake
	test_check_true ((test_wait_now () - start) < SERVER_TEST_POOLED_CLOSE_LATE);

	// a handler that takes longer than the closing handshake does not hold it
	fd = server_test_pooled_last (server, &reader, "/ws/brief", holding, 1, last, last_size);
	server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
	server_test_pooled_ended (&reader, fd, 3);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	// and the same for a client that breaks the protocol
	const size_t broken_size = raw_frame (
		last, true, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "bad", 3, true
	);
	fd = server_test_pooled_last (server, &reader, "/ws/pooled", messages, 2, last, broken_size);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "waited", 6);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "one", 3);

	RawFrame frame;
	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the close frame did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_PROTOCOL_ERROR, NULL);
	raw_frame_delete (&frame);

	server_test_pooled_ended (&reader, fd, 4);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 1, NULL);

	server_test_stop (server);

}

// the close of a client whose messages have no thread leaves at the end of the closing handshake, and nothing
// follows it
static void test_server_pooled_close_full (void) {

	ServerTest *server = server_test_start (0);

	RawReader reader;
	const int fd = raw_open (server->port, "/ws/brief", NULL);
	raw_reader_init (&reader, fd);

	int fds[SERVER_TEST_POOL_THREADS];
	RawReader readers[SERVER_TEST_POOL_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_POOL_THREADS; index++) {
		fds[index] = raw_open (server->port, "/ws/pooled", NULL);
		raw_reader_init (&readers[index], fds[index]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&counters.opened, SERVER_TEST_POOL_THREADS + 1, TEST_WAIT_SECONDS),
		SERVER_TEST_POOL_THREADS + 1, NULL
	);

	for (unsigned int index = 0; index < SERVER_TEST_POOL_THREADS; index++) {
		raw_send_frame (fds[index], true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "hold", 4);
	}

	test_check_unsigned_eq (
		test_wait_counter (&counters.waits, SERVER_TEST_POOL_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_POOL_THREADS, NULL
	);

	static const char *const messages[] = { "one" };

	const u8 normal[] = { 0x03, 0xE8 };
	u8 last[SERVER_TEST_POOLED_LAST_SIZE];
	const size_t last_size = raw_frame (
		last, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, normal, sizeof (normal), true
	);

	server_test_pooled_send (fd, messages, 1, last, last_size);
	server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
	server_test_pooled_ended (&reader, fd, 1);

	for (unsigned int index = 0; index < SERVER_TEST_POOL_THREADS; index++) {
		server_test_expect_frame (&readers[index], CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "waited", 6);
		raw_send_close (fds[index], CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
		server_test_expect_close (&readers[index], CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
		server_test_pooled_ended (&readers[index], fds[index], index + 2);
	}

	server_test_stop (server);

}

// messages and a close that arrive with the request of the handshake are answered in their order, with the handlers in
// the pool or in the loop
static void test_server_close_early (void) {

	static const char *const paths[] = { "/ws/pooled", "/ws/echo" };

	ServerTest *server = server_test_start (0);

	for (unsigned int index = 0; index < (sizeof (paths) / sizeof (paths[0])); index++) {
		char request[RAW_RESPONSE_SIZE];
		size_t size = (size_t) snprintf (request, sizeof (request), RAW_UPGRADE_FORMAT, paths[index], "");

		const u8 normal[] = { 0x03, 0xE8 };
		u8 *frames = (u8 *) request;
		size += raw_frame (frames + size, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "one", 3, true);
		size += raw_frame (frames + size, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "two", 3, true);
		size += raw_frame (frames + size, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, normal, sizeof (normal), true);

		const int fd = raw_connect (server->port);
		const double start = test_wait_now ();

		char response[RAW_RESPONSE_SIZE];
		test_check_int_eq (raw_request (fd, request, size, response), 101, NULL);

		RawReader reader;
		raw_reader_init (&reader, fd);
		server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "one", 3);
		server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "two", 3);
		server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
		server_test_pooled_ended (&reader, fd, index + 1);

		test_check_true ((test_wait_now () - start) < SERVER_TEST_POOLED_CLOSE_LATE);
	}

	server_test_stop (server);

}

// the handlers of a connection run in the pool of its endpoint: its messages keep their order through it, one
// of them can wait without holding the event loop, and its close is told like any other
static void test_server_pooled (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/pooled", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the messages of many reads are answered in the order that they came: one job at a time has the connection
	for (unsigned int i = 0; i < SERVER_TEST_POOLED_MESSAGES; i++) {
		char text[SERVER_TEST_POOLED_TEXT_SIZE];
		const int length = snprintf (text, SERVER_TEST_POOLED_TEXT_SIZE, "m-%u", i);
		raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, text, (size_t) length);
	}

	for (unsigned int i = 0; i < SERVER_TEST_POOLED_MESSAGES; i++) {
		char text[SERVER_TEST_POOLED_TEXT_SIZE];
		const int length = snprintf (text, SERVER_TEST_POOLED_TEXT_SIZE, "m-%u", i);
		server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, text, (size_t) length);
	}

	// a handler that waits in the pool does not hold the connections that the event loops run
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "wait", 4);

	const int other = raw_open (server->port, "/ws/echo", NULL);
	RawReader other_reader;
	raw_reader_init (&other_reader, other);
	raw_send_frame (other, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "alive", 5);
	server_test_expect_frame (&other_reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "alive", 5);

	// what came while the handler waited is answered after it, in its order
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "after", 5);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "waited", 6);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "after", 5);

	raw_send_close (fd, 1000, NULL);
	server_test_expect_close (&reader, 1000);
	server_test_wait_closed (1);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), 1000, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	raw_reader_end (&reader);
	raw_reader_end (&other_reader);
	(void) close (fd);
	(void) close (other);
	server_test_wait_closed (2);

	server_test_stop (server);

}

// reads the binary messages of a queue that was filled; the ping that went before the data is among them
static void server_test_queue_read (RawReader *reader, const unsigned int messages) {

	unsigned int data = 0;
	unsigned int pings = 0;

	while (data < messages) {
		RawFrame frame;
		test_check (raw_read_frame (reader, &frame, RAW_TIMEOUT), "a message of the queue did not arrive");

		if (frame.opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PING) {
			test_check ((frame.size == 4) && !memcmp (frame.data, "full", 4), "the ping is wrong");
			pings += 1;
		}

		else {
			test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
			test_check_unsigned_eq (frame.size, SERVER_TEST_QUEUE_MESSAGE, NULL);
			test_check_true (frame.fin);
			test_check_int_eq (frame.data[0], SERVER_TEST_QUEUE_CHARACTER, NULL);
			test_check_int_eq (frame.data[SERVER_TEST_QUEUE_MESSAGE - 1], SERVER_TEST_QUEUE_CHARACTER, NULL);
			data += 1;
		}

		raw_frame_delete (&frame);
	}

	// it went before the data that waited: it arrived before the last message
	test_check_unsigned_eq (pings, 1, "the ping waited for the data of the queue");

}

// the queue of a connection: what a send returns as it fills, the size that waits, the ping that is not held,
// on_drain () once for each time that there was pressure and never without it, and a message bigger than it
static void test_server_queue (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/queue", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	// without pressure nothing is told: the queue empties many times
	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "echo", 4);
		server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "echo", 4);
	}

	test_check_unsigned_eq (__atomic_load_n (&counters.drains, __ATOMIC_SEQ_CST), 0, "on_drain () without pressure");

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "fill", 4);
	test_check_unsigned_eq (test_wait_counter (&counters.queue_rejected, 1, TEST_WAIT_SECONDS), 1, NULL);

	const unsigned int taken = __atomic_load_n (&counters.queue_taken, __ATOMIC_SEQ_CST);
	const unsigned int pressured = __atomic_load_n (&counters.queue_pressured, __ATOMIC_SEQ_CST);
	const unsigned int buffered = __atomic_load_n (&counters.queue_buffered, __ATOMIC_SEQ_CST);

	// the first messages are taken without pressure, the ones over half of the queue with it, and the queue
	// never has more than its size
	test_check (taken >= 1, "no message was taken without pressure");
	test_check (pressured >= 1, "no message was taken with pressure");
	test_check (buffered > (SERVER_TEST_QUEUE_SIZE / 2), "the queue rejected a message under its pressure");
	test_check (buffered <= SERVER_TEST_QUEUE_SIZE, "the queue has more than its size");
	test_check_unsigned_eq (__atomic_load_n (&counters.queue_pings, __ATOMIC_SEQ_CST), 1, "the ping was held by the queue");

	server_test_queue_read (&reader, taken + pressured);

	// the data left: one on_drain (), with a queue without data
	test_check_unsigned_eq (test_wait_counter (&counters.drains, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.drains_with_data, __ATOMIC_SEQ_CST), 0, NULL);

	// the next echoes meet no pressure: nothing more is told
	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "echo", 4);
		server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "echo", 4);
	}

	test_check_unsigned_eq (__atomic_load_n (&counters.drains, __ATOMIC_SEQ_CST), 1, "on_drain () more than once");

	// a second time that the queue fills is told once more
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "fill", 4);
	test_check_unsigned_eq (test_wait_counter (&counters.queue_rejected, 2, TEST_WAIT_SECONDS), 2, NULL);

	const unsigned int again = __atomic_load_n (&counters.queue_taken, __ATOMIC_SEQ_CST)
		+ __atomic_load_n (&counters.queue_pressured, __ATOMIC_SEQ_CST) - taken - pressured;

	server_test_queue_read (&reader, again);
	test_check_unsigned_eq (test_wait_counter (&counters.drains, 2, TEST_WAIT_SECONDS), 2, NULL);

	// a message that is bigger than the whole queue is taken when the queue has no data
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "big", 3);

	RawFrame frame;
	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the big message did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
	test_check_unsigned_eq (frame.size, SERVER_TEST_QUEUE_BIG, NULL);
	raw_frame_delete (&frame);

	test_check_unsigned_eq (__atomic_load_n (&counters.queue_big, __ATOMIC_SEQ_CST), 1, NULL);

	CerverHttpWebSocketStats stats;
	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (server->http_cerver, &stats), 0, NULL);
	test_check_unsigned_eq (stats.n_overflows, 2, NULL);
	test_check_unsigned_eq (stats.n_slow, 0, NULL);

	raw_send_close (fd, 1000, NULL);
	server_test_expect_close (&reader, 1000);
	server_test_wait_closed (1);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	raw_reader_end (&reader);
	(void) close (fd);

	server_test_stop (server);

}

static void server_test_expect_size (RawReader *reader, const u8 opcode, const size_t size) {

	RawFrame frame;
	test_check (raw_read_frame (reader, &frame, RAW_TIMEOUT), "a frame did not arrive");
	test_check_int_eq (frame.opcode, opcode, NULL);
	test_check_unsigned_eq (frame.size, size, NULL);
	raw_frame_delete (&frame);

}

// the frames that a small message joins and the ones that it does not: all of them get there in their order, and
// the queue ends without data
static void test_server_queue_join (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/join", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "sending", 7);

	for (unsigned int index = 0; index < 3; index++) {
		server_test_expect_size (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, SERVER_TEST_JOIN_SMALL);
	}

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "join", 4);

	server_test_expect_size (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, SERVER_TEST_JOIN_SMALL);
	server_test_expect_size (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, 4);
	server_test_expect_size (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, SERVER_TEST_JOIN_SMALL);
	server_test_expect_size (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, SERVER_TEST_JOIN_SMALL);
	server_test_expect_size (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, SERVER_TEST_JOIN_LARGE);
	server_test_expect_size (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, SERVER_TEST_JOIN_SMALL);

	test_check_unsigned_eq (test_wait_counter (&counters.drains, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.drains_with_data, __ATOMIC_SEQ_CST), 0, NULL);

	CerverHttpWebSocket *web_socket = NULL;
	cerver_http_web_socket_for_each (server->http_cerver, NULL, server_test_take, &web_socket);
	test_check_ptr (web_socket);

	(void) pthread_mutex_lock (&web_socket->output.mutex);
	test_check_unsigned_eq (web_socket->output.size, 0, NULL);
	test_check_unsigned_eq (web_socket->output.control_size, 0, NULL);
	(void) pthread_mutex_unlock (&web_socket->output.mutex);

	cerver_http_web_socket_release (web_socket);

	raw_send_close (fd, 1000, NULL);
	server_test_expect_close (&reader, 1000);
	server_test_wait_closed (1);

	raw_reader_end (&reader);
	(void) close (fd);

	server_test_stop (server);

}

// sends small messages, with the thread and the number of each one: what the queue rejects is sent again
static void *server_test_small_sender (void *sender_ptr) {

	const ServerTestSender *sender = (const ServerTestSender *) sender_ptr;

	const struct timespec interval = { 0, 100000L };

	for (u32 i = 0; i < SERVER_TEST_SMALL_MESSAGES; i++) {
		u8 message[SERVER_TEST_SMALL_SIZE] = { (u8) sender->id };
		(void) memcpy (message + 1, &i, sizeof (u32));

		CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_REJECTED;
		while (result == CERVER_HTTP_WEB_SOCKET_SEND_REJECTED) {
			result = cerver_http_web_socket_send_binary (sender->web_socket, message, SERVER_TEST_SMALL_SIZE);
			if (result == CERVER_HTTP_WEB_SOCKET_SEND_REJECTED) (void) nanosleep (&interval, NULL);
		}

		test_check_true (cerver_http_web_socket_send_result_taken (result));
	}

	return NULL;

}

// the memory of all of the frames that wait in the queue of a connection, with their bytes at that same moment
static size_t server_test_queue_memory (CerverHttpWebSocket *web_socket, size_t *buffered) {

	size_t memory = 0;

	(void) pthread_mutex_lock (&web_socket->output.mutex);

	*buffered = web_socket->output.size;

	const CerverHttpWebSocketOutputFrame *frame = web_socket->output.first;
	for (; frame; frame = frame->next) memory += frame->capacity;

	(void) pthread_mutex_unlock (&web_socket->output.mutex);

	return memory;

}

static CerverHttpWebSocketStats server_test_stats (const ServerTest *server) {

	CerverHttpWebSocketStats stats;
	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (server->http_cerver, &stats), 0, NULL);

	return stats;

}

// many small messages of some threads fill a queue: its memory is not many times its size, and each one gets there
// whole, in the order of its thread, and is counted
static void test_server_queue_small (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/queue", NULL);
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	CerverHttpWebSocket *web_socket = NULL;
	cerver_http_web_socket_for_each (server->http_cerver, NULL, server_test_take, &web_socket);
	test_check_ptr (web_socket);
	server_test_socket_buffer (web_socket, SO_SNDBUF, SERVER_TEST_QUEUE_SIZE);

	pthread_t threads[SERVER_TEST_SMALL_SENDERS];
	ServerTestSender senders[SERVER_TEST_SMALL_SENDERS];
	for (unsigned int i = 0; i < SERVER_TEST_SMALL_SENDERS; i++) {
		senders[i].web_socket = web_socket;
		senders[i].id = i;
		test_check_int_eq (pthread_create (&threads[i], NULL, server_test_small_sender, &senders[i]), 0, NULL);
	}

	// its client does not read until the queue is full: one that was full can be empty a moment after, while its
	// socket still takes bytes
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	size_t buffered = 0;
	size_t memory = server_test_queue_memory (web_socket, &buffered);
	while (
		(!server_test_stats (server).n_overflows || (buffered <= (SERVER_TEST_QUEUE_SIZE / 2)))
		&& (test_wait_now () < deadline)
	) {
		(void) usleep (1000);

		memory = server_test_queue_memory (web_socket, &buffered);
	}

	(void) printf ("\t\t%zu bytes wait in %zu of memory\n", buffered, memory);
	test_check (buffered > (SERVER_TEST_QUEUE_SIZE / 2), "the queue was not filled");
	test_check (memory <= (SERVER_TEST_SMALL_MEMORY * SERVER_TEST_QUEUE_SIZE), "the memory is many times the queue");

	// it goes between them, and breaks none
	test_check_unsigned_eq (cerver_http_web_socket_ping (web_socket, "full", 4), 0, NULL);

	RawReader reader;
	raw_reader_init (&reader, fd);

	u32 next[SERVER_TEST_SMALL_SENDERS] = { 0 };
	unsigned int data = 0, pings = 0;
	while (data < (SERVER_TEST_SMALL_SENDERS * SERVER_TEST_SMALL_MESSAGES)) {
		RawFrame frame;
		test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "a message did not arrive");

		if (frame.opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PING) {
			pings += 1;
		}

		else {
			test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
			test_check_unsigned_eq (frame.size, SERVER_TEST_SMALL_SIZE, NULL);
			test_check (frame.data[0] < SERVER_TEST_SMALL_SENDERS, "the message is broken");

			u32 number = 0;
			(void) memcpy (&number, frame.data + 1, sizeof (u32));
			test_check_unsigned_eq (number, next[frame.data[0]], NULL);
			next[frame.data[0]] += 1;

			data += 1;
		}

		raw_frame_delete (&frame);
	}

	test_check_unsigned_eq (pings, 1, NULL);

	for (unsigned int i = 0; i < SERVER_TEST_SMALL_SENDERS; i++) {
		test_check_int_eq (pthread_join (threads[i], NULL), 0, NULL);
	}

	// the last ones are counted when the backend tells that they were sent
	const double counted = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while ((server_test_stats (server).n_messages_sent < data) && (test_wait_now () < counted)) (void) usleep (1000);

	test_check_unsigned_eq (server_test_stats (server).n_messages_sent, data, NULL);
	test_check_unsigned_eq (server_test_stats (server).n_bytes_sent, (u64) data * SERVER_TEST_SMALL_SIZE, NULL);

	cerver_http_web_socket_release (web_socket);

	raw_send_close (fd, 1000, NULL);
	server_test_expect_close (&reader, 1000);
	server_test_wait_closed (1);

	raw_reader_end (&reader);
	(void) close (fd);

	server_test_stop (server);

}

// the queue of an endpoint that closes instead: the message that does not fit closes its connection with 1008,
// and the data that waited does not hold that close
static void test_server_queue_close (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/strict", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "fill", 4);
	test_check_unsigned_eq (test_wait_counter (&counters.queue_rejected, 1, TEST_WAIT_SECONDS), 1, NULL);

	const unsigned int taken = __atomic_load_n (&counters.queue_taken, __ATOMIC_SEQ_CST)
		+ __atomic_load_n (&counters.queue_pressured, __ATOMIC_SEQ_CST);

	// the close arrives before all the data that the queue took: what had not started was dropped
	unsigned int data = 0;
	bool closed = false;
	while (!closed) {
		RawFrame frame;
		test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the close of the queue did not arrive");

		if (frame.opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE) {
			test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_POLICY_VIOLATION, NULL);
			closed = true;
		}

		else if (frame.opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY) {
			data += 1;
		}

		raw_frame_delete (&frame);
	}

	test_check (data < taken, "the close waited for all the data of the queue");

	raw_send_close (fd, CERVER_HTTP_WEB_SOCKET_CLOSE_POLICY_VIOLATION, NULL);
	test_check (raw_wait_end (&reader, RAW_TIMEOUT), "the server did not end the connection");
	server_test_wait_closed (1);
	test_check_unsigned_eq (
		__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_POLICY_VIOLATION, NULL
	);
	test_check_unsigned_eq (__atomic_load_n (&counters.drains, __ATOMIC_SEQ_CST), 0, NULL);

	raw_reader_end (&reader);
	(void) close (fd);

	server_test_stop (server);

}

// a queue that closes when a message does not fit: the messages that share the buffer that the backend has get there
// whole, and then the close
static void test_server_queue_close_shared (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/strict", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "shared", 6);

	for (u32 number = 1; number <= SERVER_TEST_SHARED_MESSAGES; number++) {
		RawFrame frame;
		test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "a message did not arrive");
		test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
		test_check_unsigned_eq (frame.size, SERVER_TEST_SHARED_SIZE, NULL);
		test_check_int_eq (memcmp (frame.data, &number, sizeof (u32)), 0, NULL);
		raw_frame_delete (&frame);
	}

	server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_POLICY_VIOLATION);
	raw_send_close (fd, CERVER_HTTP_WEB_SOCKET_CLOSE_POLICY_VIOLATION, NULL);
	server_test_wait_closed (1);

	raw_reader_end (&reader);
	(void) close (fd);

	server_test_stop (server);

}

// the overflow comes from the handler of another connection of the same loop, out of the methods of the source of
// the one that is closed. Its client never reads nor answers: it ends with its close timeout, and the connection
// whose handler did it goes on
static void test_server_overflow_other (void) {

	// one loop: the handler of one connection runs in the loop of the other one
	server_test_loops = 1;
	ServerTest *server = server_test_start (0);
	server_test_loops = 0;

	const int silent = raw_open (server->port, "/ws/strict", NULL);
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	const int fd = raw_open (server->port, "/ws/spread", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 2, TEST_WAIT_SECONDS), 2, NULL);

	const double start = test_wait_now ();
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "spread", 6);

	test_check_unsigned_eq (test_wait_counter (&counters.spreads, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.spread_taken, __ATOMIC_SEQ_CST), 1, NULL);

	server_test_wait_closed (1);
	test_check (
		(test_wait_now () - start) < (((double) SERVER_TEST_CLOSE_TIMEOUT / SERVER_TEST_MILLISECONDS) + SERVER_TEST_OVERFLOW_MARGIN),
		"the connection whose queue overflowed did not end with its close timeout"
	);

	// the close of the server had no answer: its application is told 1006, the 1008 is in the frame
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_CLOSE_TIMEOUT, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 1, NULL);

	RawReader silent_reader;
	raw_reader_init (&silent_reader, silent);

	RawFrame frame;
	test_check (raw_read_frame (&silent_reader, &frame, RAW_TIMEOUT), "the message that the queue took did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
	test_check_unsigned_eq (frame.size, SERVER_TEST_QUEUE_BIG, NULL);
	raw_frame_delete (&frame);

	server_test_expect_close (&silent_reader, CERVER_HTTP_WEB_SOCKET_CLOSE_POLICY_VIOLATION);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "alive", 5);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "alive", 5);

	raw_reader_end (&silent_reader);
	raw_reader_end (&reader);
	(void) close (silent);
	(void) close (fd);
	server_test_wait_closed (2);

	server_test_stop (server);

}

// the next message of a burst: whole, and the one that follows the last one
static void server_test_burst_expect (RawReader *reader, const unsigned int number) {

	RawFrame frame;
	test_check (raw_read_frame (reader, &frame, RAW_TIMEOUT), "a message that was sent before the close did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
	test_check_unsigned_eq (frame.size, SERVER_TEST_BURST_SIZE, NULL);
	test_check_true (frame.fin);

	bool whole = true;
	for (size_t i = 0; whole && (i < frame.size); i++) whole = (frame.data[i] == (u8) number);
	test_check (whole, "a message is not the next one of the burst");

	raw_frame_delete (&frame);

}

// a close behind many messages, with a client that is alive and slow: the time of the closing handshake starts
// when the close leaves, not when it is queued, so the client gets every message and the close
static void test_server_close_after_data (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/burst", NULL);

	const int size = SERVER_TEST_BURST_BUFFER;
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int)), 0, NULL);

	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "burst", 5);
	test_check_unsigned_eq (
		test_wait_counter (&counters.burst_taken, SERVER_TEST_BURST_MESSAGES, TEST_WAIT_SECONDS), SERVER_TEST_BURST_MESSAGES, NULL
	);

	// longer than the close timeout without a read
	const unsigned int slow = SERVER_TEST_BURST_TIMES * SERVER_TEST_PONG_TIMEOUT;
	const struct timespec wait = {
		slow / (unsigned int) SERVER_TEST_MILLISECONDS,
		(long) (slow % (unsigned int) SERVER_TEST_MILLISECONDS) * SERVER_TEST_NANOSECONDS_PER_MILLISECOND
	};

	(void) nanosleep (&wait, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.closed, __ATOMIC_SEQ_CST), 0, "the close did not wait for the messages");

	for (unsigned int i = 0; i < SERVER_TEST_BURST_MESSAGES; i++) server_test_burst_expect (&reader, i);

	RawFrame frame;
	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the close did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	raw_frame_delete (&frame);

	raw_send_close (fd, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	test_check (raw_wait_end (&reader, RAW_TIMEOUT), "the server did not end the connection");

	server_test_wait_closed (1);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	raw_reader_end (&reader);
	(void) close (fd);

	server_test_stop (server);

}

// a client that sends as fast as it can for a time, and never reads
typedef struct ServerTestFlooder {

	int fd;
	unsigned int done;

} ServerTestFlooder;

static void *server_test_flooder (void *flooder_ptr) {

	ServerTestFlooder *flooder = (ServerTestFlooder *) flooder_ptr;

	u8 *payload = (u8 *) calloc (1, SERVER_TEST_FLOOD_SIZE);
	u8 *frame = (u8 *) malloc (SERVER_TEST_FLOOD_SIZE + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE);
	test_check (payload && frame, "no memory for the flood");

	const size_t size = raw_frame (
		frame, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, payload, SERVER_TEST_FLOOD_SIZE, true
	);

	const double until = test_wait_now () + ((double) SERVER_TEST_FLOODER_TIME / SERVER_TEST_MILLISECONDS);
	while (test_wait_now () < until) raw_send (flooder->fd, frame, size);

	test_counter_add (&flooder->done);

	free (frame);
	free (payload);

	return NULL;

}

// a connection whose client never stops sending does not keep its loop: another one of the same loop is
// answered meanwhile (with epoll the reads that were always full had the loop until the client stopped)
static void test_server_flood (void) {

	// one loop: both connections are of the same one
	server_test_loops = 1;
	ServerTest *server = server_test_start (0);
	server_test_loops = 0;

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	ServerTestFlooder flooder = { raw_open (server->port, "/ws/flooded", NULL), 0 };
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 2, TEST_WAIT_SECONDS), 2, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_flooder, &flooder), 0, NULL);
	test_check (
		test_wait_counter (&counters.messages, SERVER_TEST_FLOODER_STARTED, TEST_WAIT_SECONDS) >= SERVER_TEST_FLOODER_STARTED,
		"the flood did not start"
	);

	const double start = test_wait_now ();
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "alive", 5);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "alive", 5);
	const double waited = test_wait_now () - start;

	test_check_unsigned_eq (__atomic_load_n (&flooder.done, __ATOMIC_SEQ_CST), 0, "the echo waited for the end of the flood");
	test_check (
		waited < ((double) SERVER_TEST_FLOODER_ECHO / SERVER_TEST_MILLISECONDS), "the flood of a connection held the other one"
	);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	raw_reader_end (&reader);
	(void) close (flooder.fd);
	(void) close (fd);
	server_test_wait_closed (2);

	server_test_stop (server);

}

static void server_test_count_each (CerverHttpWebSocket *web_socket, void *args) {

	(void) web_socket;

	*((unsigned int *) args) += 1;

}

static unsigned int server_test_each (CerverHttp *http_cerver, const CerverHttpWebSocketTarget *target) {

	unsigned int count = 0;
	cerver_http_web_socket_for_each (http_cerver, target, server_test_count_each, &count);

	return count;

}

// waits until the connections of a target that the application sees are the expected ones
static unsigned int server_test_wait_count (
	CerverHttp *http_cerver, const CerverHttpWebSocketTarget *target, const unsigned int expected
) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	unsigned int count = cerver_http_web_socket_count (http_cerver, target);
	while ((count != expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		count = cerver_http_web_socket_count (http_cerver, target);
	}

	return count;

}

// a connection whose on_open () has not returned is in no count, no walk and no broadcast: the application
// would use it before it prepared it
static void test_server_open_hidden (void) {

	server_test_hold_set (false);

	ServerTest *server = server_test_start (0);
	CerverHttp *http_cerver = server->http_cerver;

	const int fd = raw_open (server->port, "/ws/hidden", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	test_check_unsigned_eq (test_wait_counter (&counters.holding, 1, TEST_WAIT_SECONDS), 1, NULL);

	const CerverHttpWebSocketTarget target = { NULL, server_test_hidden, NULL };

	test_check_unsigned_eq (cerver_http_web_socket_count (http_cerver, &target), 0, "the count has a connection that is opening");
	test_check_unsigned_eq (cerver_http_web_socket_count (http_cerver, NULL), 0, NULL);
	test_check_unsigned_eq (server_test_each (http_cerver, &target), 0, "the walk has a connection that is opening");
	test_check_unsigned_eq (
		server_test_broadcast (http_cerver, NULL, server_test_hidden, NULL, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "hidden"), 0, NULL
	);
	test_check_unsigned_eq (__atomic_load_n (&counters.opened, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_hold_set (true);
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the loop shows it when the job of its on_open () comes back
	test_check_unsigned_eq (server_test_wait_count (http_cerver, &target, 1), 1, NULL);
	test_check_unsigned_eq (server_test_each (http_cerver, &target), 1, NULL);
	test_check_unsigned_eq (
		server_test_broadcast (http_cerver, NULL, server_test_hidden, NULL, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "seen"), 1, NULL
	);

	// the first message of the client is the one that was sent after its open
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "seen", 4);

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// an application that keeps a connection from its on_open () and releases it inside its on_close (): the loop
// still has its own reference, and the connection is released once, after its last method
static void test_server_release_in_close (void) {

	ServerTest *server = server_test_start (0);

	// with a closing handshake
	const int fd = raw_open (server->port, "/ws/kept", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_close (fd, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
	server_test_wait_closed (1);
	test_check_unsigned_eq (test_wait_counter (&counters.deleted, 1, TEST_WAIT_SECONDS), 1, NULL);

	raw_reader_end (&reader);
	(void) close (fd);

	// and with a client that leaves
	(void) close (raw_open (server->port, "/ws/kept", NULL));
	server_test_wait_closed (2);
	test_check_unsigned_eq (test_wait_counter (&counters.deleted, 2, TEST_WAIT_SECONDS), 2, NULL);

	server_test_stop (server);

}

// a client that never reads: the sends of its connection end with their deadline,
// and another connection is not affected
static void test_server_slow_reader (void) {

	ServerTest *server = server_test_start (0);

	const int slow = raw_connect (server->port);
	const int size = SERVER_TEST_SMALL_BUFFER;
	(void) setsockopt (slow, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (raw_upgrade (slow, "/ws/slow", NULL, response), 101, NULL);

	__atomic_store_n (&server_test_flooding, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_test_flood_sent, 0, __ATOMIC_SEQ_CST);

	raw_send_frame (slow, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "flood", 5);

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "alive", 5);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "alive", 5);

	test_check_unsigned_eq (test_wait_counter (&counters.floods, 1, TEST_WAIT_SECONDS), 1, NULL);
	server_test_wait_closed (1);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_SEND, NULL);
	CerverHttpWebSocketStats stats;
	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (server->http_cerver, &stats), 0, NULL);
	test_check (stats.n_slow >= 1, "the slow send was not counted");
	test_check (stats.n_overflows >= 1, "the message that the queue did not take was not counted");

	__atomic_store_n (&server_test_flooding, false, __ATOMIC_SEQ_CST);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "still", 5);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "still", 5);

	raw_reader_end (&reader);
	(void) close (fd);
	(void) close (slow);
	server_test_wait_closed (2);

	server_test_stop (server);

}

// the most connections of the cerver, the place of one that ends is taken again
static void test_server_limit (void) {

	ServerTest *server = server_test_start (2);

	const int first = raw_open (server->port, "/ws/echo", NULL);
	const int second = raw_open (server->port, "/ws/echo", NULL);
	test_check_unsigned_eq (server_test_status (server->port, "/ws/echo", NULL), 503, NULL);

	RawReader reader;
	raw_reader_init (&reader, first);
	raw_send_close (first, 1000, NULL);
	server_test_expect_close (&reader, 1000);
	server_test_wait_closed (1);
	raw_reader_end (&reader);
	(void) close (first);

	const int third = raw_open (server->port, "/ws/echo", NULL);

	(void) close (second);
	(void) close (third);
	server_test_wait_closed (3);

	// the connections left the registry before their on_close
	test_check_unsigned_eq (server_test_reserved (server), 0, NULL);

	CerverHttpWebSocketStats stats;
	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (server->http_cerver, &stats), 0, NULL);
	test_check_unsigned_eq (stats.n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTION_LIMIT], 1, NULL);

	server_test_stop (server);

}

typedef struct ServerTestStop {

	ServerTest *server;

} ServerTestStop;

// the teardown alone, the fds are checked after the clients close theirs
static void *server_test_stopper (void *stop_ptr) {

	ServerTest *server = ((ServerTestStop *) stop_ptr)->server;

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	return NULL;

}

// the teardown closes the connections with 1001, they answer and the cerver ends
static void test_server_shutdown (void) {

	ServerTest *server = server_test_start (0);

	int fds[SERVER_TEST_ROOM_CLIENTS];
	RawReader readers[SERVER_TEST_ROOM_CLIENTS];
	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		fds[i] = raw_open (server->port, "/ws/echo", NULL);
		raw_reader_init (&readers[i], fds[i]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&counters.opened, SERVER_TEST_ROOM_CLIENTS, TEST_WAIT_SECONDS), SERVER_TEST_ROOM_CLIENTS, NULL
	);

	// a connection that the application keeps after its cerver ended
	CerverHttpWebSocket *kept = NULL;
	cerver_http_web_socket_for_each (server->http_cerver, NULL, server_test_take_first, &kept);
	test_check_ptr (kept);

	ServerTestStop stop = { server };
	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, server_test_stopper, &stop), 0, NULL);

	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		RawFrame frame;
		test_check (raw_read_frame (&readers[i], &frame, RAW_TIMEOUT), "the going away did not arrive");
		test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL);
		raw_frame_delete (&frame);

		raw_send_close (fds[i], CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL);
		test_check (raw_wait_end (&readers[i], RAW_TIMEOUT), "the connection did not end");
	}

	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);

	// the sends of the connection that was kept only return their error:
	// the timeout of a send was read from the cerver, that was already released
	test_check_unsigned_eq (cerver_http_web_socket_send_text (kept, "late", 4), CERVER_HTTP_WEB_SOCKET_SEND_CLOSED, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_send_binary (kept, "late", 4), CERVER_HTTP_WEB_SOCKET_SEND_CLOSED, NULL);
	cerver_http_web_socket_release (kept);

	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		raw_reader_end (&readers[i]);
		(void) close (fds[i]);
	}

	test_check_unsigned_eq (__atomic_load_n (&counters.closed, __ATOMIC_SEQ_CST), SERVER_TEST_ROOM_CLIENTS, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL);

	test_check_unsigned_eq (raw_open_fds (), server->fds, NULL);
	free (server);

}

// the teardown of a cerver whose clients never read nor answer: every connection ends
// without the close of its peer (1006), and each client finds the 1001 and the end of its connection
static void server_test_silent_clients (
	const char *path, const unsigned int drain_timeout, const CerverHttpWebSocketError error
) {

	ServerTest *server = server_test_start (0);
	if (drain_timeout) cerver_set_drain_timeout (server->cerver, drain_timeout);

	int fds[SERVER_TEST_ROOM_CLIENTS];
	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		fds[i] = raw_open (server->port, path, NULL);
	}

	test_check_unsigned_eq (
		test_wait_counter (&counters.opened, SERVER_TEST_ROOM_CLIENTS, TEST_WAIT_SECONDS), SERVER_TEST_ROOM_CLIENTS, NULL
	);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	test_check_unsigned_eq (__atomic_load_n (&counters.closed, __ATOMIC_SEQ_CST), SERVER_TEST_ROOM_CLIENTS, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL);

	if (error != CERVER_HTTP_WEB_SOCKET_ERROR_NONE) {
		test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), SERVER_TEST_ROOM_CLIENTS, NULL);
		test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), error, NULL);
	}

	for (unsigned int i = 0; i < SERVER_TEST_ROOM_CLIENTS; i++) {
		RawReader reader;
		raw_reader_init (&reader, fds[i]);

		RawFrame frame;
		test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the going away did not arrive");
		test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
		test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL);
		raw_frame_delete (&frame);

		test_check (raw_wait_end (&reader, RAW_TIMEOUT), "the connection did not end");

		raw_reader_end (&reader);
		(void) close (fds[i]);
	}

	test_check_unsigned_eq (raw_open_fds (), server->fds, NULL);
	free (server);

}

// the teardown does not wait forever for the clients that do not answer its 1001:
// each connection ends after its close timeout, with its error, and the cerver ends;
// and the connections whose close timeout is longer than the drain of the cerver are cut when it ends
// only the teardown with clients that answer had a test
static void test_server_shutdown_silent (void) {

	server_test_silent_clients ("/ws/echo", 0, CERVER_HTTP_WEB_SOCKET_ERROR_CLOSE_TIMEOUT);

	server_test_silent_clients ("/ws/patient", SERVER_TEST_DRAIN_TIMEOUT, CERVER_HTTP_WEB_SOCKET_ERROR_NONE);

}

// a cerver with one event loop, so the connections of a test share it
static ServerTest *server_test_turn_start (void) {

	server_test_loops = 1;
	ServerTest *server = server_test_start (0);
	server_test_loops = 0;

	return server;

}

// the burst leaves in one write, with the close of the client behind it or without it
static void server_test_turn_send (
	const int fd, const unsigned int messages, CerverHttpWebSocketDeflate *deflate, const bool closes
) {

	u8 *burst = (u8 *) malloc (RAW_BUFFER_SIZE);
	test_check_ptr (burst);

	size_t size = server_test_turn_burst (burst, messages, deflate);
	if (closes) size += raw_frame (burst + size, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, "\x03\xE8", 2, true);
	test_check (size <= RAW_BUFFER_SIZE, "the burst does not fit in its buffer");

	raw_send (fd, burst, size);

	free (burst);

}

// every message of the burst was told, in its order and before on_close (), its ping in its place, and no turn
// of the loop told its handlers more events than it has
static void server_test_turn_told (const unsigned int messages) {

	test_check_unsigned_eq (__atomic_load_n (&counters.turn_next, __ATOMIC_SEQ_CST), messages, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.turn_disorder, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.turn_late, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.turn_ping, __ATOMIC_SEQ_CST), messages >> 1, NULL);

	const unsigned int most = __atomic_load_n (&counters.turn_most, __ATOMIC_SEQ_CST);
	test_check (most >= 1, "the handlers of the burst were never told");
	test_check (most <= SERVER_TEST_TURN_EVENTS, "a turn of the loop told its handlers more events than it has");

}

// the handlers of a connection that run in its event loop get the events of a read some at a time: the rest of
// the read waits for the next turn of the connection, after the other ones of the loop had theirs. Every
// message arrives, in its order, also the one whose fragments are of two turns; a ping keeps its place among
// them; and the close of the peer, that came with them, is answered after the last one
static void test_server_turn (void) {

	ServerTest *server = server_test_turn_start ();

	const int fd = raw_open (server->port, "/ws/turn", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	const int other = raw_open (server->port, "/ws/echo", NULL);
	RawReader other_reader;
	raw_reader_init (&other_reader, other);

	test_check_unsigned_eq (test_wait_counter (&counters.opened, 2, TEST_WAIT_SECONDS), 2, NULL);

	server_test_turn_send (fd, SERVER_TEST_TURN_MESSAGES, NULL, true);

	// the other connection of the loop has its turn among the ones of the burst
	raw_send_frame (other, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "turn", 4);
	server_test_expect_frame (&other_reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "turn", 4);

	// the pong of the ping of the burst, then the answer of its close, that comes after every message
	RawFrame pong;
	test_check (raw_read_frame (&reader, &pong, RAW_TIMEOUT), "the pong did not arrive");
	test_check_int_eq (pong.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, NULL);
	raw_frame_delete (&pong);

	server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
	test_check_unsigned_eq (test_wait_counter (&counters.closed, 1, TEST_WAIT_SECONDS), 1, NULL);

	server_test_turn_told (SERVER_TEST_TURN_MESSAGES);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	raw_reader_end (&reader);
	(void) close (fd);

	raw_reader_end (&other_reader);
	(void) close (other);
	server_test_wait_closed (2);

	server_test_stop (server);

}

// the connection of a handler that takes its time, with its burst sent
static int server_test_turn_paced (const ServerTest *server, RawReader *reader, const ServerTestTurnAct act) {

	const int fd = raw_open (server->port, "/ws/paced", NULL);
	raw_reader_init (reader, fd);

	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	__atomic_store_n (&counters.turn_act, (unsigned int) act, __ATOMIC_SEQ_CST);
	__atomic_store_n (&counters.turn_pause, SERVER_TEST_TURN_PAUSE, __ATOMIC_SEQ_CST);

	server_test_turn_send (fd, SERVER_TEST_TURN_PACED_MESSAGES, NULL, false);

	return fd;

}

// a handler closes its connection with messages of its read that wait for their turn: they were read before
// the close, so they are all told, in the turns that follow. The peer answers the close at once and its answer
// waits in the socket for longer than the time of a closing handshake, that does not run while the connection
// has not read: it ends with the code of the peer and without an error
static void test_server_turn_close (void) {

	ServerTest *server = server_test_turn_start ();

	RawReader reader;
	const int fd = server_test_turn_paced (server, &reader, SERVER_TEST_TURN_ACT_CLOSE);

	RawFrame frame;
	test_check (server_test_late_read (&reader, fd, &frame, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE), "the close did not arrive");
	test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	raw_frame_delete (&frame);

	test_check (
		__atomic_load_n (&counters.turn_next, __ATOMIC_SEQ_CST) < SERVER_TEST_TURN_PACED_MESSAGES,
		"the close did not leave before the messages that waited"
	);

	raw_send_close (fd, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);

	// the close frame is the last one of the server (RFC 6455, 5.5.1): no frame follows it
	RawFrame after;
	test_check_false (raw_read_frame (&reader, &after, (int) SERVER_TEST_TURN_WAIT));
	test_check (raw_wait_end (&reader, (int) SERVER_TEST_TURN_WAIT), "the server did not end the connection");

	test_check_unsigned_eq (test_wait_counter (&counters.closed, 1, TEST_WAIT_SECONDS), 1, NULL);

	server_test_turn_told (SERVER_TEST_TURN_PACED_MESSAGES);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	// every send of the handler after its close was refused as one to a closed connection
	test_check_unsigned_eq (__atomic_load_n (&counters.turn_sent, __ATOMIC_SEQ_CST), 0, "a message was taken after the close");
	test_check_unsigned_eq (
		__atomic_load_n (&counters.turn_refused, __ATOMIC_SEQ_CST),
		SERVER_TEST_TURN_PACED_MESSAGES - SERVER_TEST_TURN_ACT_AT - 1, NULL
	);

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// the ping of a connection leaves while messages of its read wait for their turn, and its peer answers at once:
// the pong waits in the socket, behind them, for longer than its time, that does not run while the connection
// has not read. It goes on without a pong timeout, and it closes as any other
static void test_server_turn_pong (void) {

	ServerTest *server = server_test_turn_start ();

	RawReader reader;
	const int fd = server_test_turn_paced (server, &reader, SERVER_TEST_TURN_ACT_NONE);

	// another connection of the same loop has its turn among the ones of the burst, long before its last one
	const int other = raw_open (server->port, "/ws/echo", NULL);
	RawReader other_reader;
	raw_reader_init (&other_reader, other);

	raw_send_frame (other, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "turn", 4);
	server_test_expect_frame (&other_reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "turn", 4);
	test_check (
		__atomic_load_n (&counters.turn_next, __ATOMIC_SEQ_CST) < SERVER_TEST_TURN_PACED_MESSAGES,
		"the other connection waited for every message of the burst"
	);

	// the pings of the server are answered while its handler has the burst
	unsigned int pings = 0;
	const double until = test_wait_now () + ((double) SERVER_TEST_TURN_WAIT / SERVER_TEST_MILLISECONDS);
	while (
		(__atomic_load_n (&counters.turn_next, __ATOMIC_SEQ_CST) < SERVER_TEST_TURN_PACED_MESSAGES)
		&& (test_wait_now () < until)
	) {
		RawFrame frame;
		if (raw_read_frame (&reader, &frame, (int) SERVER_TEST_TURN_PAUSE)) {
			if (frame.opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PING) {
				raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, frame.data, frame.size);

				pings += 1;
			}

			raw_frame_delete (&frame);
		}
	}

	test_check (pings >= 1, "no ping left while the messages waited");

	server_test_turn_told (SERVER_TEST_TURN_PACED_MESSAGES);
	test_check_unsigned_eq (__atomic_load_n (&counters.closed, __ATOMIC_SEQ_CST), 0, "the time of a pong ran with messages that waited");
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	raw_send_close (fd, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);

	RawFrame frame;
	test_check (server_test_late_read (&reader, fd, &frame, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE), "the close did not arrive");
	test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	raw_frame_delete (&frame);

	test_check (raw_wait_end (&reader, RAW_TIMEOUT), "the server did not end the connection");
	test_check_unsigned_eq (test_wait_counter (&counters.closed, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	raw_reader_end (&reader);
	(void) close (fd);

	raw_reader_end (&other_reader);
	(void) close (other);
	server_test_wait_closed (2);

	server_test_stop (server);

}

// the cerver stops with messages of the read of a connection that wait for their turn: its going away leaves,
// the messages that were read are all told before on_close (), and the answer of the peer, that waited behind
// them, ends the connection and the cerver
static void test_server_turn_drain (void) {

	ServerTest *server = server_test_turn_start ();

	RawReader reader;
	const int fd = server_test_turn_paced (server, &reader, SERVER_TEST_TURN_ACT_NONE);

	test_check (
		test_wait_counter (&counters.turn_next, SERVER_TEST_TURN_ACT_AT, TEST_WAIT_SECONDS) >= SERVER_TEST_TURN_ACT_AT,
		"the burst did not start"
	);

	ServerTestStop stop = { server };
	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, server_test_stopper, &stop), 0, NULL);

	RawFrame frame;
	test_check (server_test_late_read (&reader, fd, &frame, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE), "the going away did not arrive");
	test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL);
	raw_frame_delete (&frame);

	test_check (
		__atomic_load_n (&counters.turn_next, __ATOMIC_SEQ_CST) < SERVER_TEST_TURN_PACED_MESSAGES,
		"the going away did not leave before the messages that waited"
	);

	raw_send_close (fd, CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL);
	test_check (raw_wait_end (&reader, (int) SERVER_TEST_TURN_WAIT), "the connection did not end");

	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);

	test_check_unsigned_eq (__atomic_load_n (&counters.closed, __ATOMIC_SEQ_CST), 1, NULL);

	server_test_turn_told (SERVER_TEST_TURN_PACED_MESSAGES);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	raw_reader_end (&reader);
	(void) close (fd);

	test_check_unsigned_eq (raw_open_fds (), server->fds, NULL);

	free (server);

}

// compressed messages, all in one write and one of them fragmented where a turn ends: the context of the
// decompressor goes from a turn to the next, and every message arrives whole and in its order
static void test_server_turn_compressed (void) {

	if (!cerver_http_web_socket_deflate_available ()) return;

	ServerTest *server = server_test_turn_start ();

	const int fd = raw_connect (server->port);
	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (
		raw_upgrade (fd, "/ws/packed", "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n", response), 101, NULL
	);

	test_check (strstr (response, "Sec-WebSocket-Extensions: permessage-deflate\r\n") != NULL, "the extension was not accepted");

	CerverHttpWebSocketDeflateOptions options;
	cerver_http_web_socket_deflate_options_init (&options);
	options.enabled = true;

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *deflate = cerver_http_web_socket_deflate_create (
		CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters, &options
	);
	test_check_ptr (deflate);

	RawReader reader;
	raw_reader_init (&reader, fd);

	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	server_test_turn_send (fd, SERVER_TEST_TURN_MESSAGES, deflate, true);

	RawFrame pong;
	test_check (raw_read_frame (&reader, &pong, RAW_TIMEOUT), "the pong did not arrive");
	test_check_int_eq (pong.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, NULL);
	raw_frame_delete (&pong);

	server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
	test_check_unsigned_eq (test_wait_counter (&counters.closed, 1, TEST_WAIT_SECONDS), 1, NULL);

	server_test_turn_told (SERVER_TEST_TURN_MESSAGES);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	cerver_http_web_socket_deflate_delete (deflate);
	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// a peer that does not answer the close and sends messages instead: what was read before the close left is
// still told and holds the time of the closing handshake, but what is read after it does not. The connection
// ends with its close timeout, with most of what the peer sent then still waiting for a turn
#define SERVER_TEST_TURN_FLOOD_MESSAGES		4000
#define SERVER_TEST_TURN_FLOOD_TIMEOUTS		12

static void test_server_turn_flood (void) {

	ServerTest *server = server_test_turn_start ();

	RawReader reader;
	const int fd = server_test_turn_paced (server, &reader, SERVER_TEST_TURN_ACT_CLOSE);

	RawFrame frame;
	test_check (server_test_late_read (&reader, fd, &frame, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE), "the close did not arrive");
	raw_frame_delete (&frame);

	// no answer: thousands of messages, many times what the handler tells in the time of a close
	__atomic_store_n (&counters.turn_act, (unsigned int) SERVER_TEST_TURN_ACT_NONE, __ATOMIC_SEQ_CST);
	server_test_turn_send (fd, SERVER_TEST_TURN_FLOOD_MESSAGES, NULL, false);

	test_check_unsigned_eq (
		test_wait_counter (&counters.turn_next, SERVER_TEST_TURN_PACED_MESSAGES, TEST_WAIT_SECONDS) >= SERVER_TEST_TURN_PACED_MESSAGES,
		1, "the messages that were read before the close were not told"
	);

	const double start = test_wait_now ();
	test_check_unsigned_eq (test_wait_counter (&counters.closed, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check (
		(test_wait_now () - start) < ((double) (SERVER_TEST_TURN_FLOOD_TIMEOUTS * SERVER_TEST_PONG_TIMEOUT) / SERVER_TEST_MILLISECONDS),
		"the messages of the peer held the time of the closing handshake"
	);

	test_check (
		__atomic_load_n (&counters.turn_next, __ATOMIC_SEQ_CST) < (SERVER_TEST_TURN_PACED_MESSAGES + SERVER_TEST_TURN_FLOOD_MESSAGES),
		"the connection waited for every message of the peer"
	);

	test_check_unsigned_eq (__atomic_load_n (&counters.turn_late, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.turn_sent, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_error, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_ERROR_CLOSE_TIMEOUT, NULL);

	test_check (raw_wait_end (&reader, RAW_TIMEOUT), "the server did not end the connection");

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// the bytes of the messages of a case of pieces: 0 for an empty one. The big ones are many pieces of a
// decompressed frame, more than the events of a turn and than the bytes of a batch of a pool
#define SERVER_TEST_PIECES_BIG				(800 << 10)
#define SERVER_TEST_PIECES_MEDIUM			(48 << 10)
#define SERVER_TEST_PIECES_SMALL			2

// a connection of pieces gets the messages of the sizes, each one filled with its place, in one write. Every one
// must come whole before the client sends anything else: its close leaves after, and it is answered
static void server_test_pieces_case (
	const char *path, const unsigned int *sizes, const unsigned int count, const bool compressed
) {

	ServerTest *server = server_test_turn_start ();

	for (unsigned int i = 0; i < count; i++) __atomic_store_n (&server_test_pieces_sizes[i], sizes[i], __ATOMIC_SEQ_CST);

	const int fd = raw_connect (server->port);
	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (
		raw_upgrade (fd, path, "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n", response), 101, NULL
	);

	CerverHttpWebSocketDeflateOptions options;
	cerver_http_web_socket_deflate_options_init (&options);
	options.enabled = true;

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *deflate = cerver_http_web_socket_deflate_create (
		CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters, &options
	);
	test_check_ptr (deflate);

	RawReader reader;
	raw_reader_init (&reader, fd);

	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	u8 *message = (u8 *) malloc (SERVER_TEST_PIECES_BIG);
	u8 *burst = (u8 *) malloc (RAW_BUFFER_SIZE);
	test_check (message && burst, "no memory for the messages");

	size_t size = 0;
	for (unsigned int i = 0; i < count; i++) {
		(void) memset (message, (int) i, sizes[i]);

		const u8 *payload = message;
		size_t payload_size = sizes[i];
		if (compressed) {
			test_check_unsigned_eq (
				cerver_http_web_socket_deflate_compress (deflate, message, sizes[i], true, &payload, &payload_size), 0, NULL
			);
		}

		test_check (
			(size + payload_size + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE) < (RAW_BUFFER_SIZE >> 1),
			"the messages do not fit in one write"
		);

		size += raw_frame (burst + size, true, compressed, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, payload, payload_size, true);
	}

	raw_send (fd, burst, size);

	free (burst);
	free (message);

	// the end of the last message is told with the bytes that were read: the peer has sent nothing after it
	test_check_unsigned_eq (test_wait_counter (&counters.pieces_done, count, TEST_WAIT_SECONDS), count, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.pieces_bad, __ATOMIC_SEQ_CST), 0, NULL);

	raw_send_close (fd, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);

	server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
	test_check_unsigned_eq (test_wait_counter (&counters.closed, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.pieces_done, __ATOMIC_SEQ_CST), count, NULL);

	cerver_http_web_socket_deflate_delete (deflate);
	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// the turn of a connection never ends in the middle of a frame: the pieces of a message that is decompressed
// are told in the middle of theirs, and a receiver that stopped there would lose the bytes of the frame that it
// had not decompressed. It ends where the frame does, with the end of the message told
static void test_server_turn_pieces (void) {

	if (!cerver_http_web_socket_deflate_available ()) return;

	// one frame of more pieces than the events of a turn
	static const unsigned int big[] = { SERVER_TEST_PIECES_BIG };
	server_test_pieces_case ("/ws/pieces", big, sizeof (big) / sizeof (big[0]), true);

	// the turn ends in the middle of a frame of some pieces, after small messages and before other ones
	unsigned int crossed[SERVER_TEST_PIECES_MAX];
	unsigned int count = 0;
	for (unsigned int i = 0; i < 15; i++) crossed[count++] = SERVER_TEST_PIECES_SMALL;
	crossed[count++] = SERVER_TEST_PIECES_MEDIUM;
	for (unsigned int i = 0; i < 5; i++) crossed[count++] = SERVER_TEST_PIECES_SMALL;
	server_test_pieces_case ("/ws/pieces", crossed, count, true);

	// without compression: an empty message is one event and the other ones two, so the last event of the turn
	// is the bytes of a message whose end is the last thing of the read. It is told without more bytes of the peer
	unsigned int uneven[SERVER_TEST_PIECES_MAX];
	count = 0;
	uneven[count++] = 0;
	for (unsigned int i = 0; i < 16; i++) uneven[count++] = SERVER_TEST_PIECES_SMALL;
	server_test_pieces_case ("/ws/pieces", uneven, count, false);

	// in a pool: the events that wait for a job reach the bytes of a batch in the middle of a frame
	static const unsigned int batches[] = {
		SERVER_TEST_PIECES_BIG, SERVER_TEST_PIECES_BIG, SERVER_TEST_PIECES_BIG, SERVER_TEST_PIECES_BIG
	};
	server_test_pieces_case ("/ws/chunks", batches, sizeof (batches) / sizeof (batches[0]), true);

}

// the handlers of a pool do not hold the loop, so a job takes the events of a whole read; but compressed
// messages are many times the bytes of their read, and a job that took them all would copy them all at once.
// The events of a job have a limit: the connection parses no more when they reach it, and the rest of the read
// waits for the job to end. Every message arrives, whole and in its order, some in each job
static void test_server_turn_pooled (void) {

	if (!cerver_http_web_socket_deflate_available ()) return;

	ServerTest *server = server_test_turn_start ();

	const int fd = raw_connect (server->port);
	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (
		raw_upgrade (fd, "/ws/bulk", "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n", response), 101, NULL
	);

	CerverHttpWebSocketDeflateOptions options;
	cerver_http_web_socket_deflate_options_init (&options);
	options.enabled = true;

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *deflate = cerver_http_web_socket_deflate_create (
		CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters, &options
	);
	test_check_ptr (deflate);

	RawReader reader;
	raw_reader_init (&reader, fd);

	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	u8 *message = (u8 *) malloc (SERVER_TEST_BULK_SIZE);
	u8 *burst = (u8 *) malloc (RAW_BUFFER_SIZE);
	test_check (message && burst, "no memory for the messages");

	// all of them and the close leave in one write, a small part of what they are
	size_t size = 0;
	for (unsigned int i = 0; i < SERVER_TEST_BULK_MESSAGES; i++) {
		(void) memset (message, (int) i, SERVER_TEST_BULK_SIZE);

		const u8 *compressed = NULL;
		size_t compressed_size = 0;
		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_compress (deflate, message, SERVER_TEST_BULK_SIZE, true, &compressed, &compressed_size),
			0, NULL
		);

		test_check (
			(size + compressed_size + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE) < (RAW_BUFFER_SIZE >> 1),
			"the messages are not small in the socket"
		);

		size += raw_frame (
			burst + size, true, true, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, compressed, compressed_size, true
		);
	}

	size += raw_frame (burst + size, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, "\x03\xE8", 2, true);

	raw_send (fd, burst, size);

	free (burst);
	free (message);

	server_test_expect_close (&reader, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
	test_check_unsigned_eq (test_wait_counter (&counters.closed, 1, TEST_WAIT_SECONDS), 1, NULL);

	test_check_unsigned_eq (__atomic_load_n (&counters.bulk_next, __ATOMIC_SEQ_CST), SERVER_TEST_BULK_MESSAGES, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.bulk_disorder, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, NULL);

	// a job has the events that reached the limit and the message that did it
	const unsigned int most = __atomic_load_n (&counters.bulk_most, __ATOMIC_SEQ_CST);
	test_check (most >= SERVER_TEST_BULK_SIZE, "the events of the jobs were not seen");
	test_check (
		most < (CERVER_HTTP_WEB_SOCKET_BATCH_LIMIT + (SERVER_TEST_BULK_SIZE << 1)),
		"a job of the pool took more events than a batch has"
	);

	cerver_http_web_socket_deflate_delete (deflate);
	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// a message of the server that is sent in pieces, and one of the client that is received in pieces
static void test_server_streaming (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "stream", 6);

	RawFrame frame;
	for (unsigned int i = 0; i < SERVER_TEST_STREAM_PIECES; i++) {
		test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "a piece did not arrive");
		test_check_int_eq (frame.opcode, i ? CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION : CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, NULL);
		test_check_false (frame.fin);
		test_check ((frame.size == 5) && !memcmp (frame.data, "piece", 5), "the piece is wrong");
		raw_frame_delete (&frame);
	}

	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the end did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, NULL);
	test_check_true (frame.fin);
	test_check_unsigned_eq (frame.size, 0, NULL);
	raw_frame_delete (&frame);

	raw_reader_end (&reader);
	(void) close (fd);

	const int stream = raw_open (server->port, "/ws/stream", NULL);
	raw_reader_init (&reader, stream);

	raw_send_frame (stream, false, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, "abc", 3);
	raw_send_frame (stream, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, "defg", 4);
	raw_send_frame (stream, true, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, "h", 1);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "3:8", 3);

	raw_reader_end (&reader);
	(void) close (stream);
	server_test_wait_closed (2);

	server_test_stop (server);

}

// the pieces of a stream come from any thread, in the order that they were written, and nothing else is mixed
// with them
static void test_server_foreign_stream (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "foreign-stream", 14);

	RawFrame frame;
	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the piece of the other thread did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, NULL);
	test_check_false (frame.fin);
	test_check ((frame.size == 7) && !memcmp (frame.data, "foreign", 7), "the first piece is not the one of the other thread");
	raw_frame_delete (&frame);

	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the piece of the thread that began the stream did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, NULL);
	test_check_false (frame.fin);
	test_check ((frame.size == 5) && !memcmp (frame.data, "piece", 5), "a message was mixed with the stream");
	raw_frame_delete (&frame);

	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the end did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, NULL);
	test_check_true (frame.fin);
	raw_frame_delete (&frame);

	test_check_unsigned_eq (
		test_wait_counter (&counters.foreign, 1, TEST_WAIT_SECONDS),
		1, "the stream did not take the piece of another thread, or took another message"
	);

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// the client asks for sends after the close of the server, answers the close
// and the connection ends clean: with the code of the server and without errors
static void server_test_refused_case (
	const ServerTest *server, const char *command, const u16 code,
	const bool stream_started, const unsigned int n_closed
) {

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, command, strlen (command));

	RawFrame frame;
	if (stream_started) {
		test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the piece of the stream did not arrive");
		test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, NULL);
		test_check_false (frame.fin);
		raw_frame_delete (&frame);
	}

	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the close did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (raw_close_code (&frame), code, NULL);
	raw_frame_delete (&frame);

	raw_send_close (fd, code, NULL);
	test_check (raw_wait_end (&reader, RAW_TIMEOUT), "the server did not end the connection");
	server_test_wait_closed (n_closed);

	test_check_unsigned_eq (__atomic_load_n (&counters.refused, __ATOMIC_SEQ_CST), n_closed, command);
	test_check_unsigned_eq (__atomic_load_n (&counters.last_code, __ATOMIC_SEQ_CST), code, command);
	test_check_unsigned_eq (__atomic_load_n (&counters.errors, __ATOMIC_SEQ_CST), 0, command);

	raw_reader_end (&reader);
	(void) close (fd);

}

// the sends of a connection that already sent its close are errors that hold nothing and abort nothing:
// a stream that could not begin kept the mutex of the messages, so the next send of its thread never returned,
// and the pieces of a stream after the close aborted a connection that was closing clean
static void test_server_refused_sends (void) {

	ServerTest *server = server_test_start (0);

	server_test_refused_case (server, "refused-begin", SERVER_TEST_REFUSED_BEGIN_CODE, false, 1);
	server_test_refused_case (server, "refused-stream", SERVER_TEST_REFUSED_STREAM_CODE, false, 2);
	server_test_refused_case (server, "closed-stream", SERVER_TEST_CLOSED_STREAM_CODE, true, 3);

	server_test_stop (server);

}

// on_upgrade gives the data and the protocol of the connection
static void test_server_upgrade_data (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/upgrade", "Sec-WebSocket-Protocol: chat.v2, chat\r\n");
	RawReader reader;
	raw_reader_init (&reader, fd);

	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "upgrade-data:chat:none", 22);

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	// the headers that on_upgrade () added to the 101, after the ones of the handshake and in their order,
	// and the query of the request, that the connection keeps with its path
	const int second = raw_connect (server->port);
	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (
		raw_upgrade (second, "/ws/upgrade?room=7&name=a%20b", "Sec-WebSocket-Protocol: chat\r\n", response), 101, NULL
	);

	const char *protocol = strstr (response, "Sec-WebSocket-Protocol: chat\r\n");
	const char *first_cookie = strstr (response, "Set-Cookie: first=1; Path=/\r\n");
	const char *second_cookie = strstr (response, "Set-Cookie: second=2\r\n");
	const char *upgraded = strstr (response, "X-Upgraded: yes\r\n\r\n");
	test_check_ptr (protocol);
	test_check_ptr (first_cookie);
	test_check_ptr (second_cookie);
	test_check_ptr (upgraded);
	test_check ((protocol < first_cookie) && (first_cookie < second_cookie) && (second_cookie < upgraded), "the headers are not in order");

	test_check (strstr (response, "Upgrade: websocket\r\n") != NULL, "the upgrade of the handshake is missing");
	test_check (strstr (response, "h2c") == NULL, "a header of the handshake was replaced");
	test_check (strstr (response, "X-Other") == NULL, "a header was split in two");
	test_check (strstr (response, "Content-Length") == NULL, "the 101 has a length");

	raw_reader_init (&reader, second);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "upgrade-data:chat:room=7&name=a%20b", 35);

	raw_reader_end (&reader);
	(void) close (second);
	server_test_wait_closed (2);

	// a connection without on_upgrade () has the 101 of always
	const int plain = raw_connect (server->port);
	test_check_int_eq (raw_upgrade (plain, "/ws/echo", NULL, response), 101, NULL);
	test_check (strstr (response, "Set-Cookie") == NULL, "a 101 has the headers of another one");
	(void) close (plain);
	server_test_wait_closed (3);

	test_check_ptr_eq (cerver_http_web_socket_get_query (NULL), NULL);

	server_test_stop (server);

}

// the request of an upgrade with the headers of its handshake written one by one
#define SERVER_TEST_UPGRADE_REQUEST(headers)										\
	"GET /ws/echo HTTP/1.1\r\nHost: localhost\r\n"									\
	"Upgrade: websocket\r\nConnection: Upgrade\r\n" headers "\r\n"

#define SERVER_TEST_KEY_HEADER				"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
#define SERVER_TEST_VERSION_HEADER			"Sec-WebSocket-Version: 13\r\n"

// the frame that a connection sends when it opens, and its end
static void server_test_expect_first (
	const int fd, const char *text, const unsigned int closed
) {

	RawReader reader;
	raw_reader_init (&reader, fd);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, text, strlen (text));
	raw_reader_end (&reader);

	(void) close (fd);
	server_test_wait_closed (closed);

}

// every way of rejecting an upgrade gives its place back and is counted by its reason:
// a place that leaks in a rejection ends in a 503 for every upgrade, and the places were only checked
// after the limit; and what on_upgrade () decides when it accepts: no protocol and the grants of the request
static void test_server_upgrade_decisions (void) {

	ServerTest *server = server_test_start (0);
	const u16 port = server->port;

	// on_upgrade (): its status, the default one, its own response, and after it set the data of the connection
	test_check_unsigned_eq (server_test_status (port, "/ws/upgrade", "X-Reject: yes\r\n"), 409, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/upgrade", "X-Reject: default\r\n"), 403, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/upgrade", "X-Reject: answer\r\n"), 404, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/upgrade", "X-Reject: data\r\n"), 403, NULL);
	test_check_unsigned_eq (test_wait_counter (&counters.deleted, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the handshake: another version, no key, a key that is not one, a key that is not in its only form,
	// and a request without an upgrade to an endpoint that only takes connections
	test_check_unsigned_eq (
		server_test_request_status (port, SERVER_TEST_UPGRADE_REQUEST (SERVER_TEST_KEY_HEADER "Sec-WebSocket-Version: 12\r\n")), 426, NULL
	);

	test_check_unsigned_eq (server_test_request_status (port, SERVER_TEST_UPGRADE_REQUEST (SERVER_TEST_VERSION_HEADER)), 400, NULL);

	test_check_unsigned_eq (
		server_test_request_status (
			port, SERVER_TEST_UPGRADE_REQUEST ("Sec-WebSocket-Key: short\r\n" SERVER_TEST_VERSION_HEADER)
		), 400, NULL
	);

	test_check_unsigned_eq (
		server_test_request_status (
			port, SERVER_TEST_UPGRADE_REQUEST ("Sec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAB==\r\n" SERVER_TEST_VERSION_HEADER)
		), 400, NULL
	);

	test_check_unsigned_eq (server_test_request_status (port, "GET /ws/echo HTTP/1.1\r\nHost: localhost\r\n\r\n"), 426, NULL);

	// the request: its authentication and a before middleware that answers it
	test_check_unsigned_eq (server_test_status (port, "/ws/adopt", NULL), 401, NULL);
	test_check_unsigned_eq (server_test_status (port, "/ws/guarded", "X-Stop: yes\r\n"), 429, NULL);

	CerverHttpWebSocketStats stats;
	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (server->http_cerver, &stats), 0, NULL);
	test_check_unsigned_eq (stats.n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTION_APPLICATION], 4, NULL);
	test_check_unsigned_eq (stats.n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTION_VERSION], 1, NULL);
	test_check_unsigned_eq (stats.n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTION_BAD_REQUEST], 3, NULL);
	test_check_unsigned_eq (stats.n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTION_UPGRADE], 1, NULL);
	test_check_unsigned_eq (stats.n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTION_ORIGIN], 0, NULL);
	test_check_unsigned_eq (stats.n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTION_LIMIT], 0, NULL);
	test_check_unsigned_eq (stats.n_opened, 0, NULL);

	// none of them kept its place
	test_check_unsigned_eq (server_test_wait_reserved (server, 0), 0, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_count (server->http_cerver, NULL), 0, NULL);

	// the middleware lets the others continue
	const int guarded = raw_open (port, "/ws/guarded", NULL);
	(void) close (guarded);
	server_test_wait_closed (1);

	// on_upgrade () leaves the connection without a protocol, or asks for one that the client did not offer
	char response[RAW_RESPONSE_SIZE];
	const int none = raw_connect (port);
	test_check_int_eq (
		raw_upgrade (none, "/ws/upgrade", "Sec-WebSocket-Protocol: chat.v2, chat\r\nX-Protocol: none\r\n", response), 101, NULL
	);

	test_check (strstr (response, "Sec-WebSocket-Protocol") == NULL, "the 101 has a protocol that on_upgrade () removed");
	server_test_expect_first (none, "upgrade-data:none:none", 2);

	const int other = raw_connect (port);
	test_check_int_eq (
		raw_upgrade (other, "/ws/upgrade", "Sec-WebSocket-Protocol: chat.v2, chat\r\nX-Protocol: other\r\n", response), 101, NULL
	);

	test_check (strstr (response, "Sec-WebSocket-Protocol") == NULL, "the 101 has a protocol that the client did not offer");
	server_test_expect_first (other, "upgrade-data:none:none", 3);

	// the grants of the request are of the connection only when its upgrade adopts them
	const int adopted = raw_open (port, "/ws/adopt", "Authorization: secret\r\nX-Adopt: yes\r\n");
	server_test_expect_first (adopted, server_test_grants, 4);

	const int left = raw_open (port, "/ws/adopt", "Authorization: secret\r\n");
	server_test_expect_first (left, server_test_no_grants, 5);

	test_check_unsigned_eq (server_test_reserved (server), 0, NULL);

	server_test_stop (server);

}

// the next frame of the server that is not one of its pings, they are answered
static void server_test_read_frame (const int fd, RawReader *reader, RawFrame *frame) {

	bool ping = true;
	while (ping) {
		test_check (raw_read_frame (reader, frame, RAW_TIMEOUT), "the frame did not arrive");

		ping = (frame->opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PING);
		if (ping) {
			raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, frame->data, frame->size);
			raw_frame_delete (frame);
		}
	}

}

// the settings that the endpoint got when the cerver started
static void server_test_settings_resolved (void) {

	// the endpoint of the group has every setting of its group,
	// and the methods and the close timeout of the group above it
	const CerverHttpWebSocketSettings *inherited = &server_test_inherited->resolved.web_socket;
	test_check (inherited->handlers.on_message == server_test_echo_handlers.on_message, "the methods are not the ones of the first group");
	test_check_unsigned_eq (inherited->max_message, SERVER_TEST_SMALL_MESSAGE, NULL);
	test_check_unsigned_eq (inherited->n_protocols, SERVER_TEST_N_PROTOCOLS, NULL);
	test_check_true (inherited->compression.enabled);
	test_check_int_eq (inherited->compression.level, SERVER_TEST_SETTINGS_LEVEL, NULL);
	test_check_unsigned_eq (inherited->compression.min_size, SERVER_TEST_SETTINGS_MIN_SIZE, NULL);
	test_check_true (inherited->origin_check);
	test_check_unsigned_eq (inherited->ping_interval, SERVER_TEST_PING_INTERVAL, NULL);
	test_check_unsigned_eq (inherited->pong_timeout, SERVER_TEST_PONG_TIMEOUT, NULL);
	test_check_unsigned_eq (inherited->send_timeout, SERVER_TEST_SEND_TIMEOUT, NULL);
	test_check_unsigned_eq (inherited->close_timeout, SERVER_TEST_CLOSE_TIMEOUT, NULL);

	// the endpoint of the subgroup: its own compression and close timeout, the limit and the origin check
	// of its subgroup, and the rest from the group
	const CerverHttpWebSocketSettings *own = &server_test_own->resolved.web_socket;
	test_check (own->handlers.on_message == server_test_echo_handlers.on_message, "the methods are not the ones of the first group");
	test_check_unsigned_eq (own->max_message, SERVER_TEST_SETTINGS_MESSAGE, NULL);
	test_check_unsigned_eq (own->n_protocols, SERVER_TEST_N_PROTOCOLS, NULL);
	test_check_true (own->compression.enabled);
	test_check_int_eq (own->compression.level, SERVER_TEST_SETTINGS_OWN_LEVEL, NULL);
	test_check_false (own->origin_check);
	test_check_unsigned_eq (own->ping_interval, SERVER_TEST_PING_INTERVAL, NULL);
	test_check_unsigned_eq (own->send_timeout, SERVER_TEST_SEND_TIMEOUT, NULL);
	test_check_unsigned_eq (own->close_timeout, SERVER_TEST_SETTINGS_CLOSE_TIMEOUT, NULL);

}

// the settings of a group go to its subgroups and to its endpoints one by one: what a subgroup
// or an endpoint sets is its own, the rest is the one of the closest group that set it
// no test called the setters of the groups, nor the compression options and the close timeout of an endpoint
static void test_server_settings (void) {

	ServerTest *server = server_test_start (0);
	const u16 port = server->port;

	// the thread of the cerver resolved the settings when it started: they are read after one of its
	// connections opened, which orders the read after that thread wrote them (a connect alone does not)
	const int first = raw_open (port, "/ws/echo", NULL);
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);
	(void) close (first);
	server_test_wait_closed (1);

	server_test_settings_resolved ();

	const size_t size = SERVER_TEST_SETTINGS_MESSAGE + 1;
	char *message = (char *) malloc (size);
	test_check_ptr (message);
	(void) memset (message, 'm', size);

	// in the connections of the group: its origin check, its protocols, its compression, its pings and its limit
	test_check_unsigned_eq (server_test_status (port, "/ws/settings/inherited", NULL), 403, NULL);

	char response[RAW_RESPONSE_SIZE];
	const int fd = raw_connect (port);
	test_check_int_eq (
		raw_upgrade (
			fd, "/ws/settings/inherited",
			"Origin: https://cerver.test\r\nSec-WebSocket-Protocol: chat\r\nSec-WebSocket-Extensions: permessage-deflate\r\n",
			response
		), 101, NULL
	);

	test_check (strstr (response, "Sec-WebSocket-Protocol: chat\r\n") != NULL, "the protocols of the group are missing");
	test_check (
		(strstr (response, "Sec-WebSocket-Extensions: permessage-deflate") != NULL) == cerver_http_web_socket_deflate_available (),
		"the compression is not the one of the group"
	);

	RawReader reader;
	raw_reader_init (&reader, fd);

	RawFrame frame;
	test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "the ping of the group did not arrive");
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, NULL);
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, frame.data, frame.size);
	raw_frame_delete (&frame);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, message, SERVER_TEST_SMALL_MESSAGE + 1);
	server_test_read_frame (fd, &reader, &frame);
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_MESSAGE_TOO_BIG, NULL);
	raw_frame_delete (&frame);

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (2);

	// in the ones of the subgroup: no origin check, no compression, and a limit of its own
	const int plain = raw_connect (port);
	test_check_int_eq (
		raw_upgrade (plain, "/ws/settings/inner/plain", "Sec-WebSocket-Extensions: permessage-deflate\r\n", response), 101, NULL
	);

	test_check (strstr (response, "Sec-WebSocket-Extensions") == NULL, "the subgroup did not turn the compression off");

	raw_reader_init (&reader, plain);

	raw_send_frame (plain, true, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, message, SERVER_TEST_SMALL_MESSAGE + 1);
	server_test_read_frame (plain, &reader, &frame);
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
	test_check_unsigned_eq (frame.size, SERVER_TEST_SMALL_MESSAGE + 1, NULL);
	raw_frame_delete (&frame);

	raw_send_frame (plain, true, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, message, size);
	server_test_read_frame (plain, &reader, &frame);
	test_check_int_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (raw_close_code (&frame), CERVER_HTTP_WEB_SOCKET_CLOSE_MESSAGE_TOO_BIG, NULL);
	raw_frame_delete (&frame);

	raw_reader_end (&reader);
	(void) close (plain);
	server_test_wait_closed (3);

	free (message);

	server_test_stop (server);

}

// on_ping () and on_pong () get the control frames of the peer with their data,
// after cerver answered the ping: they were NULL in every endpoint of the tests
static void test_server_control (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/control", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);

	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, server_test_ping_data, strlen (server_test_ping_data));
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, server_test_ping_data, strlen (server_test_ping_data));
	test_check_unsigned_eq (test_wait_counter (&counters.pings, 1, TEST_WAIT_SECONDS), 1, NULL);

	// a pong that nobody asked for is not answered
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, server_test_pong_data, strlen (server_test_pong_data));
	test_check_unsigned_eq (test_wait_counter (&counters.pongs, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the connection goes on, and its next frame is the echo
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "still", 5);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "still", 5);

	test_check_unsigned_eq (__atomic_load_n (&counters.pings, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.pongs, __ATOMIC_SEQ_CST), 1, NULL);

	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// the decompressed bytes of a message of the server
typedef struct ServerTestSink {

	char data[SERVER_TEST_SMALL_MESSAGE * 2];
	size_t size;

} ServerTestSink;

static int server_test_sink (void *sink_ptr, const u8 *bytes, size_t size) {

	ServerTestSink *sink = (ServerTestSink *) sink_ptr;

	test_check ((sink->size + size) <= sizeof (sink->data), "the message is too big");
	(void) memcpy (sink->data + sink->size, bytes, size);
	sink->size += size;

	return 0;

}

// the messages of a connection with permessage-deflate, compressed both ways
// the offer of permessage-deflate of the tests, and the extension in the 101 of a server that takes it
static const char *server_test_deflate_offer = { "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n" };
static const char *server_test_deflate_extension = { "Sec-WebSocket-Extensions: permessage-deflate" };

// a limit of the memory of the compressions that has no place for one
#define SERVER_TEST_COMPRESSION_MEMORY			1

static unsigned int server_test_compression_memory (const ServerTest *server) {

	return (unsigned int) cerver_http_get_web_socket_compression_memory (server->http_cerver);

}

// the compressions of the connections of a cerver share its memory: with a limit that has no place for one the
// offer of a client is declined and its connection opens without compression; without the limit it is taken,
// its memory is counted, and it goes back when the connection ends
static void test_server_compression_memory (void) {

	if (!cerver_http_web_socket_deflate_available ()) return;

	ServerTest *server = server_test_start (0);

	test_check_unsigned_eq (server_test_compression_memory (server), 0, NULL);
	test_check_unsigned_eq (cerver_http_get_web_socket_compression_memory (NULL), 0, NULL);

	cerver_http_set_web_socket_compression_memory (NULL, SERVER_TEST_COMPRESSION_MEMORY);
	cerver_http_set_web_socket_compression_memory (server->http_cerver, SERVER_TEST_COMPRESSION_MEMORY);

	char response[RAW_RESPONSE_SIZE];

	const int plain = raw_connect (server->port);
	test_check_int_eq (raw_upgrade (plain, "/ws/compressed", server_test_deflate_offer, response), 101, NULL);
	test_check (strstr (response, server_test_deflate_extension) == NULL, "the compression had no memory and was accepted");
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (server_test_compression_memory (server), 0, NULL);

	cerver_http_set_web_socket_compression_memory (server->http_cerver, CERVER_HTTP_WEB_SOCKET_COMPRESSION_NO_LIMIT);

	const int compressed = raw_connect (server->port);
	test_check_int_eq (raw_upgrade (compressed, "/ws/compressed", server_test_deflate_offer, response), 101, NULL);
	test_check (strstr (response, server_test_deflate_extension) != NULL, "the compression had memory and was declined");
	test_check_unsigned_eq (test_wait_counter (&counters.opened, 2, TEST_WAIT_SECONDS), 2, NULL);
	test_check (server_test_compression_memory (server) > 0, "the memory of the compression was not counted");

	(void) close (compressed);
	(void) close (plain);
	server_test_wait_closed (2);

	// the connection is released some steps after its on_close ()
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double until = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while (server_test_compression_memory (server) && (test_wait_now () < until)) (void) nanosleep (&interval, NULL);

	test_check_unsigned_eq (server_test_compression_memory (server), 0, "the memory of a compression did not go back");

	server_test_stop (server);

}

static void test_server_compression (void) {

	if (!cerver_http_web_socket_deflate_available ()) return;

	ServerTest *server = server_test_start (0);

	const int fd = raw_connect (server->port);
	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (
		raw_upgrade (fd, "/ws/compressed", "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n", response), 101, NULL
	);

	test_check (strstr (response, "Sec-WebSocket-Extensions: permessage-deflate\r\n") != NULL, "the extension was not accepted");

	CerverHttpWebSocketDeflateOptions options;
	cerver_http_web_socket_deflate_options_init (&options);
	options.enabled = true;

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *deflate = cerver_http_web_socket_deflate_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters, &options);
	test_check_ptr (deflate);

	// the server sets RSV1 in its compressed messages
	RawReader reader;
	raw_reader_init (&reader, fd);
	reader.parser.allow_rsv1 = true;

	char message[SERVER_TEST_SMALL_MESSAGE];
	for (size_t i = 0; i < sizeof (message); i++) message[i] = (char) ('a' + (i % 7));

	for (unsigned int n = 0; n < 3; n++) {
		const u8 *compressed = NULL;
		size_t compressed_size = 0;
		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_compress (deflate, message, sizeof (message), true, &compressed, &compressed_size), 0, NULL
		);

		u8 frame[SERVER_TEST_SMALL_MESSAGE * 2];
		const size_t size = raw_frame (frame, true, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, compressed, compressed_size, true);
		raw_send (fd, frame, size);

		RawFrame echo;
		test_check (raw_read_frame (&reader, &echo, RAW_TIMEOUT), "the echo did not arrive");
		test_check_true (echo.rsv1);
		test_check (echo.size < sizeof (message), "the echo was not compressed");

		ServerTestSink sink;
		sink.size = 0;
		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_decompress (deflate, echo.data, echo.size, true, server_test_sink, &sink), 0, NULL
		);
		test_check_unsigned_eq (sink.size, sizeof (message), NULL);
		test_check (!memcmp (sink.data, message, sizeof (message)), "the decompressed echo is wrong");
		raw_frame_delete (&echo);
	}

	// a message smaller than the minimum is sent without compression
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "tiny", 4);
	RawFrame tiny;
	test_check (raw_read_frame (&reader, &tiny, RAW_TIMEOUT), "the tiny echo did not arrive");
	test_check_false (tiny.rsv1);
	test_check ((tiny.size == 4) && !memcmp (tiny.data, "tiny", 4), "the tiny echo is wrong");
	raw_frame_delete (&tiny);

	cerver_http_web_socket_deflate_delete (deflate);
	raw_reader_end (&reader);
	(void) close (fd);
	server_test_wait_closed (1);

	server_test_stop (server);

}

// the metrics and the admin stats of the connections
static void server_test_connection_stats (CerverHttpWebSocket *web_socket, void *args) {

	test_check_unsigned_eq (cerver_http_web_socket_get_stats (web_socket, (CerverHttpWebSocketStats *) args), 0, NULL);

}

// the server counts the bytes of a message after it wrote its last frame,
// so a client that read that frame can ask for the metrics before the count
static void server_test_wait_sent_bytes (const ServerTest *server, const uint64_t expected) {

	(void) test_wait_counter_64 (&server->http_cerver->web_sockets->n_bytes_sent, expected, TEST_WAIT_SECONDS);

}

static void test_server_metrics (void) {

	ServerTest *server = server_test_start (0);

	const int fd = raw_open (server->port, "/ws/echo", NULL);
	RawReader reader;
	raw_reader_init (&reader, fd);
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "metrics", 7);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "metrics", 7);

	// the metrics read what the cerver set when it started: the count of its handler orders it before them,
	// the echo alone does not because with io_uring the cerver sends without a syscall that TSan sees
	test_check_unsigned_eq (test_wait_counter (&counters.messages, 1, TEST_WAIT_SECONDS), 1, NULL);

	String *metrics = cerver_http_metrics_generate (server->http_cerver);
	test_check_ptr (metrics);
	test_check (strstr (metrics->str, "cerver_websocket_connections 1\n") != NULL, "the connections are wrong");
	test_check (strstr (metrics->str, "cerver_websocket_opened_total 1\n") != NULL, "the opened connections are wrong");
	test_check (strstr (metrics->str, "cerver_websocket_messages_received_total 1\n") != NULL, "the messages are wrong");
	test_check (strstr (metrics->str, "cerver_websocket_rejected_total{reason=\"Limit\"} 0\n") != NULL, "the rejections are missing");
	str_delete (metrics);

	// the bytes of a message that is sent in pieces are counted: 7 of the echo and 5 pieces of 5,
	// they were counted as a message of 0 bytes
	raw_send_frame (fd, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "stream", 6);

	RawFrame frame;
	for (unsigned int i = 0; i <= SERVER_TEST_STREAM_PIECES; i++) {
		test_check (raw_read_frame (&reader, &frame, RAW_TIMEOUT), "a frame of the stream did not arrive");
		raw_frame_delete (&frame);
	}

	server_test_wait_sent_bytes (server, 32);

	metrics = cerver_http_metrics_generate (server->http_cerver);
	test_check (strstr (metrics->str, "cerver_websocket_messages_sent_total 2\n") != NULL, "the sent messages are wrong");
	test_check (strstr (metrics->str, "cerver_websocket_sent_bytes_total 32\n") != NULL, "the sent bytes are wrong");
	test_check (strstr (metrics->str, "cerver_websocket_received_bytes_total 13\n") != NULL, "the received bytes are wrong");
	str_delete (metrics);

	// the same values without the text of the metrics, of the cerver and of its only connection
	CerverHttpWebSocketStats stats;
	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (server->http_cerver, &stats), 0, NULL);
	test_check_unsigned_eq (stats.n_connections, 1, NULL);
	test_check_unsigned_eq (stats.n_opened, 1, NULL);
	test_check_unsigned_eq (stats.n_closed, 0, NULL);
	test_check_unsigned_eq (stats.n_messages_received, 2, NULL);
	test_check_unsigned_eq (stats.n_messages_sent, 2, NULL);
	test_check_unsigned_eq (stats.n_bytes_received, 13, NULL);
	test_check_unsigned_eq (stats.n_bytes_sent, 32, NULL);

	CerverHttpWebSocketStats connection_stats;
	(void) memset (&connection_stats, 0xFF, sizeof (CerverHttpWebSocketStats));
	cerver_http_web_socket_for_each (server->http_cerver, NULL, server_test_connection_stats, &connection_stats);
	test_check_unsigned_eq (connection_stats.n_messages_received, 2, NULL);
	test_check_unsigned_eq (connection_stats.n_messages_sent, 2, NULL);
	test_check_unsigned_eq (connection_stats.n_bytes_received, 13, NULL);
	test_check_unsigned_eq (connection_stats.n_bytes_sent, 32, NULL);
	test_check_unsigned_eq (connection_stats.n_connections, 0, NULL);
	test_check_unsigned_eq (connection_stats.n_opened, 0, NULL);

	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (NULL, &stats), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (server->http_cerver, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_get_stats (NULL, &stats), 1, NULL);

	raw_send_close (fd, 1000, NULL);
	server_test_expect_close (&reader, 1000);
	server_test_wait_closed (1);

	// what the stats told inside its on_close ()
	test_check_unsigned_eq (__atomic_load_n (&counters.close_connections, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&counters.close_ended, __ATOMIC_SEQ_CST), 1, NULL);

	metrics = cerver_http_metrics_generate (server->http_cerver);
	test_check (strstr (metrics->str, "cerver_websocket_closes_total{code=\"1000\"} 1\n") != NULL, "the close was not counted");
	test_check (strstr (metrics->str, "cerver_websocket_connections 0\n") != NULL, "the connection was not removed");
	str_delete (metrics);

	raw_reader_end (&reader);
	(void) close (fd);

	// the bytes of every fragment of a message that is received in pieces are counted: 3, 4 and 1,
	// only the ones of its last fragment were
	const int stream = raw_open (server->port, "/ws/stream", NULL);
	raw_reader_init (&reader, stream);

	raw_send_frame (stream, false, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, "abc", 3);
	raw_send_frame (stream, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, "defg", 4);
	raw_send_frame (stream, true, CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION, "h", 1);
	server_test_expect_frame (&reader, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "3:8", 3);

	server_test_wait_sent_bytes (server, 35);

	metrics = cerver_http_metrics_generate (server->http_cerver);
	test_check (strstr (metrics->str, "cerver_websocket_messages_received_total 3\n") != NULL, "the fragmented message was not counted");
	test_check (strstr (metrics->str, "cerver_websocket_received_bytes_total 21\n") != NULL, "the bytes of the fragments are wrong");
	test_check (strstr (metrics->str, "cerver_websocket_sent_bytes_total 35\n") != NULL, "the bytes of the answer are wrong");
	str_delete (metrics);

	raw_reader_end (&reader);
	(void) close (stream);
	server_test_wait_closed (2);

	// a close with 1000 and a client that left without one (1006)
	test_check_unsigned_eq (cerver_http_web_sockets_get_stats (server->http_cerver, &stats), 0, NULL);
	test_check_unsigned_eq (stats.n_connections, 0, NULL);
	test_check_unsigned_eq (stats.n_opened, 2, NULL);
	test_check_unsigned_eq (stats.n_closed, 2, NULL);
	test_check_unsigned_eq (stats.n_messages_received, 3, NULL);
	test_check_unsigned_eq (stats.n_bytes_received, 21, NULL);
	test_check_unsigned_eq (stats.n_bytes_sent, 35, NULL);
	test_check_unsigned_eq (stats.n_closes[CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL - CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_FIRST], 1, NULL);
	test_check_unsigned_eq (stats.n_closes[CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL - CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_FIRST], 1, NULL);
	test_check_unsigned_eq (stats.n_closes_other, 0, NULL);

	for (unsigned int i = 0; i < CERVER_HTTP_WEB_SOCKET_REJECTIONS; i++) {
		test_check_unsigned_eq (stats.n_rejected[i], 0, NULL);
	}

	server_test_stop (server);

}

#pragma endregion

void web_socket_tests_server (void) {

	(void) printf ("Testing WebSocket server...\n");

	(void) alarm (SERVER_TEST_ALARM);

	// the handler keeps a fd for EMFILE from its first cerver until the process ends
	ServerTest *warm = server_test_start (0);
	test_check_unsigned_eq (cerver_shutdown (warm->cerver), 0, NULL);
	test_check_int_eq (pthread_join (warm->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (warm->cerver), 0, NULL);
	free (warm);

	test_run (test_server_handshake);
	test_run (test_server_echo);
	test_run (test_server_pipelined);
	test_run (test_server_fragments);
	test_run (test_server_close_server);
	test_run (test_server_protocol_errors);
	test_run (test_server_abrupt);
	test_run (test_server_ping);
	test_run (test_server_concurrent_sends);
	test_run (test_server_rooms);
	test_run (test_server_slow_reader);
	test_run (test_server_threadless);
	test_run (test_server_upgrade_busy);
	test_run (test_server_queue);
	test_run (test_server_queue_join);
	test_run (test_server_queue_small);
	test_run (test_server_queue_close);
	test_run (test_server_queue_close_shared);
	test_run (test_server_overflow_other);
	test_run (test_server_close_after_data);
	test_run (test_server_flood);
	test_run (test_server_open_hidden);
	test_run (test_server_release_in_close);
	test_run (test_server_pooled);
	test_run (test_server_pooled_close);
	test_run (test_server_pooled_close_full);
	test_run (test_server_close_early);
	test_run (test_server_control_reserve);
	test_run (test_server_held_pong);
	test_run (test_server_late);
	test_run (test_server_frame_held);
	test_run (test_server_frame_turns);
	test_run (test_server_frame_held_unread);
	test_run (test_server_frame_turns_unread);
	test_run (test_server_frame_on_time);
	test_run (test_server_limit);
	test_run (test_server_shutdown);
	test_run (test_server_shutdown_silent);
	test_run (test_server_turn);
	test_run (test_server_turn_close);
	test_run (test_server_turn_pong);
	test_run (test_server_turn_drain);
	test_run (test_server_turn_compressed);
	test_run (test_server_turn_pooled);
	test_run (test_server_turn_flood);
	test_run (test_server_turn_pieces);
	test_run (test_server_streaming);
	test_run (test_server_foreign_stream);
	test_run (test_server_refused_sends);
	test_run (test_server_upgrade_data);
	test_run (test_server_upgrade_decisions);
	test_run (test_server_settings);
	test_run (test_server_control);
	test_run (test_server_compression);
	test_run (test_server_compression_memory);
	test_run (test_server_metrics);

	(void) alarm (0);

	(void) printf ("Done!\n");

}
