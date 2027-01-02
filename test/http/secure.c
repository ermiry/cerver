#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/events/events.h>
#include "cerver/events/internal.h"
#include "cerver/http/core/connection.h"
#include "cerver/tls/internal.h"
#include <cerver/network/network.h>

#include <cerver/http/core/admin.h>
#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/core/listener.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "../handler.h"
#include "../test.h"
#include "../tls/tls.h"
#include "http.h"

// a web cerver with TLS in its event loops, and a client of OpenSSL that is not the one of cerver over a socket:
// what the client sees in the wire is what the tests check

#define SECURE_PORT_BASE					((1 << 13) + (1 << 12) + (1 << 11))
#define SECURE_ADDRESS						"127.0.0.1"
#define SECURE_SERVER_NAME					"localhost"

#define SECURE_THREADS						2
#define SECURE_QUEUE_SIZE					(1 << 4)
#define SECURE_DRAIN_TIMEOUT				(1 << 3)
#define SECURE_STOP_TIMEOUT					(1 << 4)

#define SECURE_CONNECT_RETRIES				(1 << 8)
#define SECURE_PAUSE_INTERVAL				4000000
#define SECURE_RECEIVE_TIMEOUT				16

// the bytes that a client reads of its socket at once, and the most plaintext that it keeps of a response
#define SECURE_CHUNK_SIZE					(1 << 14)
#define SECURE_PLAIN_SIZE					((size_t) 1 << 23)

#define SECURE_THREAD_NAME_SIZE				16
#define SECURE_EVENTS_THREAD				"events-"
#define SECURE_POOL_THREAD					"thpool-"

// a body of more bytes than the output of a TLS takes at once, with a pattern: 2^22
#define SECURE_BIG_SIZE						((size_t) 1 << 22)
#define SECURE_BIG_LETTERS					26

// a body that the output of a connection takes whole without making the thread of a pool that writes it wait,
// and that the socket of a client that does not read does not take: 3 * 2^18
#define SECURE_MEDIUM_SIZE					((size_t) 3 << 18)

// the threads of a process and what each one has used of its processors
#define SECURE_TASK_DIRECTORY				"/proc/self/task"
#define SECURE_TASK_PATH_SIZE				(1 << 9)
#define SECURE_TASK_STAT_SIZE				(1 << 10)
#define SECURE_TASK_STAT_FORMAT				" %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu"
#define SECURE_TASK_STAT_FIELDS				2

// the seconds that the loops of a cerver are watched while they have nothing to do, and the most seconds of a
// processor that they use in them: a loop that does not sleep uses all of them
#define SECURE_HELD_SECONDS					1.0
#define SECURE_HELD_PROCESSOR				0.25

// the pipelines of a connection whose second request waits in its TLS for the response of the first one
#define SECURE_HELD_ROUNDS					8

// the parts that a handler writes the large body in, as a stream: 2^16 each; and the end of the body of a stream
#define SECURE_PART_SIZE					((size_t) 1 << 16)
#define SECURE_STREAM_END					"\r\n0\r\n\r\n"
#define SECURE_STREAM_BASE					16
#define SECURE_LINE_END_SIZE				2

// a client that reads slowly: the bytes of its socket buffer and of each of its reads, and the nanoseconds
// between them
#define SECURE_ROOM_BUFFER_SIZE				(1 << 18)
#define SECURE_SLOW_BUFFER_SIZE				(1 << 14)
#define SECURE_SLOW_READ_SIZE				(1 << 12)
#define SECURE_SLOW_INTERVAL				500000
// the milliseconds that the sends of its response have: the whole response has them, so they are many
#define SECURE_SLOW_SEND_TIMEOUT			(1 << 16)

// a file that is sent after the head of its response, of more than a record
#define SECURE_FILE_SIZE					((size_t) (1 << 16) + 77)
#define SECURE_FILE_TEMPLATE				"/tmp/cerver-secure-file-XXXXXX"
#define SECURE_FILE_PATH_SIZE				(1 << 6)

// the handshake of a cerver whose client never speaks ends after these milliseconds
#define SECURE_HANDSHAKE_TIMEOUT			512
// the seconds that a loop reads nothing: more than its deadlines, with the ticks of their timers
#define SECURE_BEHIND_TIME					1.5

// a record of application data with a body that was never encrypted: its type, its version and its size
#define SECURE_GARBAGE_SIZE					32
#define SECURE_RECORD_APPLICATION			23
#define SECURE_RECORD_MAJOR					3
#define SECURE_RECORD_MINOR					3
#define SECURE_RECORD_HEADER_SIZE			5

#define SECURE_STATUS_OK					200
#define SECURE_STATUS_FORBIDDEN				403
#define SECURE_STATUS_REJECTED				400
#define SECURE_STATUS_UNAVAILABLE			503
#define SECURE_HEAD_OK						"HTTP/1.1 200"
#define SECURE_HEAD_UNAVAILABLE				"HTTP/1.1 503"

// the milliseconds that the sends of a response of a cerver have when its client does not read, and the most
// seconds that a test waits for its connection to end
#define SECURE_SEND_TIMEOUT					1024
#define SECURE_MILLISECONDS					1000.0
#define SECURE_UNREAD_WAIT					8.0

#define SECURE_IDLE_CLIENTS					8
#define SECURE_IDLE_KEEP_ALIVE				60000
#define SECURE_IDLE_INTERVAL				10000000
#define SECURE_IDLE_WAIT					8.0

// the most seconds that the connections of a cerver that rejects take to end: less than the ones of a handshake
#define SECURE_REJECT_WAIT					4.0

// the seconds that a request of a cerver of the deferred responses has, and the ones that a test waits for the
// handler of one
#define SECURE_REQUEST_TIMEOUT				1
#define SECURE_DEFERRED_WAIT				4

// a client that sends a byte of its hello each time: the nanoseconds between two of them, the most seconds that
// its handshake has to end, that are many times its timeout and not enough for its hello, the bytes that its
// hello has at least, and the ones that it sends at least before its handshake ends
#define SECURE_TRICKLE_INTERVAL				((long) 1 << 25)
#define SECURE_TRICKLE_WAIT					2.0
#define SECURE_TRICKLE_HELLO_LEAST			(1 << 7)
#define SECURE_TRICKLE_SENT_LEAST			4

// a cerver with one loop that keeps two connections: the third one waits in its loop for the place of an idle one
#define SECURE_EVICT_LOOPS					1
#define SECURE_EVICT_CONNECTIONS			2
#define SECURE_EVICT_WAIT					4.0
// the nanoseconds that its loop is kept in a handler: more than the pause of its accept, so the connection that
// waits is placed at the end of that same step
#define SECURE_EVICT_BLOCK					((long) 3 << 24)
// the loop is kept from the first milliseconds of a tick of its timers, so it comes back in the same tick; and
// the rounds that a test tries when it did not
#define SECURE_EVICT_PHASE					(1 << 5)
#define SECURE_EVICT_ROUNDS					8

// a connection that lingers ends with the end of its client in much less than the second that it reads for
#define SECURE_LINGER_SECONDS				0.75
// the most seconds that a test waits for it
#define SECURE_LINGER_WAIT					4.0
#define SECURE_NANOSECONDS					1000000000.0
#define SECURE_HEAD_END						"\r\n\r\n"
#define SECURE_CONTENT_LENGTH				"Content-Length: "
// the bytes of the start of a response that have its status
#define SECURE_STATUS_LINE_SIZE				(1 << 5)

// the key updates of a client that sends a request after each one
#define SECURE_UPDATE_ROUNDS				8
// a cerver that keeps an idle connection these milliseconds, and its client, that sends a key update each these
// nanoseconds for these seconds at most: the cerver ends the connection before these other ones
#define SECURE_UPDATE_KEEP_ALIVE			512
#define SECURE_UPDATE_INTERVAL				((long) 1 << 26)
#define SECURE_UPDATE_SECONDS				4.0
#define SECURE_UPDATE_WAIT					2.0

// the clients that send key updates without a pause to the one loop of a cerver, the updates of each of their
// segments and the seconds that they do it for; and the most seconds that a request of another client of that
// loop takes meanwhile, and the requests that it makes at least
#define SECURE_BURST_LOOPS					1
#define SECURE_BURST_CLIENTS				3
#define SECURE_BURST_UPDATES				(1 << 9)
// the ones in a row without a byte of the application: as many as a cerver takes
#define SECURE_BURST_UPDATES_ROW			(1 << 5)
#define SECURE_BURST_SECONDS				3.0
#define SECURE_BURST_LATENCY				1.5
#define SECURE_BURST_REQUESTS_LEAST			2

// the reads of its TLS that a connection takes in a row, and how many before and after them an upgrade ends
#define SECURE_TURN_READS					((size_t) 1 << 6)
#define SECURE_TURN_AROUND					2
// the requests in records of one byte that a client sends together, and the bytes of the one that never ends
#define SECURE_SMALL_REQUESTS				4
#define SECURE_SMALL_PART					100
// the bytes of a header of a request in records of one byte, many turns of its connection, and the digits of a place
#define SECURE_TURN_HEADER					(1 << 9)
#define SECURE_ORDER_SIZE					(1 << 4)

// a body that goes on for longer than its cerver waits for more bytes: the milliseconds that it waits and the ones
// between two parts, the parts, and the records of one byte of each one, more than the ones of a turn
#define SECURE_SLOW_IDLE					1000
#define SECURE_SLOW_STEP					300
#define SECURE_SLOW_PARTS					6
#define SECURE_SLOW_RECORDS					100

// what a request knows of its TLS as text, a request that a test writes, the seconds that a short certificate is
// valid and the ones that its client waits
#define SECURE_TLS_TEXT_SIZE				(1 << 8)
#define SECURE_TLS_REQUEST_SIZE				(1 << 8)

// the response of the handler that counts its requests, and a request to the one that asks for no certificate
#define SECURE_COUNTED_TEXT					"counted"
#define SECURE_COUNTED_OPEN					"GET /endpoints/open HTTP/1.1\r\nHost: localhost\r\n\r\n"
#define SECURE_COUNTED_OPEN_LENGTH			"49"
#define SECURE_COUNTED_OPEN_CHUNKED			"31\r\n" SECURE_COUNTED_OPEN "\r\n0\r\n\r\n"
#define SECURE_SHORT_SECONDS				3
#define SECURE_SHORT_WAIT					5
// the static files of the web tests and one of them, and an admin route
#define SECURE_STATIC_PATH					"./test/web/public"
#define SECURE_STATIC_URL					"/favicon.ico"
#define SECURE_ADMIN_URL					"/cerver/stats"
// the early data that a cerver takes
#define SECURE_EARLY_DATA_SIZE				(1 << 14)
#define SECURE_STATUS_TOO_EARLY				425
#define SECURE_REPLAY_EARLY					"early"
#define SECURE_REPLAY_LATE					"late"

// the most seconds that the connection of a client that reset its socket takes to end: much less than any
// timeout of its cerver
#define SECURE_RESET_WAIT					2.0
// the milliseconds that the sends of a response of that cerver have: its connections never end because of them
#define SECURE_RESET_SEND_TIMEOUT			(1 << 16)

// a file of many records that its handler cuts to these bytes once its response has it: its loop reads less of it
// than its response said
#define SECURE_CUT_SIZE						((size_t) 1 << 20)
#define SECURE_CUT_LEFT						(((off_t) 1 << 19) + 100)
#define SECURE_CUT_TEMPLATE					"/tmp/cerver-secure-cut-XXXXXX"
#define SECURE_EMPTY_TEMPLATE				"/tmp/cerver-secure-empty-XXXXXX"

static const char secure_thread_request[] = "GET /secure/thread HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_pool_request[] = "GET /secure/pool HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_close_request[] =
	"GET /secure/thread HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
static const char secure_big_request[] = "GET /secure/big HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_big_pool_request[] = "GET /secure/pool/big HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_medium_request[] = "GET /secure/pool/medium HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_gate_request[] = "GET /secure/pool/gate HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_parts_request[] = "GET /secure/pool/parts HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_early_request[] = "GET /secure/pool/early HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_behind_request[] = "GET /secure/behind HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_order_request[] = "GET /secure/order HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_loop_gate_request[] = "GET /secure/gate HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_file_request[] = "GET /secure/file HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_deferred_request[] = "GET /secure/deferred HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_deferred_head_request[] = "HEAD /secure/deferred HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_stream_request[] = "GET /secure/stream HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_aborted_request[] = "GET /secure/aborted HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_aborted_old_request[] = "GET /secure/aborted HTTP/1.0\r\n\r\n";
static const char secure_upload_head[] =
	"POST /secure/upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4194304\r\n\r\n";
// the first byte of the ranges
#define SECURE_RANGE_START					101

static const char secure_file_range_request[] = "GET /secure/file HTTP/1.1\r\nHost: localhost\r\nRange: bytes=101-\r\n\r\n";
static const char secure_cut_range_request[] = "GET /secure/cut HTTP/1.1\r\nHost: localhost\r\nRange: bytes=101-\r\n\r\n";

static const char secure_cut_request[] = "GET /secure/cut HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_empty_request[] = "GET /secure/empty HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char secure_deferred_body[] = "late";
static const char secure_partial_request[] = "GET /secure/thread HTTP/1.1\r\nHost: loc";

// the upgrade of a client of WebSocket (RFC 6455 section 1.2)
static const char secure_pool_upgrade_request[] =
	"GET /secure/pool/socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

static const char secure_slow_upgrade_request[] =
	"GET /secure/slow/socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

static const char secure_ping_upgrade_request[] =
	"GET /secure/ping/socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

static const char secure_upgrade_request[] =
	"GET /secure/socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

// HTTP/2: the preface of a client, the bytes of the header of a frame, the types and the flags of the frames that
// a test writes and reads, the error of a peer that broke the protocol, and the stream of a first request
#define SECURE_H2_PREFACE					"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
#define SECURE_H2_HEADER_SIZE				9
#define SECURE_H2_FLAGS_OFFSET				4
#define SECURE_H2_DATA						0x0
#define SECURE_H2_HEADERS					0x1
#define SECURE_H2_RST_STREAM				0x3
#define SECURE_H2_SETTINGS					0x4
#define SECURE_H2_GOAWAY					0x7
#define SECURE_H2_WINDOW_UPDATE				0x8

// the setting of the window of the streams of who sends it (SETTINGS_INITIAL_WINDOW_SIZE)
#define SECURE_H2_SETTING_WINDOW			0x04
#define SECURE_H2_END_STREAM				0x1
#define SECURE_H2_ACK						0x1
#define SECURE_H2_END_HEADERS				0x4
#define SECURE_H2_PROTOCOL_ERROR			1
#define SECURE_H2_NO_ERROR					0
#define SECURE_H2_STREAM					1
#define SECURE_H2_BODY_SIZE					256

// how a response of HTTP/1.1 starts, and the type of the record of an alert
#define SECURE_H1_VERSION					"HTTP/1.1 "
#define SECURE_RECORD_ALERT					21

// the fields of a request of HTTP/2 in its static table: GET, https, and the names of its path and its authority
#define SECURE_H2_FIELD_GET					0x82
#define SECURE_H2_FIELD_HTTPS				0x87
#define SECURE_H2_FIELD_POST				0x83
#define SECURE_H2_NAME_PATH					0x04
#define SECURE_H2_NAME_AUTHORITY			0x01

// a cipher of TLS 1.2 that HTTP/2 forbids (RFC 9113 section 9.2.2: no AEAD), by its name of IANA and of OpenSSL
#define SECURE_H2_CIPHER_IANA				"TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256"
#define SECURE_H2_CIPHER_OPENSSL			"ECDHE-ECDSA-AES128-SHA256"

// the opcodes of the frames of a WebSocket, the code of a normal close, the most bytes of the header of a frame,
// the message that makes the cerver close its connection, and the bytes of a message of many records
#define SECURE_WS_TEXT						0x1
#define SECURE_WS_BINARY					0x2
#define SECURE_WS_CLOSE						0x8
#define SECURE_WS_CLOSE_NORMAL				1000
#define SECURE_WS_HEADER_SIZE				14
#define SECURE_WS_CLOSE_MESSAGE				"close"
#define SECURE_WS_LARGE_SIZE				((size_t) 200000)
#define SECURE_STATUS_SWITCHING				101

// the messages that a handler of the cerver does something else with, and how long a slow one takes
#define SECURE_WS_SLOW_MESSAGE				"slow"
#define SECURE_WS_FIRST_MESSAGE				"first"
#define SECURE_WS_RELAY_MESSAGE				"relay"
#define SECURE_WS_SLOW_MICROSECONDS			(1 << 15)

// the opcodes of a ping and of its pong, the milliseconds without anything from its client before a cerver pings
// it and the ones that its pong has, and the slow messages that arrive with a pong: all of them take longer
#define SECURE_WS_PING						0x9
#define SECURE_WS_PONG						0xA
#define SECURE_WS_PING_INTERVAL				256
#define SECURE_WS_PONG_TIMEOUT				512
#define SECURE_WS_PONG_MESSAGES				48

// the message that makes the application keep its connection
#define SECURE_WS_RETAIN_MESSAGE			"retain"

// the message that makes the cerver send a frame of these bytes: many blocks of its TLS, less than its queue
#define SECURE_WS_FLOOD_MESSAGE				"flood"
#define SECURE_WS_FLOOD_SIZE				((size_t) 1 << 19)

// a message that asks for many small ones in one turn, and how many
#define SECURE_WS_MANY_MESSAGE				"many"
#define SECURE_WS_MANY_COUNT				4000

// the message that sends that frame and then holds the loop of its connection for longer than the time of the frame,
// the buffers of the sockets that it does not fit in, the times that it is tried, and the slow messages of another
// connection that keep the loop busy for longer too
#define SECURE_WS_HOLD_MESSAGE				"hold"
#define SECURE_WS_HOLD_BUFFER				(1 << 16)
#define SECURE_WS_HOLD_MICROSECONDS			((SECURE_SEND_TIMEOUT + (SECURE_SEND_TIMEOUT / 2)) * 1000)
#define SECURE_WS_HOLD_ROUNDS				6
#define SECURE_WS_TURNS_MESSAGES			64
#define SECURE_WS_TURNS_ROUNDS				3
#define SECURE_WS_TURNS_PAUSE				(1 << 15)

// the codes of a connection that ended without a close frame and of a cerver that goes away, the seconds that a
// test waits for a connection to close, the bytes and the count of the messages that are relayed, and the small
// frames of one record: more than the events of a turn of a connection
#define SECURE_WS_CLOSE_ABNORMAL			1006

// the messages of a client that ends at once, and its close
#define SECURE_WS_ENDED_FRAMES				4
#define SECURE_WS_CLOSE_GOING_AWAY			1001
#define SECURE_WS_CLOSE_WAIT				4.0
#define SECURE_WS_RELAY_SIZE				((size_t) 20000)
#define SECURE_WS_RELAY_COUNT				8
#define SECURE_WS_SMALL_FRAMES				200
#define SECURE_WS_SMALL_SIZE				8

// what the parser of the cerver does not take as a request
static const char secure_rejected_request[] = "this is not a request\r\n\r\n";
static const char secure_plain_request[] = "GET /secure/thread HTTP/1.1\r\nHost: localhost\r\n\r\n";

static const char secure_alpn_both[] = "h2,http/1.1";
static const unsigned char secure_alpn_wire_http2[] = { 2, 'h', '2' };
static const unsigned char secure_alpn_wire_http1[] = { 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
static const unsigned char secure_alpn_wire_both[] = { 2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };

static unsigned int secure_port = SECURE_PORT_BASE;

static TestCertificates secure_certificates;

static char *secure_big_body = NULL;
static char secure_file_path[SECURE_FILE_PATH_SIZE] = { 0 };
static char secure_cut_path[SECURE_FILE_PATH_SIZE] = { 0 };
static char secure_empty_path[SECURE_FILE_PATH_SIZE] = { 0 };

static void secure_pause (void) {

	struct timespec interval = { 0, SECURE_PAUSE_INTERVAL };
	(void) nanosleep (&interval, NULL);

}

#pragma region handlers

static void secure_thread_handler (CerverHttpContext *context) {

	char name[SECURE_THREAD_NAME_SIZE] = { 0 };
	(void) pthread_getname_np (pthread_self (), name, SECURE_THREAD_NAME_SIZE);

	(void) cerver_http_response_send_text (context, name, strlen (name));

}

static void secure_big_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, secure_big_body, SECURE_BIG_SIZE);

}

// the requests that reached the handler that waits, and whether it goes on
static unsigned int secure_gate_count = 0;
static bool secure_gate_open = false;

// a thread of a pool that keeps its request until the test lets it go
static void secure_gate_handler (CerverHttpContext *context) {

	test_counter_add (&secure_gate_count);

	while (!__atomic_load_n (&secure_gate_open, __ATOMIC_SEQ_CST)) secure_pause ();

	secure_thread_handler (context);

}

// the requests that reached the handler that answers early, and whether it returns
static unsigned int secure_early_count = 0;
static bool secure_early_open = false;

// a thread of a pool that writes its response and keeps its request until the test lets it go: its client has
// the whole response while its connection is still the one of a request that is in a pool
static void secure_early_handler (CerverHttpContext *context) {

	secure_thread_handler (context);

	test_counter_add (&secure_early_count);

	while (!__atomic_load_n (&secure_early_open, __ATOMIC_SEQ_CST)) secure_pause ();

}

// the requests that reached the handler that keeps its loop, and whether it goes on
static unsigned int secure_loop_gate_count = 0;
static bool secure_loop_gate_open = false;

// a handler of a loop that keeps it until the test lets it go: what the loop is given meanwhile waits in its queue
static void secure_loop_gate_handler (CerverHttpContext *context) {

	test_counter_add (&secure_loop_gate_count);

	while (!__atomic_load_n (&secure_loop_gate_open, __ATOMIC_SEQ_CST)) secure_pause ();

	secure_thread_handler (context);

}

// the loop that a request leaves behind, that its test sets before it
static EventLoop *secure_behind_loop = NULL;

// what that loop waits with while it reads nothing, and until when: only its loop uses them
static int (*secure_behind_wait) (EventBackend *, const int, const EventCompletionHandler, void *) = NULL;
static double secure_behind_until = 0;

// the requests that left their loop behind
static unsigned int secure_behind_count = 0;

static int secure_behind_wait_busy (
	EventBackend *backend, const int timeout, const EventCompletionHandler handler, void *args
) {

	if (test_wait_now () < secure_behind_until) {
		secure_pause ();
		return 1;
	}

	backend->wait = secure_behind_wait;

	return secure_behind_wait (backend, timeout, handler, args);

}

// a handler that leaves its loop with waits that give what others have, and nothing of its connections, for some time
static void secure_behind_handler (CerverHttpContext *context) {

	EventLoop *loop = __atomic_load_n (&secure_behind_loop, __ATOMIC_SEQ_CST);
	test_check_ptr (loop);
	test_check_true (event_loop_is_current (loop));

	secure_behind_wait = loop->backend->wait;
	secure_behind_until = test_wait_now () + (SECURE_BEHIND_TIME * test_time_scale ());
	loop->backend->wait = secure_behind_wait_busy;

	secure_thread_handler (context);

	test_counter_add (&secure_behind_count);

}

static unsigned int secure_order_count = 0;

// the response is the place of the request among the ones of this handler
static void secure_order_handler (CerverHttpContext *context) {

	char place[SECURE_ORDER_SIZE] = { 0 };
	(void) snprintf (place, sizeof (place), "%u", __atomic_add_fetch (&secure_order_count, 1, __ATOMIC_SEQ_CST));

	(void) cerver_http_response_send_text (context, place, strlen (place));

}

// what a request knows of the TLS of its connection, with every byte of the PEM of its certificate read
static void secure_tls_text (const CerverHttpContext *context, char *text, const size_t size) {

	const char *server_name = cerver_http_context_server_name (context);
	const TlsCertificate *certificate = cerver_http_context_client_certificate (context);

	(void) snprintf (
		text, size, "%d %s %s %d",
		(int) cerver_http_context_is_secure (context), server_name ? server_name : "-",
		certificate ? certificate->names[0].value : "-",
		(int) (certificate && certificate->pem && strstr (certificate->pem, "-----END CERTIFICATE-----"))
	);

}

// the response is what a request knows of the TLS of its connection
static void secure_tls_handler (CerverHttpContext *context) {

	char text[SECURE_TLS_TEXT_SIZE] = { 0 };
	secure_tls_text (context, text, sizeof (text));

	(void) cerver_http_response_send_text (context, text, strlen (text));

}

// the requests that reached the handler that outlives its client, the ones that ended, and what each one knew
static unsigned int secure_left_count = 0;
static unsigned int secure_left_done = 0;
static bool secure_left_open = false;
static char secure_left_texts[SECURE_THREADS][SECURE_TLS_TEXT_SIZE];

// a thread of a pool that looks at the TLS of its connection once the test lets it go: its client left before
static void secure_left_handler (CerverHttpContext *context) {

	const unsigned int place = __atomic_fetch_add (&secure_left_count, 1, __ATOMIC_SEQ_CST);

	while (!__atomic_load_n (&secure_left_open, __ATOMIC_SEQ_CST)) secure_pause ();

	if (place < SECURE_THREADS) secure_tls_text (context, secure_left_texts[place], SECURE_TLS_TEXT_SIZE);

	secure_thread_handler (context);

	test_counter_add (&secure_left_done);

}

// the requests that ran: the status of a response does not tell it
static unsigned int secure_counted_runs = 0;

static void secure_counted_handler (CerverHttpContext *context) {

	test_counter_add (&secure_counted_runs);

	(void) cerver_http_response_send_text (context, SECURE_COUNTED_TEXT, sizeof (SECURE_COUNTED_TEXT) - 1);

}

// the response is whether its request came in early data
static void secure_replay_handler (CerverHttpContext *context) {

	const char *text = cerver_http_context_is_early_data (context) ? SECURE_REPLAY_EARLY : SECURE_REPLAY_LATE;

	(void) cerver_http_response_send_text (context, text, strlen (text));

}

// its thread of a pool does not wait for its client: it returns with its response in the output of its connection
static void secure_medium_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, secure_big_body, SECURE_MEDIUM_SIZE);

}

// the large body as a stream, in parts: each one arrives at its connection while the loop sends the ones before
// it, so its output goes on from a part that was given and from a send that completed. It stops at the first
// part that its connection does not take
static void secure_parts_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	u8 failed = 0;
	for (size_t offset = 0; !failed && (offset < SECURE_BIG_SIZE); offset += SECURE_PART_SIZE) {
		failed = cerver_http_response_stream_write (context, secure_big_body + offset, SECURE_PART_SIZE);
	}

	if (!failed) (void) cerver_http_response_stream_end (context);

}

// a stream whose handler could not produce the rest of the body
static void secure_aborted_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
	test_check_unsigned_eq (cerver_http_response_stream_write (context, secure_deferred_body, sizeof (secure_deferred_body) - 1), 0, NULL);
	test_check_unsigned_eq (cerver_http_response_stream_abort (context), 0, NULL);

}

// its head is written as bytes and its body is a file, that the loop reads and encrypts after them
static void secure_file_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_file (context, secure_file_path);

}

// the responses whose file was cut
static unsigned int secure_cut_count = 0;

// the bytes that are left of a file that is cut
static off_t secure_cut_left = SECURE_CUT_LEFT;

// its file is cut after its response took it, with its size: the loop finds less bytes than the ones that the head
// of the response said
static void secure_cut_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_file (context, secure_cut_path);

	if (!truncate (secure_cut_path, __atomic_load_n (&secure_cut_left, __ATOMIC_SEQ_CST))) test_counter_add (&secure_cut_count);

}

static void secure_empty_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_file (context, secure_empty_path);

}

static char secure_pattern (const size_t index) {

	return (char) ('a' + (index % SECURE_BIG_LETTERS));

}

static void secure_bodies_create (void) {

	secure_big_body = (char *) malloc (SECURE_BIG_SIZE);
	test_check_ptr (secure_big_body);

	for (size_t index = 0; index < SECURE_BIG_SIZE; index++) secure_big_body[index] = secure_pattern (index);

	(void) snprintf (secure_file_path, sizeof (secure_file_path), SECURE_FILE_TEMPLATE);

	const int fd = mkstemp (secure_file_path);
	test_check_true (fd >= 0);
	test_check_true (write (fd, secure_big_body, SECURE_FILE_SIZE) == (ssize_t) SECURE_FILE_SIZE);

	(void) close (fd);

	(void) snprintf (secure_empty_path, sizeof (secure_empty_path), SECURE_EMPTY_TEMPLATE);

	const int empty = mkstemp (secure_empty_path);
	test_check_true (empty >= 0);

	(void) close (empty);

}

// the file that a handler cuts, whole again
static void secure_cut_create (void) {

	if (!secure_cut_path[0]) {
		(void) snprintf (secure_cut_path, sizeof (secure_cut_path), SECURE_CUT_TEMPLATE);

		const int created = mkstemp (secure_cut_path);
		test_check_true (created >= 0);

		(void) close (created);
	}

	const int fd = open (secure_cut_path, O_WRONLY | O_TRUNC);
	test_check_true (fd >= 0);
	test_check_true (write (fd, secure_big_body, SECURE_CUT_SIZE) == (ssize_t) SECURE_CUT_SIZE);

	(void) close (fd);

}

static void secure_bodies_delete (void) {

	if (secure_cut_path[0]) (void) unlink (secure_cut_path);
	(void) unlink (secure_empty_path);
	(void) unlink (secure_file_path);

	free (secure_big_body);
	secure_big_body = NULL;

}

// the context of the last request whose handler deferred its response, and how many did
static CerverHttpContext *secure_deferred_context = NULL;
static unsigned int secure_deferred_count = 0;

// defers its response and returns: nobody completes it before the request timeout of the cerver
static void secure_deferred_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);

	__atomic_store_n (&secure_deferred_context, context, __ATOMIC_SEQ_CST);

	test_counter_add (&secure_deferred_count);

}

// begins a stream, so the head of its response leaves, and defers the rest
static void secure_deferred_stream_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);

	__atomic_store_n (&secure_deferred_context, context, __ATOMIC_SEQ_CST);

	test_counter_add (&secure_deferred_count);

}

// a WebSocket that would count each message that it got: none arrives over TLS
static unsigned int secure_web_socket_messages = 0;

// the first connection that asked to be it: the messages that are relayed go to it
static struct CerverHttpWebSocket *secure_web_socket_first = NULL;

// the connection that the application keeps
static struct CerverHttpWebSocket *secure_web_socket_retained = NULL;

// the connections that closed, and the code of the last one
static unsigned int secure_web_socket_closes = 0;
static unsigned int secure_web_socket_close_code = 0;

static bool secure_web_socket_message_is (const void *data, const size_t size, const char *prefix) {

	return (size >= strlen (prefix)) && !memcmp (data, prefix, strlen (prefix));

}

// a message is sent back as it came. The one that asks for it closes the connection; a slow one takes a while,
// in a thread of a pool; and one that is relayed goes also to the first connection, from the handler of this one
static void secure_web_socket_message (
	struct CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	test_counter_add (&secure_web_socket_messages);

	if ((size == (sizeof (SECURE_WS_CLOSE_MESSAGE) - 1)) && !memcmp (data, SECURE_WS_CLOSE_MESSAGE, size)) {
		(void) cerver_http_web_socket_close (web_socket, SECURE_WS_CLOSE_NORMAL, NULL);
	}

	else {
		if (secure_web_socket_message_is (data, size, SECURE_WS_SLOW_MESSAGE)) {
			(void) usleep (SECURE_WS_SLOW_MICROSECONDS);
		}

		// the application keeps the connection after it ends
		else if (secure_web_socket_message_is (data, size, SECURE_WS_RETAIN_MESSAGE)) {
			__atomic_store_n (&secure_web_socket_retained, cerver_http_web_socket_retain (web_socket), __ATOMIC_SEQ_CST);
		}

		// a frame of many blocks of its TLS, that its client does not read
		else if (secure_web_socket_message_is (data, size, SECURE_WS_FLOOD_MESSAGE)) {
			(void) cerver_http_web_socket_send_binary (web_socket, secure_big_body, SECURE_WS_FLOOD_SIZE);
		}

		// the same frame, and its loop is held right after it
		else if (secure_web_socket_message_is (data, size, SECURE_WS_HOLD_MESSAGE)) {
			(void) cerver_http_web_socket_send_binary (web_socket, secure_big_body, SECURE_WS_FLOOD_SIZE);

			(void) usleep (SECURE_WS_HOLD_MICROSECONDS);
		}

		else if (secure_web_socket_message_is (data, size, SECURE_WS_MANY_MESSAGE)) {
			for (u32 number = 0; number < SECURE_WS_MANY_COUNT; number++) {
				(void) cerver_http_web_socket_send_binary (web_socket, &number, sizeof (u32));
			}
		}

		else if (secure_web_socket_message_is (data, size, SECURE_WS_FIRST_MESSAGE)) {
			__atomic_store_n (&secure_web_socket_first, web_socket, __ATOMIC_SEQ_CST);
		}

		else if (secure_web_socket_message_is (data, size, SECURE_WS_RELAY_MESSAGE)) {
			struct CerverHttpWebSocket *first = __atomic_load_n (&secure_web_socket_first, __ATOMIC_SEQ_CST);
			if (first) (void) cerver_http_web_socket_send (first, type, data, size);
		}

		(void) cerver_http_web_socket_send (web_socket, type, data, size);
	}

}

static void secure_web_socket_close (
	struct CerverHttpWebSocket *web_socket, u16 code, const char *reason, size_t length
) {

	(void) reason;
	(void) length;

	struct CerverHttpWebSocket *expected = web_socket;
	(void) __atomic_compare_exchange_n (
		&secure_web_socket_first, &expected, NULL, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
	);

	__atomic_store_n (&secure_web_socket_close_code, (unsigned int) code, __ATOMIC_SEQ_CST);

	test_counter_add (&secure_web_socket_closes);

}

static const CerverHttpWebSocketHandlers secure_web_socket_handlers = {
	NULL, NULL, secure_web_socket_message, NULL,
	NULL, NULL, secure_web_socket_close, NULL, NULL
};

#pragma endregion

#pragma region server

// what a cerver of a test is made with
typedef struct SecureOptions {

	// the protocols of its handshake, NULL for the ones of a web cerver
	const char *alpn;
	// the milliseconds of its handshake, 0 for the default ones
	unsigned int handshake_timeout;
	// the seconds that a request has, 0 for the default ones
	unsigned int request_timeout;
	// the milliseconds that the sends of a response have, 0 for the default ones
	unsigned int send_timeout;
	// the connections that it keeps, 0 for the default ones
	unsigned int max_connections;
	// its event loops, 0 for the default ones
	unsigned int loops;
	// the milliseconds that it keeps an idle connection, 0 for the default ones
	unsigned int keep_alive_timeout;
	// its connections take any number of requests
	bool unlimited;

} SecureOptions;

typedef struct SecureServer {

	Cerver *cerver;
	u16 port;

	pthread_t thread;

} SecureServer;

static void *secure_server_thread (void *server_ptr) {

	SecureServer *server = (SecureServer *) server_ptr;

	test_check_start (cerver_start (server->cerver));

	return NULL;

}

// the endpoints that count their requests, in the event loop or in a thread of the pool
static void secure_counted_routes (CerverHttpGroup *group, const bool pool, const bool required) {

	test_check_ptr (group);

	CerverHttpEndpoint *endpoints[] = {
		cerver_http_group_get (group, "counted", secure_counted_handler),
		cerver_http_group_post (group, "counted", secure_counted_handler),
		cerver_http_group_post (group, "pieces", secure_counted_handler)
	};

	const unsigned int count = sizeof (endpoints) / sizeof (endpoints[0]);
	for (unsigned int index = 0; index < count; index++) {
		test_check_ptr (endpoints[index]);
		if (pool) cerver_http_endpoint_set_pool (endpoints[index], HTTP_POOL_DEFAULT_NAME);
		if (required) cerver_http_endpoint_set_client_certificate (endpoints[index], HTTP_CLIENT_CERTIFICATE_REQUIRED);
	}

	cerver_http_endpoint_set_body_streaming (endpoints[count - 1], true);

}

static void secure_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "secure");
	test_check_ptr (group);

	test_check_ptr (cerver_http_group_get (group, "thread", secure_thread_handler));
	test_check_ptr (cerver_http_group_get (group, "big", secure_big_handler));
	test_check_ptr (cerver_http_group_get (group, "file", secure_file_handler));
	test_check_ptr (cerver_http_group_get (group, "cut", secure_cut_handler));
	test_check_ptr (cerver_http_group_post (group, "upload", secure_thread_handler));
	test_check_ptr (cerver_http_group_get (group, "empty", secure_empty_handler));

	// the same handlers in a thread of the pool of the cerver: its loop encrypts what they write
	CerverHttpEndpoint *pool = cerver_http_group_get (group, "pool", secure_thread_handler);
	test_check_ptr (pool);
	cerver_http_endpoint_set_pool (pool, HTTP_POOL_DEFAULT_NAME);

	test_check_ptr (cerver_http_group_web_socket_add (group, "socket", &secure_web_socket_handlers));

	// the same handlers, in its loop, with pings that its client has a short time to answer
	CerverHttpEndpoint *ping_socket = cerver_http_group_web_socket_add (group, "ping/socket", &secure_web_socket_handlers);
	test_check_ptr (ping_socket);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_ping_milliseconds (
			cerver_http_endpoint_get_web_socket_settings (ping_socket), SECURE_WS_PING_INTERVAL, SECURE_WS_PONG_TIMEOUT
		), 0, NULL
	);

	// the same handlers, with a short time for each of its frames to leave
	CerverHttpEndpoint *slow_socket = cerver_http_group_web_socket_add (group, "slow/socket", &secure_web_socket_handlers);
	test_check_ptr (slow_socket);
	test_check_unsigned_eq (
		cerver_http_web_socket_settings_set_send_timeout_milliseconds (
			cerver_http_endpoint_get_web_socket_settings (slow_socket), SECURE_SEND_TIMEOUT
		), 0, NULL
	);

	// the same handlers in a thread of the pool of the cerver
	CerverHttpEndpoint *pool_socket = cerver_http_group_web_socket_add (group, "pool/socket", &secure_web_socket_handlers);
	test_check_ptr (pool_socket);
	cerver_http_endpoint_set_pool (pool_socket, HTTP_POOL_DEFAULT_NAME);

	test_check_ptr (cerver_http_group_get (group, "deferred", secure_deferred_handler));
	test_check_ptr (cerver_http_group_get (group, "stream", secure_deferred_stream_handler));
	test_check_ptr (cerver_http_group_get (group, "aborted", secure_aborted_handler));

	CerverHttpEndpoint *pool_big = cerver_http_group_get (group, "pool/big", secure_big_handler);
	test_check_ptr (pool_big);
	cerver_http_endpoint_set_pool (pool_big, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *pool_medium = cerver_http_group_get (group, "pool/medium", secure_medium_handler);
	test_check_ptr (pool_medium);
	cerver_http_endpoint_set_pool (pool_medium, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *pool_gate = cerver_http_group_get (group, "pool/gate", secure_gate_handler);
	test_check_ptr (pool_gate);
	cerver_http_endpoint_set_pool (pool_gate, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *pool_parts = cerver_http_group_get (group, "pool/parts", secure_parts_handler);
	test_check_ptr (pool_parts);
	cerver_http_endpoint_set_pool (pool_parts, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *pool_early = cerver_http_group_get (group, "pool/early", secure_early_handler);
	test_check_ptr (pool_early);
	cerver_http_endpoint_set_pool (pool_early, HTTP_POOL_DEFAULT_NAME);

	test_check_ptr (cerver_http_group_get (group, "gate", secure_loop_gate_handler));
	test_check_ptr (cerver_http_group_get (group, "behind", secure_behind_handler));
	test_check_ptr (cerver_http_group_get (group, "order", secure_order_handler));

	test_check_ptr (cerver_http_group_get (group, "tls", secure_tls_handler));

	test_check_ptr (cerver_http_group_get (group, "replay", secure_replay_handler));
	test_check_ptr (cerver_http_group_post (group, "replay", secure_replay_handler));

	// a certificate as its authentication, and next to another one, in the loop and in a thread of the pool
	CerverHttpEndpoint *certificate = cerver_http_group_get (group, "certificate", secure_tls_handler);
	test_check_ptr (certificate);
	cerver_http_endpoint_set_auth (certificate, HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);

	CerverHttpGroup *mutual = cerver_http_group_create (http_cerver, "mutual");
	test_check_ptr (mutual);
	cerver_http_group_set_client_certificate (mutual, HTTP_CLIENT_CERTIFICATE_REQUIRED);

	test_check_ptr (cerver_http_group_get (mutual, "loop", secure_tls_handler));
	test_check_ptr (cerver_http_group_post (mutual, "upload", secure_tls_handler));

	CerverHttpEndpoint *mutual_pool = cerver_http_group_get (mutual, "pool", secure_tls_handler);
	test_check_ptr (mutual_pool);
	cerver_http_endpoint_set_pool (mutual_pool, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *mutual_left = cerver_http_group_get (mutual, "left", secure_left_handler);
	test_check_ptr (mutual_left);
	cerver_http_endpoint_set_pool (mutual_left, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *mutual_open = cerver_http_group_get (mutual, "open", secure_tls_handler);
	test_check_ptr (mutual_open);
	cerver_http_endpoint_set_client_certificate (mutual_open, HTTP_CLIENT_CERTIFICATE_NONE);

	CerverHttpGroup *endpoints = cerver_http_group_create (http_cerver, "endpoints");
	test_check_ptr (endpoints);
	test_check_ptr (cerver_http_group_get (endpoints, "open", secure_counted_handler));

	// the certificate is asked by the group, by the one that has the group, and by each endpoint
	secure_counted_routes (cerver_http_group_subgroup_add (mutual, "events"), false, false);
	secure_counted_routes (cerver_http_group_subgroup_add (mutual, "threads"), true, false);
	secure_counted_routes (cerver_http_group_subgroup_add (endpoints, "events"), false, true);
	secure_counted_routes (cerver_http_group_subgroup_add (endpoints, "threads"), true, true);

}

// a web cerver with the certificate of the tests, whose handlers run in its event loops
// what the next cerver that starts has besides its options: it serves HTTP/2, and the ciphers of TLS 1.2 that it
// takes, NULL for the default ones. A test sets them right before it starts its cerver, and clears them after
static bool secure_http2 = false;
// the milliseconds that the next cerver waits for more bytes of a request, 0 for the default ones
static unsigned int secure_idle_timeout = 0;

// the relief of the pools is on and the send timeout is a default one, so a response has it again while its client takes it
static bool secure_renews = false;
// the next cerver asks its clients for a certificate, that they can have or not
static bool secure_client_verify = false;
// the next cerver takes early data
static bool secure_early_data = false;
// the next cerver has a second certificate, the one with a wildcard
static bool secure_wildcard = false;
// the next cerver keeps the sessions in its cache
static bool secure_cached = false;
// the next cerver has no TLS, and what it sets of https
static bool secure_clear = false;
static void (*secure_https_set) (CerverHttp *http_cerver) = NULL;
static const char *secure_ciphers12 = NULL;

// the cervers that were drained: one that was not keeps its memory, and the data of its application
static unsigned int secure_released = 0;

static void secure_release (void *released_ptr) {

	test_counter_add ((unsigned int *) released_ptr);

}

static SecureServer *secure_server_start (const SecureOptions *options) {

	SecureServer *server = (SecureServer *) calloc (1, sizeof (SecureServer));
	test_check_ptr (server);

	server->port = (u16) secure_port++;

	Cerver *cerver = cerver_create_web ("secure-cerver", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);

	cerver_set_thpool_n_threads (cerver, SECURE_THREADS);
	cerver_set_thpool_queue_size (cerver, SECURE_QUEUE_SIZE);
	cerver_set_drain_timeout (cerver, SECURE_DRAIN_TIMEOUT);

	if (options && options->max_connections) cerver_set_max_connections (cerver, options->max_connections);
	if (options && options->loops) cerver_set_io_threads (cerver, options->loops);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, secure_certificates.server_chain, secure_certificates.server_key),
		0, NULL
	);

	if (options && options->alpn) test_check_unsigned_eq (tls_settings_set_alpn (settings, options->alpn), 0, NULL);

	if (secure_ciphers12) test_check_unsigned_eq (tls_settings_set_ciphers (settings, secure_ciphers12, NULL), 0, NULL);

	if (options && options->handshake_timeout) {
		tls_settings_set_handshake_timeout_milliseconds (settings, options->handshake_timeout);
	}

	if (secure_cached) tls_settings_set_tickets (settings, false);

	if (secure_wildcard) {
		test_check_unsigned_eq (
			tls_settings_add_certificate (settings, secure_certificates.wildcard_chain, secure_certificates.wildcard_key),
			0, NULL
		);
	}

	if (secure_early_data) tls_settings_set_early_data (settings, SECURE_EARLY_DATA_SIZE);

	if (secure_client_verify) {
		test_check_unsigned_eq (tls_settings_set_ca (settings, secure_certificates.authority, NULL), 0, NULL);
		tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_OPTIONAL);
	}

	if (secure_clear) tls_settings_delete (settings);
	else test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);

	CerverHttp *http_cerver = cerver_http_get (cerver);

	cerver_http_set_not_found_handler (http_cerver);

	cerver_http_set_custom_data (http_cerver, &secure_released);
	cerver_http_set_delete_custom_data (http_cerver, secure_release);

	if (secure_idle_timeout) cerver_http_set_idle_timeout_milliseconds (http_cerver, secure_idle_timeout);

	if (secure_renews) {
		cerver->send_timeout = (u32) test_time_scale ();
		cerver_http_set_send_pressure_relief (http_cerver, true);
	}

	if (secure_http2) test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	// the client of a deferred response that expired is gone because of what the cerver did
	if (options && options->request_timeout) {
		cerver_http_set_request_timeout (http_cerver, options->request_timeout);
		cerver_http_set_half_close_is_gone (http_cerver, false);
	}

	if (options && options->send_timeout) {
		cerver_http_set_send_timeout_milliseconds (http_cerver, options->send_timeout);
	}

	if (options && options->keep_alive_timeout) {
		cerver_http_set_keep_alive_timeout_milliseconds (http_cerver, options->keep_alive_timeout);
	}

	if (options && options->unlimited) cerver_http_set_keep_alive_requests (http_cerver, 0);

	secure_routes (http_cerver);

	// the routes that cerver answers by itself ask for the certificate too
	if (secure_client_verify) {
		cerver_http_enable_admin_routes (http_cerver, true);
		cerver_http_enable_admin_routes_authentication (http_cerver, HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);

		HttpStaticPath *static_path = cerver_http_static_path_add (http_cerver, SECURE_STATIC_PATH);
		test_check_ptr (static_path);
		cerver_http_static_path_set_auth (static_path, HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);
	}

	if (secure_https_set) secure_https_set (http_cerver);

	server->cerver = cerver;

	test_check_int_eq (pthread_create (&server->thread, NULL, secure_server_thread, server), 0, NULL);

	return server;

}

static void secure_server_stop (SecureServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SECURE_STOP_TIMEOUT * test_time_scale ());

	const int result = pthread_timedjoin_np (server->thread, NULL, &deadline);
	if (result) (void) fprintf (stderr, "the cerver in port %u did not stop\n", (unsigned int) server->port);
	test_check_int_eq (result, 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

// the loops of the cerver: the thread that starts it publishes them when its ports already listen
static const EventLoopGroup *secure_server_loops (const SecureServer *server) {

	return __atomic_load_n (&server->cerver->event_loops, __ATOMIC_SEQ_CST);

}

// the connections that the loops of the cerver have
static unsigned int secure_server_connections (const SecureServer *server) {

	const EventLoopGroup *group = secure_server_loops (server);
	test_check_ptr (group);

	unsigned int connections = 0;
	for (unsigned int idx = 0; group && (idx < group->n_loops); idx++) {
		connections += event_loop_connections (group->loops[idx]);
	}

	return connections;

}

// the seconds since a time of the clock that never goes back
static double secure_seconds_since (const struct timespec *start) {

	struct timespec now;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) (now.tv_sec - start->tv_sec) + ((double) (now.tv_nsec - start->tv_nsec) / SECURE_NANOSECONDS);

}

// the wake ups that the backends of the loops of the cerver took. Only its loop writes the count of a backend,
// so it is read where the sanitizer of threads does not look
__attribute__ ((no_sanitize ("thread")))
static u64 secure_server_wakes (const SecureServer *server) {

	const EventLoopGroup *group = secure_server_loops (server);

	u64 wakes = 0;
	for (unsigned int idx = 0; group && (idx < group->n_loops); idx++) {
		wakes += group->loops[idx]->backend->stats.n_wakes;
	}

	return wakes;

}

// the sockets that the loops of the cerver accept from now on have a send buffer of these bytes, that does not
// grow: what a client does not read stays in its connection, not in its kernel. The loops wrote the sockets
// that they listen in when they started
__attribute__ ((no_sanitize ("thread")))
static void secure_server_send_buffer (const SecureServer *server, const int size) {

	const EventLoopGroup *group = secure_server_loops (server);
	unsigned int listens = 0;

	for (unsigned int idx = 0; group && (idx < group->n_loops); idx++) {
		const EventLoop *loop = group->loops[idx];

		for (unsigned int listen = 0; listen < loop->n_listens; listen++) {
			test_check_int_eq (
				setsockopt (loop->listens[listen].fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (size)), 0, NULL
			);

			listens += 1;
		}
	}

	// without its loops nothing changed, and the test that asked for it would prove nothing
	test_check_true (listens > 0);

}

// the connections that the loops of the cerver accepted and hold until one of theirs leaves its place
__attribute__ ((no_sanitize ("thread")))
static unsigned int secure_server_held (const SecureServer *server) {

	const EventLoopGroup *group = secure_server_loops (server);

	unsigned int held = 0;
	for (unsigned int idx = 0; group && (idx < group->n_loops); idx++) held += group->loops[idx]->n_held;

	return held;

}

// the loops of the cerver keep the memory of no connection that ended: one that is used after its end is seen
// by the sanitizer of addresses. Only its loop reads the limit, when a connection ends
__attribute__ ((no_sanitize ("thread")))
static void secure_server_recycle_none (const SecureServer *server) {

	const EventLoopGroup *group = secure_server_loops (server);

	for (unsigned int idx = 0; group && (idx < group->n_loops); idx++) group->loops[idx]->recycle_limit = 0;

}

// the seconds of a processor that the threads of the event loops of the process have used
static double secure_events_processor (void) {

	unsigned long ticks = 0;

	DIR *directory = opendir (SECURE_TASK_DIRECTORY);
	test_check_ptr (directory);

	const struct dirent *entry = directory ? readdir (directory) : NULL;
	while (entry) {
		char path[SECURE_TASK_PATH_SIZE];
		(void) snprintf (path, sizeof (path), "%s/%s/stat", SECURE_TASK_DIRECTORY, entry->d_name);

		char stat[SECURE_TASK_STAT_SIZE] = { 0 };

		FILE *file = (entry->d_name[0] != '.') ? fopen (path, "r") : NULL;
		if (file) {
			(void) !fgets (stat, sizeof (stat), file);

			(void) fclose (file);
		}

		// the name of a thread is between parentheses, and the rest of its fields follow the last one
		const char *name = strchr (stat, '(');
		const char *end = strrchr (stat, ')');

		if (name && end && !strncmp (name + 1, SECURE_EVENTS_THREAD, sizeof (SECURE_EVENTS_THREAD) - 1)) {
			unsigned long user = 0;
			unsigned long system = 0;

			if (sscanf (end + 1, SECURE_TASK_STAT_FORMAT, &user, &system) == SECURE_TASK_STAT_FIELDS) {
				ticks += user + system;
			}
		}

		entry = readdir (directory);
	}

	if (directory) (void) closedir (directory);

	return (double) ticks / (double) sysconf (_SC_CLK_TCK);

}

// the handshakes of the cerver that failed for a reason
static u64 secure_server_failures (const SecureServer *server, const TlsFailure failure) {

	TlsStats stats;
	(void) memset (&stats, 0, sizeof (stats));

	test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);

	return stats.failures[failure];

}

#pragma endregion

#pragma region client

// how the cerver ended a connection, as its client saw it
typedef enum SecureEnd {

	// its close_notify and then the end of the socket
	SECURE_END_CLOSED		= 0,
	// the end of the socket without a close_notify
	SECURE_END_TRUNCATED	= 1,
	// an alert, or records that the session did not take
	SECURE_END_FAILED		= 2,
	// the cerver did not end the connection in time
	SECURE_END_NEVER		= 3

} SecureEnd;

typedef struct SecureClient {

	int fd;
	RawTls *raw;

	// the plaintext that was read and not taken as a response yet
	char *plain;
	size_t length;

	// the cerver ended its side of the session with its close_notify, or the session failed
	bool closed;
	bool failed;
	// the socket ended
	bool ended;
	// the socket gave nothing in its timeout: the cerver did not end the connection
	bool timed_out;

} SecureClient;

// the head and the body of a response
typedef struct SecureAnswer {

	unsigned int status;
	const char *body;
	size_t body_length;

	// the bytes of the response in the plaintext of its client
	size_t size;

} SecureAnswer;

static int secure_connect (const u16 port) {

	int fd = -1;

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	(void) inet_pton (AF_INET, SECURE_ADDRESS, &address.sin_addr);

	for (unsigned int i = 0; (i < SECURE_CONNECT_RETRIES) && (fd < 0); i++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check (fd > -1, "socket () failed");

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;

			secure_pause ();
		}
	}

	test_check (fd > -1, "failed to connect to the test cerver");

	(void) sock_set_timeout (fd, SECURE_RECEIVE_TIMEOUT);

	return fd;

}

// a client that trusts the authority of the tests and asks for the name of the cerver; it offers the protocols
// that it is given, in the format of the wire, and no version of TLS after the one that it is given
static SecureClient *secure_client_create_version (
	const SecureServer *server, const unsigned char *alpn, const size_t alpn_size, const RawTlsVersion version
) {

	SecureClient *client = (SecureClient *) calloc (1, sizeof (SecureClient));
	test_check_ptr (client);

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));

	options.server_name = SECURE_SERVER_NAME;
	options.authority = secure_certificates.authority;
	options.alpn = alpn;
	options.alpn_size = (unsigned int) alpn_size;
	options.max_version = raw_tls_versions (version);

	client->raw = raw_tls_create (&options);
	test_check_ptr (client->raw);

	client->plain = (char *) malloc (SECURE_PLAIN_SIZE);
	test_check_ptr (client->plain);

	client->fd = secure_connect (server->port);

	return client;

}

static SecureClient *secure_client_create (
	const SecureServer *server, const unsigned char *alpn, const size_t alpn_size
) {

	return secure_client_create_version (server, alpn, alpn_size, RAW_TLS_VERSION_ANY);

}

static void secure_client_delete (SecureClient *client) {

	if (client->fd >= 0) (void) close (client->fd);

	raw_tls_delete (client->raw);

	free (client->plain);
	free (client);

}

// sends what the session of the client wrote, in one send for all of it
static void secure_client_flush (SecureClient *client) {

	char *records = (char *) malloc (SECURE_PLAIN_SIZE);
	test_check_ptr (records);

	size_t length = 0;
	size_t taken = 0;
	while ((taken = raw_tls_take (client->raw, records + length, SECURE_CHUNK_SIZE)) > 0) length += taken;

	size_t sent = 0;
	while (sent < length) {
		const ssize_t result = send (client->fd, records + sent, length - sent, MSG_NOSIGNAL);
		if (result <= 0) break;

		sent += (size_t) result;
	}

	free (records);

}

// gives the session of the client the next bytes of its socket
// returns false when the socket ended, or gave nothing in time
static bool secure_client_pump (SecureClient *client) {

	char chunk[SECURE_CHUNK_SIZE];

	const ssize_t received = recv (client->fd, chunk, sizeof (chunk), 0);
	if (received > 0) {
		if (!raw_tls_give (client->raw, chunk, (size_t) received)) client->failed = true;
	}

	else {
		client->ended = true;
		client->timed_out = (received < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK));
	}

	return received > 0;

}

// runs the handshake of the client until it ends. Its last flight is sent here, or is left in its session for
// who called to send it with something else
// returns the last step of the handshake
static RawTlsStep secure_client_handshake (SecureClient *client, const bool flush_last) {

	RawTlsStep step = raw_tls_handshake (client->raw);

	while ((step == RAW_TLS_STEP_READ) && !client->ended && !client->failed) {
		secure_client_flush (client);

		if (secure_client_pump (client)) step = raw_tls_handshake (client->raw);
	}

	if ((step == RAW_TLS_STEP_DONE) && flush_last) secure_client_flush (client);

	return step;

}

static SecureClient *secure_client_connect (const SecureServer *server) {

	SecureClient *client = secure_client_create (server, NULL, 0);

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, "the handshake did not end");

	return client;

}

// a record with a request stays in the session of the client, to leave with the ones after it
static void secure_client_write (SecureClient *client, const char *request) {

	test_check_int_eq (raw_tls_write (client->raw, request, strlen (request)), RAW_TLS_STEP_DONE, NULL);

}

static void secure_client_send (SecureClient *client, const char *request) {

	secure_client_write (client, request);

	secure_client_flush (client);

}

// decrypts what the session has into the plaintext of the client
static void secure_client_decrypt (SecureClient *client) {

	RawTlsStep step = RAW_TLS_STEP_DONE;

	while ((step == RAW_TLS_STEP_DONE) && (client->length < SECURE_PLAIN_SIZE)) {
		size_t read = 0;
		step = raw_tls_read (client->raw, client->plain + client->length, SECURE_PLAIN_SIZE - client->length, &read);

		client->length += read;
	}

	if (step == RAW_TLS_STEP_CLOSED) client->closed = true;
	if (step == RAW_TLS_STEP_FAILED) client->failed = true;

}

// the size of the response at the start of the plaintext of the client, 0 when it is not whole yet
static size_t secure_client_answer_size (const SecureClient *client, SecureAnswer *answer) {

	size_t size = 0;

	const size_t end_size = sizeof (SECURE_HEAD_END) - 1;

	const char *head_end = (client->length >= end_size) ?
		(const char *) memmem (client->plain, client->length, SECURE_HEAD_END, end_size) : NULL;

	if (head_end) {
		const size_t head_size = (size_t) (head_end - client->plain) + end_size;

		size_t body_length = 0;
		const char *length = (const char *) memmem (
			client->plain, head_size, SECURE_CONTENT_LENGTH, sizeof (SECURE_CONTENT_LENGTH) - 1
		);

		if (length) body_length = (size_t) strtoul (length + sizeof (SECURE_CONTENT_LENGTH) - 1, NULL, 10);

		if (client->length >= (head_size + body_length)) {
			// the plaintext of a client does not end with a zero
			char line[SECURE_STATUS_LINE_SIZE] = { 0 };
			(void) memcpy (line, client->plain, (head_size < (sizeof (line) - 1)) ? head_size : (sizeof (line) - 1));

			unsigned int status = 0;
			(void) sscanf (line, "HTTP/1.1 %u", &status);

			answer->status = status;
			answer->body = client->plain + head_size;
			answer->body_length = body_length;
			answer->size = head_size + body_length;

			size = answer->size;
		}
	}

	return size;

}

// reads the next response of the cerver, whole; its body is in the plaintext of the client until the next one
// is read
// returns false when the connection ended before it
static bool secure_client_answer (SecureClient *client, SecureAnswer *answer) {

	// the response before it is taken out
	if (answer->size && (answer->size <= client->length)) {
		(void) memmove (client->plain, client->plain + answer->size, client->length - answer->size);
		client->length -= answer->size;
	}

	(void) memset (answer, 0, sizeof (SecureAnswer));

	secure_client_decrypt (client);

	while (!secure_client_answer_size (client, answer) && !client->closed && !client->failed && !client->ended) {
		if (secure_client_pump (client)) secure_client_decrypt (client);
	}

	return answer->size > 0;

}

// reads what is left of the connection, until the cerver ends it
static SecureEnd secure_client_end (SecureClient *client) {

	secure_client_decrypt (client);

	while (!client->ended && !client->failed) {
		if (secure_client_pump (client)) secure_client_decrypt (client);
	}

	if (client->timed_out) return SECURE_END_NEVER;

	if (client->failed) return SECURE_END_FAILED;

	return client->closed ? SECURE_END_CLOSED : SECURE_END_TRUNCATED;

}

// a request whose response is the name of the thread that handled it
static void secure_client_thread (SecureClient *client, const char *request, const char *prefix) {

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_send (client, request);

	const bool answered = secure_client_answer (client, &answer);
	if (!answered) {
		(void) fprintf (
			stderr, "no response: ended %d, timed out %d, failed %d, closed %d, alert %d, %zu bytes\n",
			(int) client->ended, (int) client->timed_out, (int) client->failed, (int) client->closed,
			raw_tls_alert (client->raw), client->length
		);
	}

	test_check_true (answered);
	test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);
	test_check_true (answer.body_length >= strlen (prefix));
	if (answer.body_length >= strlen (prefix)) test_check_int_eq (memcmp (answer.body, prefix, strlen (prefix)), 0, NULL);

	// the next one starts after it
	(void) memmove (client->plain, client->plain + answer.size, client->length - answer.size);
	client->length -= answer.size;
	answer.size = 0;

}

#pragma endregion

#pragma region requests

// requests of a connection with TLS, one after the other: handled in the loop and in a thread of a pool, and the
// last one closes the connection, whose client reads the close_notify of the cerver after its response
static void test_secure_requests (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_thread (client, secure_pool_request, SECURE_POOL_THREAD);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_thread (client, secure_close_request, SECURE_EVENTS_THREAD);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "the cerver did not close its session");
	test_check_unsigned_eq ((unsigned int) client->length, 0, "bytes after the last response");

	secure_client_delete (client);

	secure_server_stop (server);

}

// the end of the handshake of a client and its first request in one segment: the cerver answers without
// anything else from its client, that is waiting for it
static void test_secure_handshake_with_request (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_create (server, NULL, 0);

	// its last flight stays in its session, and leaves with its request: the one of TLS 1.3, after which the
	// cerver sends nothing that its client waits for
	test_check_int_eq (secure_client_handshake (client, false), RAW_TLS_STEP_DONE, NULL);
	test_check_int_eq (raw_tls_version (client->raw), raw_tls_versions (RAW_TLS_VERSION_1_3), NULL);

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	// and with a request that a thread of a pool handles
	secure_client_delete (client);

	client = secure_client_create (server, NULL, 0);
	test_check_int_eq (secure_client_handshake (client, false), RAW_TLS_STEP_DONE, NULL);

	secure_client_thread (client, secure_pool_request, SECURE_POOL_THREAD);

	secure_client_delete (client);

	secure_server_stop (server);

}

// two requests in one record, and then three with the second one for a thread of a pool: the ones that the
// connection does not take at once stay in its TLS, and its loop gives them to it when it reads again
static void test_secure_pipeline (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));
	char pipeline[SECURE_CHUNK_SIZE];

	(void) snprintf (pipeline, sizeof (pipeline), "%s%s", secure_thread_request, secure_thread_request);
	secure_client_send (client, pipeline);

	for (unsigned int index = 0; index < 2; index++) {
		test_check_true (secure_client_answer (client, &answer));
		test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);
	}

	(void) snprintf (
		pipeline, sizeof (pipeline), "%s%s%s", secure_thread_request, secure_pool_request, secure_thread_request
	);
	secure_client_send (client, pipeline);

	const char *threads[] = { SECURE_EVENTS_THREAD, SECURE_POOL_THREAD, SECURE_EVENTS_THREAD };
	for (unsigned int index = 0; index < 3; index++) {
		test_check_true (secure_client_answer (client, &answer));
		test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);
		test_check_true (answer.body_length >= strlen (threads[index]));
		if (answer.body_length >= strlen (threads[index])) {
			test_check_int_eq (memcmp (answer.body, threads[index], strlen (threads[index])), 0, NULL);
		}
	}

	secure_client_delete (client);

	secure_server_stop (server);

}

// requests in records of their own that arrive in one read of the socket, the first one for a thread of a pool:
// the records after it stay in the TLS of the connection while the thread has its request, and its loop gives
// them to it when it reads again, without anything else from its client
static void test_secure_held (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_write (client, secure_pool_request);
	secure_client_write (client, secure_thread_request);
	secure_client_write (client, secure_pool_request);
	secure_client_write (client, secure_thread_request);
	secure_client_flush (client);

	const char *threads[] = { SECURE_POOL_THREAD, SECURE_EVENTS_THREAD, SECURE_POOL_THREAD, SECURE_EVENTS_THREAD };
	for (unsigned int index = 0; index < 4; index++) {
		test_check_true (secure_client_answer (client, &answer));
		test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);
		test_check_true (answer.body_length >= strlen (threads[index]));
		if (answer.body_length >= strlen (threads[index])) {
			test_check_int_eq (memcmp (answer.body, threads[index], strlen (threads[index])), 0, NULL);
		}
	}

	secure_client_delete (client);

	secure_server_stop (server);

}

// the first idle connection of each loop that has a block, and the blocks that the loops keep. Only a loop writes
// its own, so they are read where the sanitizer of threads does not look
__attribute__ ((no_sanitize ("thread")))
static unsigned int secure_server_idle_blocks (const SecureServer *server, unsigned int *kept) {

	const EventLoopGroup *group = secure_server_loops (server);

	unsigned int blocks = 0;
	*kept = 0;
	for (unsigned int idx = 0; group && (idx < group->n_loops); idx++) {
		const struct HttpConnection *connection = group->loops[idx]->idle_head;
		while (connection) {
			if (connection->tls && connection->tls->output.head) blocks += 1;
			connection = connection->idle_next;
		}

		if (group->loops[idx]->secure_blocks) *kept += group->loops[idx]->secure_blocks->n_blocks;
	}

	return blocks;

}

// the connections that are idle have no block for what they send: the loop has the few that they used
static void test_secure_idle_blocks (void) {

	const SecureOptions options = { NULL, 0, 0, 0, 0, 1, SECURE_IDLE_KEEP_ALIVE, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *clients[SECURE_IDLE_CLIENTS];
	for (unsigned int index = 0; index < SECURE_IDLE_CLIENTS; index++) {
		clients[index] = secure_client_connect (server);
		secure_client_thread (clients[index], secure_thread_request, SECURE_EVENTS_THREAD);
	}

	const struct timespec interval = { 0, SECURE_IDLE_INTERVAL };

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	unsigned int kept = 0;
	unsigned int blocks = SECURE_IDLE_CLIENTS;
	while (blocks && (secure_seconds_since (&start) < SECURE_IDLE_WAIT)) {
		(void) nanosleep (&interval, NULL);

		blocks = secure_server_idle_blocks (server, &kept);
	}

	test_check_unsigned_eq (blocks, 0, "an idle connection has a block");
	test_check_true (kept >= 1);
	test_check_true (kept <= TLS_BLOCKS_KEPT);
	test_check_unsigned_eq (secure_server_connections (server), SECURE_IDLE_CLIENTS, NULL);

	for (unsigned int index = 0; index < SECURE_IDLE_CLIENTS; index++) {
		secure_client_thread (clients[index], secure_pool_request, SECURE_POOL_THREAD);
		secure_client_delete (clients[index]);
	}

	secure_server_stop (server);

}

static void secure_body_check (const SecureAnswer *answer, const size_t size) {

	test_check_unsigned_eq (answer->status, SECURE_STATUS_OK, NULL);
	test_check_unsigned_eq ((unsigned int) answer->body_length, (unsigned int) size, NULL);

	bool equal = (answer->body_length == size);
	for (size_t index = 0; equal && (index < size); index++) equal = (answer->body[index] == secure_pattern (index));

	test_check (equal, "the body is not the one that the cerver sent");

}

// a response of many records, written by the loop and by a thread of a pool, and a file that the loop reads and
// encrypts: its client reads each byte, and the connection takes another request after each one
static void test_secure_bodies (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_send (client, secure_big_request);
	test_check_true (secure_client_answer (client, &answer));
	secure_body_check (&answer, SECURE_BIG_SIZE);

	secure_client_send (client, secure_big_pool_request);
	test_check_true (secure_client_answer (client, &answer));
	secure_body_check (&answer, SECURE_BIG_SIZE);

	secure_client_send (client, secure_file_request);
	test_check_true (secure_client_answer (client, &answer));
	secure_body_check (&answer, SECURE_FILE_SIZE);

	secure_client_send (client, secure_thread_request);
	test_check_true (secure_client_answer (client, &answer));
	test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);

	secure_client_delete (client);

	secure_server_stop (server);

}

// the next response of a client is the name of a thread
static void secure_client_answer_thread (SecureClient *client, SecureAnswer *answer, const char *prefix) {

	test_check_true (secure_client_answer (client, answer));
	test_check_unsigned_eq (answer->status, SECURE_STATUS_OK, NULL);
	test_check_true (answer->body_length >= strlen (prefix));
	if (answer->body_length >= strlen (prefix)) test_check_int_eq (memcmp (answer->body, prefix, strlen (prefix)), 0, NULL);

}

// a request that waits in the TLS of its connection while a thread of a pool has the one before it: the node of
// the connection is not in the queue of its loop and nothing else wakes it, so the loop sleeps until the thread
// returns; a loop whose node went back to its queue without anything to give would never sleep
static void test_secure_held_sleeps (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	__atomic_store_n (&secure_gate_open, false, __ATOMIC_SEQ_CST);
	const unsigned int handlers = __atomic_load_n (&secure_gate_count, __ATOMIC_SEQ_CST);

	// the node of the connection runs after the first response, gives the second request and the third one, and
	// leaves the fourth one in its TLS
	secure_client_write (client, secure_pool_request);
	secure_client_write (client, secure_thread_request);
	secure_client_write (client, secure_gate_request);
	secure_client_write (client, secure_thread_request);
	secure_client_flush (client);

	secure_client_answer_thread (client, &answer, SECURE_POOL_THREAD);
	secure_client_answer_thread (client, &answer, SECURE_EVENTS_THREAD);

	test_check_unsigned_eq (
		test_wait_counter (&secure_gate_count, handlers + 1, SECURE_DEFERRED_WAIT * test_time_scale ()),
		handlers + 1, NULL
	);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	const double before = secure_events_processor ();

	while (secure_seconds_since (&start) < SECURE_HELD_SECONDS) secure_pause ();

	const double used = secure_events_processor () - before;
	if (used >= SECURE_HELD_PROCESSOR) (void) fprintf (stderr, "\t\tthe loops used %.2f seconds of a processor\n", used);

	test_check (used < SECURE_HELD_PROCESSOR, "a loop did not sleep with plaintext held in a TLS");

	__atomic_store_n (&secure_gate_open, true, __ATOMIC_SEQ_CST);

	secure_client_answer_thread (client, &answer, SECURE_POOL_THREAD);
	secure_client_answer_thread (client, &answer, SECURE_EVENTS_THREAD);

	secure_client_delete (client);

	secure_server_stop (server);

}

// a request that waits in the TLS of its connection while its loop sends the large response of the one before
// it: when the response left, the loop gives its node to itself, from its own thread, and that does not wake its
// backend. No thread of a pool takes part, so the backends of the cerver take no wake up at all
static void test_secure_held_wakes (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	const u64 wakes = secure_server_wakes (server);

	for (unsigned int round = 0; round < SECURE_HELD_ROUNDS; round++) {
		secure_client_write (client, secure_big_request);
		secure_client_write (client, secure_thread_request);
		secure_client_flush (client);

		test_check_true (secure_client_answer (client, &answer));
		secure_body_check (&answer, SECURE_BIG_SIZE);

		secure_client_answer_thread (client, &answer, SECURE_EVENTS_THREAD);
	}

	test_check_unsigned_eq (
		(unsigned int) (secure_server_wakes (server) - wakes), 0, "the node of a connection woke the backend of its loop"
	);

	secure_client_delete (client);

	secure_server_stop (server);

}

#pragma endregion

#pragma region ends

// a client that speaks HTTP in the clear to a port with TLS is never answered in the clear: its handshake fails
// and its connection ends
static void test_secure_plaintext (void) {

	SecureServer *server = secure_server_start (NULL);

	const int fd = secure_connect (server->port);

	test_check_true (
		send (fd, secure_plain_request, sizeof (secure_plain_request) - 1, MSG_NOSIGNAL)
			== (ssize_t) (sizeof (secure_plain_request) - 1)
	);

	char answer[SECURE_CHUNK_SIZE];
	size_t length = 0;
	ssize_t received = 0;
	while ((received = recv (fd, answer + length, sizeof (answer) - length - 1, 0)) > 0) length += (size_t) received;

	test_check_true (received == 0);

	answer[length] = '\0';
	test_check_null_ptr (memmem (answer, length, "HTTP/", sizeof ("HTTP/") - 1));

	(void) close (fd);

	test_check_unsigned_eq ((unsigned int) secure_server_failures (server, TLS_FAILURE_PROTOCOL), 1, NULL);

	// the cerver goes on
	SecureClient *client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_stop (server);

}

// a client that connects and never speaks: its handshake ends at its deadline, without a byte for it, and it is
// counted
static void test_secure_handshake_timeout (void) {

	const SecureOptions options = { NULL, SECURE_HANDSHAKE_TIMEOUT, 0, 0, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	const int fd = secure_connect (server->port);

	char byte = 0;
	test_check_true (recv (fd, &byte, sizeof (byte), 0) == 0);

	(void) close (fd);

	test_check_unsigned_eq ((unsigned int) secure_server_failures (server, TLS_FAILURE_TIMEOUT), 1, NULL);

	secure_server_stop (server);

}

static double secure_server_connections_wait (const SecureServer *server, const unsigned int count);

// the hello of a client, the last flight of another one, and the request of one that ended its handshake, that arrive
// while their loop reads nothing for longer than their deadlines: they are read when it goes on, and are answered
static void test_secure_handshake_behind (void) {

	secure_idle_timeout = SECURE_HANDSHAKE_TIMEOUT * (unsigned int) test_time_scale ();
	const SecureOptions options = {
		NULL, SECURE_HANDSHAKE_TIMEOUT * (unsigned int) test_time_scale (), 0, 0, 0, 1, 0, false
	};
	SecureServer *server = secure_server_start (&options);
	secure_idle_timeout = 0;

	const unsigned int count = __atomic_load_n (&secure_behind_count, __ATOMIC_SEQ_CST);

	SecureClient *busy = secure_client_connect (server);
	SecureClient *asks = secure_client_connect (server);
	SecureClient *starts = secure_client_create (server, NULL, 0);

	// this one has the flight of the cerver, and its own one waits in its session
	SecureClient *ends = secure_client_create (server, NULL, 0);
	test_check_int_eq (secure_client_handshake (ends, false), RAW_TLS_STEP_DONE, "the handshake did not end");
	(void) secure_server_connections_wait (server, 4);

	__atomic_store_n (&secure_behind_loop, secure_server_loops (server)->loops[0], __ATOMIC_SEQ_CST);

	secure_client_send (busy, secure_behind_request);
	while (__atomic_load_n (&secure_behind_count, __ATOMIC_SEQ_CST) == count) secure_pause ();

	secure_client_send (asks, secure_thread_request);
	secure_client_flush (ends);
	test_check_int_eq (secure_client_handshake (starts, true), RAW_TLS_STEP_DONE, "the handshake did not end");

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));
	test_check_true (secure_client_answer (asks, &answer));
	test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);

	secure_client_thread (starts, secure_thread_request, "");
	secure_client_thread (ends, secure_thread_request, "");

	secure_client_delete (ends);
	secure_client_delete (starts);
	secure_client_delete (asks);
	secure_client_delete (busy);

	secure_server_stop (server);

}

// half of a request that comes with the end of a handshake is the start of it: with more bytes that its loop does not
// read in time it ends as always
static void test_secure_half_behind (void) {

	secure_idle_timeout = SECURE_HANDSHAKE_TIMEOUT * (unsigned int) test_time_scale ();
	const SecureOptions options = {
		NULL, SECURE_HANDSHAKE_TIMEOUT * (unsigned int) test_time_scale (), 0, 0, 0, 1, 0, false
	};
	SecureServer *server = secure_server_start (&options);
	secure_idle_timeout = 0;

	const unsigned int count = __atomic_load_n (&secure_behind_count, __ATOMIC_SEQ_CST);

	SecureClient *busy = secure_client_connect (server);
	SecureClient *half = secure_client_create (server, NULL, 0);
	test_check_int_eq (secure_client_handshake (half, false), RAW_TLS_STEP_DONE, "the handshake did not end");

	__atomic_store_n (&secure_behind_loop, secure_server_loops (server)->loops[0], __ATOMIC_SEQ_CST);

	// its last flight and the half are sent together, and they were read when a request after them is answered
	secure_client_send (half, "GET /secure/thread HTTP/1.1\r\nHost: ");
	secure_client_thread (busy, secure_thread_request, "");

	secure_client_send (busy, secure_behind_request);
	while (__atomic_load_n (&secure_behind_count, __ATOMIC_SEQ_CST) == count) secure_pause ();

	secure_client_send (half, "localhost\r\n\r\n");

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));
	const bool answered = secure_client_answer (half, &answer);
	test_check_true (!answered || (answer.status != SECURE_STATUS_OK));

	secure_client_delete (half);
	secure_client_delete (busy);

	secure_server_stop (server);

}

// a client that sends its hello a byte at a time: each byte is a read of its connection that goes on with its
// handshake, and none of them gives it more time. The handshake ends at its deadline, counted from its accept,
// long before its hello arrived whole
static void test_secure_handshake_trickle (void) {

	const SecureOptions options = { NULL, SECURE_HANDSHAKE_TIMEOUT, 0, 0, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	struct timespec start;

	// a client that was served and left: the loops of the cerver run, and their connections can be counted
	SecureClient *served = secure_client_connect (server);
	secure_client_delete (served);

	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	while (secure_server_connections (server) && (secure_seconds_since (&start) < SECURE_TRICKLE_WAIT)) secure_pause ();

	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

	SecureClient *client = secure_client_create (server, NULL, 0);

	test_check_int_eq (raw_tls_handshake (client->raw), RAW_TLS_STEP_READ, NULL);

	char hello[SECURE_CHUNK_SIZE];
	const size_t length = raw_tls_take (client->raw, hello, sizeof (hello));

	// more bytes than the ones that the test has the time to send
	test_check_true (length > SECURE_TRICKLE_HELLO_LEAST);

	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	while (!secure_server_connections (server) && (secure_seconds_since (&start) < SECURE_TRICKLE_WAIT)) secure_pause ();

	test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	const struct timespec interval = { 0, SECURE_TRICKLE_INTERVAL };

	size_t sent = 0;
	while (
		secure_server_connections (server) && (sent < length)
		&& (secure_seconds_since (&start) < SECURE_TRICKLE_WAIT)
	) {
		if (send (client->fd, hello + sent, 1, MSG_NOSIGNAL) == 1) sent += 1;

		(void) nanosleep (&interval, NULL);
	}

	if (secure_server_connections (server)) {
		(void) fprintf (
			stderr, "\t\tthe handshake is alive after %.2f seconds and %zu of %zu bytes\n",
			secure_seconds_since (&start), sent, length
		);
	}

	test_check_unsigned_eq (secure_server_connections (server), 0, "the bytes of a slow handshake gave it more time");
	test_check (sent > SECURE_TRICKLE_SENT_LEAST, "the handshake ended before its client was slow");
	test_check (sent < length, "the hello of the client arrived whole");

	test_check_unsigned_eq ((unsigned int) secure_server_failures (server, TLS_FAILURE_TIMEOUT), 1, NULL);

	secure_client_delete (client);

	secure_server_stop (server);

}

// a client that ends its session with its close_notify is answered with the one of the cerver, also after a
// request
static void test_secure_client_close (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	raw_tls_close (client->raw);
	secure_client_flush (client);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify for an idle client");

	secure_client_delete (client);

	client = secure_client_connect (server);

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	raw_tls_close (client->raw);
	secure_client_flush (client);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify after a request");

	secure_client_delete (client);

	// the end of its handshake and its close_notify in one segment, as a probe does: the tickets of the cerver
	// are being sent when its close_notify arrives, and the answer goes after them
	client = secure_client_create (server, NULL, 0);

	test_check_int_eq (secure_client_handshake (client, false), RAW_TLS_STEP_DONE, NULL);

	raw_tls_close (client->raw);
	secure_client_flush (client);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify for a client that only connects");

	secure_client_delete (client);

	// its request and its close_notify in one segment: the close_notify waits in the TLS of its connection while
	// its request is handled, so it is answered first, and then with the close_notify of the cerver
	client = secure_client_connect (server);

	secure_client_write (client, secure_thread_request);
	raw_tls_close (client->raw);
	secure_client_flush (client);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_answer_thread (client, &answer, SECURE_EVENTS_THREAD);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify after a request that came with one");

	secure_client_delete (client);

	secure_server_stop (server);

}

// a record that was not encrypted by the session of the client: the session of the cerver fails, its client gets
// its alert and no response, and the connection ends
static void test_secure_garbage (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	char record[SECURE_RECORD_HEADER_SIZE + SECURE_GARBAGE_SIZE];
	(void) memset (record, 'x', sizeof (record));
	record[0] = SECURE_RECORD_APPLICATION;
	record[1] = SECURE_RECORD_MAJOR;
	record[2] = SECURE_RECORD_MINOR;
	record[3] = 0;
	record[4] = SECURE_GARBAGE_SIZE;

	test_check_true (send (client->fd, record, sizeof (record), MSG_NOSIGNAL) == (ssize_t) sizeof (record));

	test_check_int_eq (secure_client_end (client), SECURE_END_FAILED, "no alert for a record that is garbage");
	test_check_int_eq (raw_tls_alert (client->raw), RAW_TLS_ALERT_BAD_RECORD, "what failed its client was not an alert");
	test_check_unsigned_eq ((unsigned int) client->length, 0, "a response after the garbage");

	secure_client_delete (client);

	// the cerver goes on
	client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_stop (server);

}

// a request that the parser rejects: the cerver answers, shuts its writes down and reads what
// its client still sends for a short time. What it reads then are records that nobody decrypts, and the end of
// its client ends the connection at once, not when that time passes
static void test_secure_linger (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_send (client, secure_rejected_request);

	test_check_true (secure_client_answer (client, &answer));
	test_check_true (answer.status >= SECURE_STATUS_REJECTED);

	// a part of the body that it promised, and its end
	secure_client_send (client, secure_thread_request);

	// the cerver still has the connection: it reads what its client sends
	test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	test_check_int_eq (shutdown (client->fd, SHUT_WR), 0, NULL);

	// its client sees the end of the writes of the cerver from its response: what tells that the connection
	// ended is its loop
	while (secure_server_connections (server) && (secure_seconds_since (&start) < SECURE_LINGER_WAIT)) secure_pause ();

	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

	// never scaled: past the second that the cerver reads for, the connection ends whoever reads its end
	test_check (
		secure_seconds_since (&start) < SECURE_LINGER_SECONDS, "the end of the client did not end the connection"
	);

	secure_client_delete (client);

	secure_server_stop (server);

}

// waits for the handler of a deferred request, and returns its context
static CerverHttpContext *secure_deferred_take (const unsigned int count) {

	test_check_unsigned_eq (
		test_wait_counter (&secure_deferred_count, count, SECURE_DEFERRED_WAIT * test_time_scale ()), count, NULL
	);

	secure_pause ();

	return __atomic_load_n (&secure_deferred_context, __ATOMIC_SEQ_CST);

}

// a deferred response that nobody completes before the request timeout loses its client. When nothing of it was
// written, its client is answered with a 503 through its TLS, with the close_notify of the cerver after it: a
// whole response, and never in the clear. What is written of the response afterwards fails
static void test_secure_deferred_unanswered (void) {

	const SecureOptions options = { NULL, 0, SECURE_REQUEST_TIMEOUT, 0, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *client = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	const unsigned int handlers = __atomic_load_n (&secure_deferred_count, __ATOMIC_SEQ_CST);

	secure_client_send (client, secure_deferred_request);

	CerverHttpContext *context = secure_deferred_take (handlers + 1);

	test_check_true (secure_client_answer (client, &answer));
	test_check_unsigned_eq (answer.status, SECURE_STATUS_UNAVAILABLE, NULL);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify after the 503");

	test_check_unsigned_eq (
		cerver_http_response_send_text (context, secure_deferred_body, sizeof (secure_deferred_body) - 1), 1, NULL
	);

	test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);

	secure_client_delete (client);

	// the one of a HEAD ends with its header
	client = secure_client_connect (server);
	secure_client_send (client, secure_deferred_head_request);
	context = secure_deferred_take (handlers + 2);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify after the 503 of a HEAD");

	const size_t status_size = sizeof (SECURE_HEAD_UNAVAILABLE) - 1;
	const size_t end_size = sizeof (SECURE_HEAD_END) - 1;
	test_check (
		(client->length > (status_size + end_size))
		&& !memcmp (client->plain, SECURE_HEAD_UNAVAILABLE, status_size)
		&& !memcmp (client->plain + client->length - end_size, SECURE_HEAD_END, end_size),
		"the 503 of a HEAD has a body"
	);

	test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);
	secure_client_delete (client);

	// the cerver goes on
	client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_stop (server);

}

// one whose response was started is cut: its client has the start of the response and then the end of the
// socket without a close_notify, so it knows that the response is not whole; it never gets a 503 inside it
static void test_secure_deferred_started (void) {

	const SecureOptions options = { NULL, 0, SECURE_REQUEST_TIMEOUT, 0, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *client = secure_client_connect (server);

	const unsigned int handlers = __atomic_load_n (&secure_deferred_count, __ATOMIC_SEQ_CST);

	secure_client_send (client, secure_stream_request);

	CerverHttpContext *context = secure_deferred_take (handlers + 1);

	test_check_int_eq (secure_client_end (client), SECURE_END_TRUNCATED, "a response that was cut ended as a whole one");

	test_check_true (client->length > 0);
	test_check_ptr (memmem (client->plain, client->length, SECURE_HEAD_OK, sizeof (SECURE_HEAD_OK) - 1));
	test_check_null_ptr (
		memmem (client->plain, client->length, SECURE_HEAD_UNAVAILABLE, sizeof (SECURE_HEAD_UNAVAILABLE) - 1)
	);

	test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);

	secure_client_delete (client);

	secure_server_stop (server);

}

// the client of a stream that its handler aborted knows that it is not whole: it has no last chunk or, without
// chunks, its session ends without a close_notify
static void test_secure_stream_aborted (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);
	secure_client_send (client, secure_aborted_request);
	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify for the chunks");
	test_check_ptr (memmem (client->plain, client->length, SECURE_HEAD_OK, sizeof (SECURE_HEAD_OK) - 1));
	test_check_null_ptr (memmem (client->plain, client->length, "0\r\n\r\n", 5));
	secure_client_delete (client);

	client = secure_client_connect (server);
	secure_client_send (client, secure_aborted_old_request);
	test_check_int_eq (secure_client_end (client), SECURE_END_TRUNCATED, "a cut body ended as a whole one");
	secure_client_delete (client);

	secure_server_stop (server);

}

// a client that asks for a large response and never reads it: what its socket does not take waits in the TLS of
// its connection, and the connection ends when the sends of its response pass their timeout, whoever wrote the
// response (the loop, or a thread of a pool that waits for its client)
static void secure_unread (const char *request, const int send_buffer) {

	const SecureOptions options = { NULL, 0, 0, SECURE_SEND_TIMEOUT, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	// the loops of the cerver listen once a client was answered
	SecureClient *client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	// its connection ends before the one that is counted
	struct timespec ended;
	(void) clock_gettime (CLOCK_MONOTONIC, &ended);
	while (secure_server_connections (server) && (secure_seconds_since (&ended) < SECURE_UNREAD_WAIT)) secure_pause ();

	if (send_buffer) secure_server_send_buffer (server, send_buffer);

	client = secure_client_connect (server);

	// its socket takes little of what it does not read
	const int size = SECURE_SLOW_BUFFER_SIZE;
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);

	secure_client_send (client, request);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	// the cerver has the connection while it waits for its client
	secure_pause ();
	test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

	while (secure_server_connections (server) && (secure_seconds_since (&start) < SECURE_UNREAD_WAIT)) secure_pause ();

	test_check_unsigned_eq (secure_server_connections (server), 0, "a client that does not read kept its connection");
	test_check_true (secure_seconds_since (&start) >= (SECURE_SEND_TIMEOUT / SECURE_MILLISECONDS / 2));

	// what its client reads afterwards is a response that was cut, never one that ended well
	test_check_true (secure_client_end (client) != SECURE_END_CLOSED);
	test_check_true (client->length < SECURE_BIG_SIZE);

	secure_client_delete (client);

	// the cerver goes on
	client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_stop (server);

}

static void test_secure_unread (void) {

	secure_unread (secure_big_request, 0);
	secure_unread (secure_big_pool_request, 0);

}

// the same when the thread of the pool returned: its response fits in the output of its connection, that waits
// in its loop for a send that its client never takes. The socket of the connection has a small send buffer, or
// its kernel would take the whole response and the connection would wait for its next request
static void test_secure_unread_returned (void) {

	secure_unread (secure_medium_request, SECURE_SLOW_BUFFER_SIZE);

}

// a cerver that stops and rejects, with a connection in its handshake and another one whose client does not read
// its response: the first one is cut at once and counted as a handshake that was refused, once; the second one
// ends when the sends of its response pass their timeout; and the loops of the cerver end
static void test_secure_stop_pending (void) {

	const SecureOptions options = { NULL, 0, 0, SECURE_SEND_TIMEOUT, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	// its client connects and says nothing
	const int silent = secure_connect (server->port);

	SecureClient *client = secure_client_connect (server);
	secure_client_send (client, secure_big_request);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	while ((secure_server_connections (server) < 2) && (secure_seconds_since (&start) < SECURE_REJECT_WAIT)) {
		secure_pause ();
	}

	test_check_unsigned_eq (secure_server_connections (server), 2, NULL);

	// the start of its response arrived: its connection is past its handshake and the stop finds it sending. A
	// cerver that is slow would still be in the handshake of this one, and would count two that it refused
	while (!client->length && !client->ended && !client->failed) {
		if (secure_client_pump (client)) secure_client_decrypt (client);
	}

	test_check (client->length > 0, "the response of the client that does not read did not start");

	test_check_unsigned_eq ((unsigned int) secure_server_failures (server, TLS_FAILURE_REJECTED), 0, NULL);

	const EventLoopGroup *group = secure_server_loops (server);
	for (unsigned int idx = 0; idx < group->n_loops; idx++) event_loop_stop (group->loops[idx], true);

	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	while (secure_server_connections (server) && (secure_seconds_since (&start) < SECURE_REJECT_WAIT)) secure_pause ();

	test_check_unsigned_eq (secure_server_connections (server), 0, "a cerver that rejects kept a connection");
	test_check_unsigned_eq ((unsigned int) secure_server_failures (server, TLS_FAILURE_REJECTED), 1, NULL);

	// the handshake was cut without a record, and the response without its end
	char byte = 0;
	test_check_true (recv (silent, &byte, sizeof (byte), 0) <= 0);
	test_check_true (secure_client_end (client) != SECURE_END_CLOSED);

	(void) close (silent);
	secure_client_delete (client);

	secure_server_stop (server);

}

// a connection that ends with its node in the queue of its loop. A cerver at its limit of connections holds a
// new one; a connection of it comes back from a pool with its response already sent and its next request in its
// TLS, so it waits idle with its node in the queue, and at the end of that same step the one that was held takes
// its place. The node ends the connection when it runs: its client reads its close_notify and no answer to its
// second request, the new connection is served, and the cerver is drained with its loop ended.
// A loop that comes back from a handler in another tick of its timers looks at its backend and takes its queue
// again before it places the one that it held: the node runs first and gives the second request, and the oldest
// idle connection gives its place later. The loop is kept inside a tick, and a round in which the tick passed
// anyway only says so
// returns true when the connection ended with its node in the queue
static bool secure_evicted_round (void) {

	const unsigned int released = __atomic_load_n (&secure_released, __ATOMIC_SEQ_CST);

	const SecureOptions options = { NULL, 0, 0, 0, SECURE_EVICT_CONNECTIONS, SECURE_EVICT_LOOPS, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *first = secure_client_connect (server);

	secure_server_recycle_none (server);

	SecureClient *second = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	__atomic_store_n (&secure_early_open, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&secure_loop_gate_open, false, __ATOMIC_SEQ_CST);
	const unsigned int early = __atomic_load_n (&secure_early_count, __ATOMIC_SEQ_CST);
	const unsigned int gates = __atomic_load_n (&secure_loop_gate_count, __ATOMIC_SEQ_CST);

	// its first response arrives whole while its thread still has its request, and its second request stays
	// in its TLS
	secure_client_write (first, secure_early_request);
	secure_client_write (first, secure_thread_request);
	secure_client_flush (first);

	secure_client_answer_thread (first, &answer, SECURE_POOL_THREAD);
	const size_t answered = answer.size;

	test_check_unsigned_eq (
		test_wait_counter (&secure_early_count, early + 1, SECURE_DEFERRED_WAIT * test_time_scale ()), early + 1, NULL
	);

	// the cerver is at its limit and none of its connections waits idle: the new one is held by its loop
	SecureClient *third = secure_client_create (server, NULL, 0);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	while (!secure_server_held (server) && (secure_seconds_since (&start) < SECURE_EVICT_WAIT)) secure_pause ();

	test_check_unsigned_eq (secure_server_held (server), 1, "the loop did not hold the connection over its limit");

	// the loop is kept in a handler while the thread of the pool gives the first connection back, for longer than
	// the pause of its accept, from the start of a tick of its timers
	while ((event_clock_milliseconds () % EVENT_WHEEL_TICK) >= SECURE_EVICT_PHASE) secure_pause ();

	secure_client_send (second, secure_loop_gate_request);

	test_check_unsigned_eq (
		test_wait_counter (&secure_loop_gate_count, gates + 1, SECURE_DEFERRED_WAIT * test_time_scale ()), gates + 1, NULL
	);

	__atomic_store_n (&secure_early_open, true, __ATOMIC_SEQ_CST);

	const struct timespec block = { 0, SECURE_EVICT_BLOCK };
	(void) nanosleep (&block, NULL);

	__atomic_store_n (&secure_loop_gate_open, true, __ATOMIC_SEQ_CST);

	(void) memset (&answer, 0, sizeof (SecureAnswer));
	secure_client_answer_thread (second, &answer, SECURE_EVENTS_THREAD);

	// the one that was held has the place of an idle one
	test_check_int_eq (secure_client_handshake (third, true), RAW_TLS_STEP_DONE, "the held connection was not placed");
	secure_client_thread (third, secure_thread_request, SECURE_EVENTS_THREAD);

	// the first one ends, or the answer to its second request arrives: its node ran before the place was taken
	while (!first->ended && !first->closed && !first->failed && (first->length == answered)) {
		if (secure_client_pump (first)) secure_client_decrypt (first);
	}

	const bool queued = (first->length == answered);

	// it ended whole, and its node gave its second request to nobody
	if (queued) {
		test_check_int_eq (
			secure_client_end (first), SECURE_END_CLOSED, "no close_notify for the connection that gave its place"
		);

		test_check (first->length == answered, "the node of a connection that ended gave its request");
	}

	secure_client_delete (first);
	secure_client_delete (second);
	secure_client_delete (third);

	secure_server_stop (server);

	// its teardown joined the loop and released the cerver
	test_check_unsigned_eq (
		__atomic_load_n (&secure_released, __ATOMIC_SEQ_CST), released + 1, "the cerver was not drained"
	);

	return queued;

}

static void test_secure_evicted_queued (void) {

	bool queued = false;
	for (unsigned int round = 0; !queued && (round < SECURE_EVICT_ROUNDS); round++) queued = secure_evicted_round ();

	test_check (queued, "no connection ended with its node in the queue of its loop");

}

// the same with a response that a thread of a pool writes in parts: each part that arrives goes on with the
// output of a connection that already waits for its socket, and the connection is still ended only once
static void test_secure_parts_unread (void) {

	secure_unread (secure_parts_request, 0);

}

// reads the socket of a client a few bytes at a time, with a pause after each read, until the body of a stream
// ends or its connection does
static void secure_client_read_slowly (SecureClient *client) {

	const size_t end_size = sizeof (SECURE_STREAM_END) - 1;
	const struct timespec interval = { 0, SECURE_SLOW_INTERVAL };

	char chunk[SECURE_SLOW_READ_SIZE];

	bool whole = false;
	while (!whole && !client->ended && !client->failed) {
		ssize_t received = 0;
		do {
			received = recv (client->fd, chunk, sizeof (chunk), 0);
		} while ((received < 0) && (errno == EINTR));

		if (received > 0) {
			if (!raw_tls_give (client->raw, chunk, (size_t) received)) client->failed = true;

			secure_client_decrypt (client);

			whole = (client->length >= end_size)
				&& !memcmp (client->plain + client->length - end_size, SECURE_STREAM_END, end_size);

			(void) nanosleep (&interval, NULL);
		}

		else {
			client->ended = true;
			client->timed_out = (received < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK));
		}
	}

}

// the body of a response that is a stream, in the plaintext of its client: the bytes of its pieces are the large
// body, in order
// returns the bytes of the body, and whether each one was the one that the cerver sent
static size_t secure_stream_body (const SecureClient *client, bool *equal) {

	size_t size = 0;

	*equal = true;

	const size_t end_size = sizeof (SECURE_HEAD_END) - 1;
	const char *end = client->plain + client->length;

	const char *head_end = (client->length >= end_size) ?
		(const char *) memmem (client->plain, client->length, SECURE_HEAD_END, end_size) : NULL;

	const char *piece = head_end ? (head_end + end_size) : end;

	size_t length = 1;
	while (length && (piece < end)) {
		char *data = NULL;
		length = (size_t) strtoul (piece, &data, SECURE_STREAM_BASE);

		data += SECURE_LINE_END_SIZE;

		if ((data + length + SECURE_LINE_END_SIZE) > end) length = 0;

		for (size_t index = 0; index < length; index++) {
			if (data[index] != secure_pattern (size + index)) *equal = false;
		}

		size += length;

		piece = data + length + SECURE_LINE_END_SIZE;
	}

	return size;

}

// the send timeouts that a client takes to read a response, and the ms between its reads
#define SECURE_RENEW_TIMES					4
#define SECURE_RENEW_PACE					10

// a client reads a large response for longer than its send timeout, with TLS: what its system confirms are its records
static void test_secure_renew (void) {

	secure_renews = true;
	SecureServer *server = secure_server_start (NULL);
	secure_renews = false;

	SecureClient *client = secure_client_connect (server);

	const int size = SECURE_SLOW_BUFFER_SIZE;
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);

	secure_client_send (client, secure_big_request);

	static char chunk[SECURE_PART_SIZE];

	const double scale = (double) test_time_scale ();
	const double start = test_wait_now ();

	size_t read = 0;
	while ((client->length < SECURE_BIG_SIZE) && !client->failed && !client->ended) {
		const size_t due = (size_t) (((test_wait_now () - start) / scale) * (double) (SECURE_BIG_SIZE / SECURE_RENEW_TIMES));

		if (due > read) {
			const size_t left = due - read;
			const ssize_t received = recv (client->fd, chunk, (left < sizeof (chunk)) ? left : sizeof (chunk), 0);

			if (received > 0) {
				read += (size_t) received;
				if (!raw_tls_give (client->raw, chunk, (size_t) received)) client->failed = true;
				secure_client_decrypt (client);
			}

			else client->ended = true;
		}

		else (void) usleep (SECURE_RENEW_PACE * 1000);
	}

	test_check (!client->failed && !client->ended, "the response of a client that takes it ended");
	test_check (((test_wait_now () - start) / scale) > (SECURE_RENEW_TIMES - 1), "the client did not take its time");

	secure_client_delete (client);

	secure_server_stop (server);

}

// a thread of a pool writes a large response in parts while its client reads it slowly: the socket of the
// connection is full most of the time, so its output stops and goes on many times, from the parts that arrive
// and from the sends that complete. Every byte arrives, in order, and the connection is used again
static void test_secure_parts_slow (void) {

	const SecureOptions options = { NULL, 0, 0, SECURE_SLOW_SEND_TIMEOUT, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *client = secure_client_connect (server);

	const int size = SECURE_SLOW_BUFFER_SIZE;
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);

	secure_client_send (client, secure_parts_request);

	secure_client_read_slowly (client);

	test_check (!client->failed, "the session of the client failed before the end of its stream");
	test_check (!client->timed_out, "the cerver stopped sending its stream");
	test_check (!client->ended, "the connection ended before its stream");

	bool equal = false;
	test_check_unsigned_eq ((unsigned int) secure_stream_body (client, &equal), (unsigned int) SECURE_BIG_SIZE, NULL);
	test_check (equal, "the body is not the one that the cerver sent");

	// the connection goes on
	client->length = 0;
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

	secure_client_delete (client);

	secure_server_stop (server);

}

// a frame of the cerver in the plaintext of a client
typedef struct SecureFrame {

	u8 opcode;
	bool fin;
	const u8 *payload;
	size_t size;

	// the bytes of the whole frame
	size_t length;

} SecureFrame;

static bool secure_client_update (SecureClient *client, const bool requested);

// writes a whole frame of a client, with its mask
// returns its size
static size_t secure_ws_write (u8 *buffer, const u8 opcode, const void *payload, const size_t size) {

	static const u8 mask[4] = { 0x37, 0xfa, 0x21, 0x3d };

	size_t length = 0;

	buffer[length++] = (u8) (0x80 | opcode);

	if (size < 126) {
		buffer[length++] = (u8) (0x80 | size);
	}

	else if (size <= 0xFFFF) {
		buffer[length++] = (u8) (0x80 | 126);
		buffer[length++] = (u8) (size >> 8);
		buffer[length++] = (u8) (size & 0xFF);
	}

	else {
		buffer[length++] = (u8) (0x80 | 127);
		for (int shift = 56; shift >= 0; shift -= 8) buffer[length++] = (u8) (((u64) size >> shift) & 0xFF);
	}

	(void) memcpy (buffer + length, mask, sizeof (mask));
	length += sizeof (mask);

	for (size_t idx = 0; idx < size; idx++) {
		buffer[length++] = (u8) (((const u8 *) payload)[idx] ^ mask[idx % sizeof (mask)]);
	}

	return length;

}

// sends a frame of a client over its TLS, in records of the most plaintext that one takes
static void secure_ws_send (SecureClient *client, const u8 opcode, const void *payload, const size_t size) {

	u8 *frame = (u8 *) malloc (size + SECURE_WS_HEADER_SIZE);
	test_check_ptr (frame);

	const size_t length = secure_ws_write (frame, opcode, payload, size);

	for (size_t offset = 0; offset < length; offset += SECURE_CHUNK_SIZE) {
		const size_t part = ((length - offset) < SECURE_CHUNK_SIZE) ? (length - offset) : SECURE_CHUNK_SIZE;

		test_check_int_eq (raw_tls_write (client->raw, frame + offset, part), RAW_TLS_STEP_DONE, NULL);

		secure_client_flush (client);
	}

	free (frame);

}

// the frame of the cerver at the start of the plaintext of the client
// returns false when it is not whole yet
static bool secure_ws_frame (const SecureClient *client, SecureFrame *frame) {

	const u8 *bytes = (const u8 *) client->plain;

	size_t header = 2;
	u64 size = (client->length >= header) ? (bytes[1] & 0x7F) : 0;

	if (size == 126) header = 4;
	else if (size == 127) header = 10;

	bool whole = (client->length >= header);
	if (whole && (header > 2)) {
		size = 0;
		for (size_t idx = 2; idx < header; idx++) size = (size << 8) | bytes[idx];
	}

	whole = whole && (client->length >= (header + size));
	if (whole) {
		frame->fin = (bytes[0] & 0x80) != 0;
		frame->opcode = bytes[0] & 0x0F;
		frame->payload = bytes + header;
		frame->size = (size_t) size;
		frame->length = header + (size_t) size;
	}

	return whole;

}

// reads until the next frame of the cerver is whole
// returns false when its connection ended before
static bool secure_ws_read_any (SecureClient *client, SecureFrame *frame) {

	secure_client_decrypt (client);

	while (!secure_ws_frame (client, frame) && !client->ended && !client->failed && !client->closed) {
		if (secure_client_pump (client)) secure_client_decrypt (client);
	}

	return secure_ws_frame (client, frame);

}

static void secure_ws_take (SecureClient *client, const SecureFrame *frame);
static void secure_ws_send (SecureClient *client, const u8 opcode, const void *payload, const size_t size);

// the next frame of the cerver that is not a ping: its pings are answered and taken out
// returns false when its connection ended before
static bool secure_ws_read (SecureClient *client, SecureFrame *frame) {

	bool read = secure_ws_read_any (client, frame);

	while (read && (frame->opcode == SECURE_WS_PING)) {
		secure_ws_send (client, SECURE_WS_PONG, frame->payload, frame->size);

		secure_ws_take (client, frame);

		read = secure_ws_read_any (client, frame);
	}

	return read;

}

// takes a frame out of the plaintext of the client
static void secure_ws_take (SecureClient *client, const SecureFrame *frame) {

	(void) memmove (client->plain, client->plain + frame->length, client->length - frame->length);
	client->length -= frame->length;

}

// the next frame of the cerver is this message
static void secure_ws_expect (SecureClient *client, const u8 opcode, const void *payload, const size_t size) {

	SecureFrame frame;
	(void) memset (&frame, 0, sizeof (SecureFrame));

	test_check (secure_ws_read (client, &frame), "the connection ended before a frame of the cerver");
	test_check_unsigned_eq (frame.opcode, opcode, NULL);
	test_check_true (frame.fin);
	test_check_unsigned_eq ((unsigned int) frame.size, (unsigned int) size, NULL);
	if (frame.size == size) test_check_int_eq (memcmp (frame.payload, payload, size), 0, NULL);

	secure_ws_take (client, &frame);

}

// the 101 of the cerver, taken out of the plaintext of the client: what follows it are frames
static void secure_ws_switched (SecureClient *client) {

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	test_check_true (secure_client_answer (client, &answer));
	test_check_unsigned_eq (answer.status, SECURE_STATUS_SWITCHING, NULL);

	if (answer.size && (answer.size <= client->length)) {
		(void) memmove (client->plain, client->plain + answer.size, client->length - answer.size);
		client->length -= answer.size;
	}

}

// a client of the cerver whose connection is a WebSocket over its TLS
static SecureClient *secure_ws_open (const SecureServer *server) {

	SecureClient *client = secure_client_connect (server);

	secure_client_send (client, secure_upgrade_request);

	secure_ws_switched (client);

	return client;

}

// the close of a client and its end: the close of the cerver answers it, and then its close_notify, before the
// end of its socket
static void secure_ws_close (SecureClient *client) {

	const u8 code[2] = { (u8) (SECURE_WS_CLOSE_NORMAL >> 8), (u8) (SECURE_WS_CLOSE_NORMAL & 0xFF) };

	secure_ws_send (client, SECURE_WS_CLOSE, code, sizeof (code));

	secure_ws_expect (client, SECURE_WS_CLOSE, code, sizeof (code));

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify after the close of the cerver");
	test_check_unsigned_eq ((unsigned int) client->length, 0, "something after the close of the cerver");

}

// the upgrade to a WebSocket of a connection with TLS: the 101 leaves through its TLS and the WebSocket goes on
// with the session of its request, in the same loop. A text and a binary message come back as they were sent, in
// records; the close of the client is answered, and after it the close_notify of the cerver, before the end of
// its socket; and the cerver goes on
static void test_secure_upgrade (void) {

	SecureServer *server = secure_server_start (NULL);

	const unsigned int messages = __atomic_load_n (&secure_web_socket_messages, __ATOMIC_SEQ_CST);

	SecureClient *client = secure_ws_open (server);

	static const char text[] = "wss";
	secure_ws_send (client, SECURE_WS_TEXT, text, sizeof (text) - 1);
	secure_ws_expect (client, SECURE_WS_TEXT, text, sizeof (text) - 1);

	// a length of two bytes
	u8 binary[SECURE_GARBAGE_SIZE << 4];
	for (size_t idx = 0; idx < sizeof (binary); idx++) binary[idx] = (u8) secure_pattern (idx);

	secure_ws_send (client, SECURE_WS_BINARY, binary, sizeof (binary));
	secure_ws_expect (client, SECURE_WS_BINARY, binary, sizeof (binary));

	test_check_unsigned_eq (__atomic_load_n (&secure_web_socket_messages, __ATOMIC_SEQ_CST), messages + 2, NULL);

	secure_ws_close (client);

	secure_client_delete (client);

	(void) secure_server_connections_wait (server, 0);
	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

	client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_stop (server);

}

// the first frames of a client that arrive with the request of its upgrade, in its record and in records of
// their own in the same read of its socket: they are the first ones of its WebSocket, as without TLS, also when
// the handlers of the endpoint run in a thread of a pool
static void secure_upgrade_frames (const SecureServer *server, const char *upgrade, const unsigned int records) {

	static const char first[] = "first";
	static const char second[] = "second";

	u8 frames[(SECURE_WS_HEADER_SIZE + sizeof (second)) * 2];
	const size_t half = secure_ws_write (frames, SECURE_WS_TEXT, first, sizeof (first) - 1);
	const size_t length = half + secure_ws_write (frames + half, SECURE_WS_TEXT, second, sizeof (second) - 1);

	SecureClient *client = secure_client_connect (server);

	char request[SECURE_CHUNK_SIZE];
	const size_t request_length = strlen (upgrade);
	(void) memcpy (request, upgrade, request_length);
	(void) memcpy (request + request_length, frames, length);

	// one record with everything, or the request in one and each frame in one more
	if (records == 1) {
		test_check_int_eq (raw_tls_write (client->raw, request, request_length + length), RAW_TLS_STEP_DONE, NULL);
	}

	else {
		test_check_int_eq (raw_tls_write (client->raw, request, request_length), RAW_TLS_STEP_DONE, NULL);
		test_check_int_eq (raw_tls_write (client->raw, frames, half), RAW_TLS_STEP_DONE, NULL);
		test_check_int_eq (raw_tls_write (client->raw, frames + half, length - half), RAW_TLS_STEP_DONE, NULL);
	}

	// all of it in one write of its socket
	secure_client_flush (client);

	secure_ws_switched (client);

	secure_ws_expect (client, SECURE_WS_TEXT, first, sizeof (first) - 1);
	secure_ws_expect (client, SECURE_WS_TEXT, second, sizeof (second) - 1);

	secure_ws_close (client);

	secure_client_delete (client);

}

static void test_secure_upgrade_frames (void) {

	SecureServer *server = secure_server_start (NULL);

	for (unsigned int records = 1; records <= 2; records++) {
		secure_upgrade_frames (server, secure_upgrade_request, records);
		secure_upgrade_frames (server, secure_pool_upgrade_request, records);
	}

	secure_server_stop (server);

}

// a message of many records in each way, the same bytes; and the close that the cerver starts: its close frame,
// the one of its client, and its close_notify before the end of its socket
static void test_secure_web_socket_large (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_ws_open (server);

	u8 *message = (u8 *) malloc (SECURE_WS_LARGE_SIZE);
	test_check_ptr (message);
	for (size_t idx = 0; idx < SECURE_WS_LARGE_SIZE; idx++) message[idx] = (u8) secure_pattern (idx);

	secure_ws_send (client, SECURE_WS_BINARY, message, SECURE_WS_LARGE_SIZE);
	secure_ws_expect (client, SECURE_WS_BINARY, message, SECURE_WS_LARGE_SIZE);

	free (message);

	secure_ws_send (client, SECURE_WS_TEXT, SECURE_WS_CLOSE_MESSAGE, sizeof (SECURE_WS_CLOSE_MESSAGE) - 1);

	const u8 code[2] = { (u8) (SECURE_WS_CLOSE_NORMAL >> 8), (u8) (SECURE_WS_CLOSE_NORMAL & 0xFF) };
	secure_ws_expect (client, SECURE_WS_CLOSE, code, sizeof (code));

	secure_ws_send (client, SECURE_WS_CLOSE, code, sizeof (code));

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify after the close of the cerver");
	test_check_unsigned_eq ((unsigned int) client->length, 0, "something after the close of the cerver");

	secure_client_delete (client);

	secure_server_stop (server);

}

// a record that is garbage in a WebSocket: its session fails, its client reads the alert and no frame, its
// connection ends and the cerver goes on
static void test_secure_web_socket_garbage (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_ws_open (server);

	char record[SECURE_RECORD_HEADER_SIZE + SECURE_GARBAGE_SIZE];
	(void) memset (record, 'x', sizeof (record));
	record[0] = SECURE_RECORD_APPLICATION;
	record[1] = SECURE_RECORD_MAJOR;
	record[2] = SECURE_RECORD_MINOR;
	record[3] = 0;
	record[4] = SECURE_GARBAGE_SIZE;

	test_check_true (send (client->fd, record, sizeof (record), MSG_NOSIGNAL) == (ssize_t) sizeof (record));

	test_check_int_eq (secure_client_end (client), SECURE_END_FAILED, "no alert for a record that is garbage");
	test_check_int_eq (raw_tls_alert (client->raw), RAW_TLS_ALERT_BAD_RECORD, "what failed its client was not an alert");
	test_check_unsigned_eq ((unsigned int) client->length, 0, "a frame after the garbage");

	secure_client_delete (client);

	(void) secure_server_connections_wait (server, 0);
	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

	client = secure_ws_open (server);
	secure_ws_close (client);
	secure_client_delete (client);

	secure_server_stop (server);

}

// waits until these many connections of WebSocket closed
static void secure_ws_closed_wait (const unsigned int closes) {

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	while (
		(__atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST) < closes)
		&& (secure_seconds_since (&start) < (SECURE_WS_CLOSE_WAIT * test_time_scale ()))
	) {
		secure_pause ();
	}

	test_check_unsigned_eq (__atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST), closes, NULL);

}

// a client that ends without a close frame: its socket without its close_notify, that its TLS tells as an end
// that was cut, and its close_notify alone, that the cerver answers with its own. Both are a connection that
// ended without its closing handshake, never one that failed
static void test_secure_web_socket_ends (void) {

	SecureServer *server = secure_server_start (NULL);

	unsigned int closes = __atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST);

	SecureClient *client = secure_ws_open (server);

	static const char text[] = "ends";
	secure_ws_send (client, SECURE_WS_TEXT, text, sizeof (text) - 1);
	secure_ws_expect (client, SECURE_WS_TEXT, text, sizeof (text) - 1);

	(void) shutdown (client->fd, SHUT_WR);

	secure_ws_closed_wait (++closes);
	test_check_unsigned_eq (
		__atomic_load_n (&secure_web_socket_close_code, __ATOMIC_SEQ_CST), SECURE_WS_CLOSE_ABNORMAL, NULL
	);

	// no frame was half sent: the cerver says its close_notify
	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify for a client that was cut");

	secure_client_delete (client);

	client = secure_ws_open (server);

	secure_ws_send (client, SECURE_WS_TEXT, text, sizeof (text) - 1);
	secure_ws_expect (client, SECURE_WS_TEXT, text, sizeof (text) - 1);

	raw_tls_close (client->raw);
	secure_client_flush (client);

	secure_ws_closed_wait (++closes);
	test_check_unsigned_eq (
		__atomic_load_n (&secure_web_socket_close_code, __ATOMIC_SEQ_CST), SECURE_WS_CLOSE_ABNORMAL, NULL
	);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify for the one of its client");

	secure_client_delete (client);

	secure_server_stop (server);

}

// the handlers of a WebSocket in a thread of a pool, with a message that takes long: while its job runs nothing
// is read, the records that arrived with it stay in the TLS of the connection, and they are handled after it,
// in their order, without anything else from its client
static void test_secure_web_socket_pool (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);
	secure_client_send (client, secure_pool_upgrade_request);
	secure_ws_switched (client);

	static const char *messages[] = { "slow-1", "slow-2", "slow-3", "fast" };
	const unsigned int count = sizeof (messages) / sizeof (messages[0]);

	// each one in its record, all of them in one write of the socket
	u8 frame[SECURE_WS_HEADER_SIZE + SECURE_WS_SMALL_SIZE];
	for (unsigned int idx = 0; idx < count; idx++) {
		const size_t length = secure_ws_write (frame, SECURE_WS_TEXT, messages[idx], strlen (messages[idx]));

		test_check_int_eq (raw_tls_write (client->raw, frame, length), RAW_TLS_STEP_DONE, NULL);
	}

	secure_client_flush (client);

	for (unsigned int idx = 0; idx < count; idx++) {
		secure_ws_expect (client, SECURE_WS_TEXT, messages[idx], strlen (messages[idx]));
	}

	secure_ws_close (client);

	secure_client_delete (client);

	secure_server_stop (server);

}

// a client that says everything at once: its messages, its close, the close_notify of its session and the end of its
// side. The answers of its messages and the close leave before its end is looked at, with the handlers in a thread
// of a pool, that still have its messages, and in the loop
static void test_secure_web_socket_ended (void) {

	SecureServer *server = secure_server_start (NULL);

	static const char *requests[] = { secure_pool_upgrade_request, secure_upgrade_request };
	static const char *messages[] = { "slow-1", "slow-2", "fast" };
	const unsigned int count = sizeof (messages) / sizeof (messages[0]);

	const u8 code[2] = { (u8) (SECURE_WS_CLOSE_NORMAL >> 8), (u8) (SECURE_WS_CLOSE_NORMAL & 0xFF) };

	for (unsigned int request = 0; request < (sizeof (requests) / sizeof (requests[0])); request++) {
		SecureClient *client = secure_client_connect (server);
		secure_client_send (client, requests[request]);
		secure_ws_switched (client);

		// in one record: the close is read with the messages, while their handlers have them
		u8 frames[(SECURE_WS_HEADER_SIZE + SECURE_WS_SMALL_SIZE) * SECURE_WS_ENDED_FRAMES];
		size_t length = 0;
		for (unsigned int idx = 0; idx < count; idx++) {
			length += secure_ws_write (frames + length, SECURE_WS_TEXT, messages[idx], strlen (messages[idx]));
		}

		length += secure_ws_write (frames + length, SECURE_WS_CLOSE, code, sizeof (code));
		test_check_int_eq (raw_tls_write (client->raw, frames, length), RAW_TLS_STEP_DONE, NULL);

		raw_tls_close (client->raw);
		secure_client_flush (client);
		(void) shutdown (client->fd, SHUT_WR);

		for (unsigned int idx = 0; idx < count; idx++) {
			secure_ws_expect (client, SECURE_WS_TEXT, messages[idx], strlen (messages[idx]));
		}

		secure_ws_expect (client, SECURE_WS_CLOSE, code, sizeof (code));

		test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify after the close of the cerver");

		secure_client_delete (client);
	}

	secure_server_stop (server);

}

// a client that updates its keys between its messages, and that asks its cerver to update its own: the
// WebSocket goes on with the session, and the update of the cerver leaves with its next frame
static void test_secure_web_socket_key_updates (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_ws_open (server);

	static const char text[] = "keys";

	for (unsigned int round = 0; round < 4; round++) {
		test_check_true (secure_client_update (client, (round % 2) != 0));

		secure_ws_send (client, SECURE_WS_TEXT, text, sizeof (text) - 1);
		secure_ws_expect (client, SECURE_WS_TEXT, text, sizeof (text) - 1);
	}

	secure_ws_close (client);

	secure_client_delete (client);

	secure_server_stop (server);

}

static void *secure_ws_stop_thread (void *server_ptr) {

	secure_server_stop ((SecureServer *) server_ptr);

	return NULL;

}

// a cerver that stops with a WebSocket over TLS: its client reads the close of a cerver that goes away, answers
// it, and reads the close_notify of the cerver before the end of its socket; and the cerver ends
static void test_secure_web_socket_drain (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_ws_open (server);

	static const char text[] = "drain";
	secure_ws_send (client, SECURE_WS_TEXT, text, sizeof (text) - 1);
	secure_ws_expect (client, SECURE_WS_TEXT, text, sizeof (text) - 1);

	pthread_t thread = 0;
	test_check_int_eq (pthread_create (&thread, NULL, secure_ws_stop_thread, server), 0, NULL);

	SecureFrame frame;
	(void) memset (&frame, 0, sizeof (SecureFrame));

	test_check (secure_ws_read (client, &frame), "no close of a cerver that stops");
	test_check_unsigned_eq (frame.opcode, SECURE_WS_CLOSE, NULL);
	test_check_true (frame.size >= 2);
	if (frame.size >= 2) {
		test_check_unsigned_eq (
			(unsigned int) ((frame.payload[0] << 8) | frame.payload[1]), SECURE_WS_CLOSE_GOING_AWAY, NULL
		);
	}

	secure_ws_take (client, &frame);

	const u8 code[2] = { (u8) (SECURE_WS_CLOSE_GOING_AWAY >> 8), (u8) (SECURE_WS_CLOSE_GOING_AWAY & 0xFF) };
	secure_ws_send (client, SECURE_WS_CLOSE, code, sizeof (code));

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify of a cerver that stops");

	secure_client_delete (client);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

}

// a WebSocket over TLS 1.2, and a client that asks to renegotiate: the alert with which the session of the
// cerver refuses is written while its records are read, with no frame to send, and it leaves by itself
static void test_secure_web_socket_renegotiation (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_create_version (server, NULL, 0, RAW_TLS_VERSION_1_2);

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	test_check_int_eq (raw_tls_version (client->raw), raw_tls_versions (RAW_TLS_VERSION_1_2), NULL);

	secure_client_send (client, secure_upgrade_request);
	secure_ws_switched (client);

	static const char text[] = "tls 1.2";
	secure_ws_send (client, SECURE_WS_TEXT, text, sizeof (text) - 1);
	secure_ws_expect (client, SECURE_WS_TEXT, text, sizeof (text) - 1);

	test_check_true (raw_tls_renegotiate (client->raw));
	test_check_int_eq (raw_tls_handshake (client->raw), RAW_TLS_STEP_READ, NULL);
	secure_client_flush (client);

	test_check (secure_client_pump (client), "the answer to a renegotiation did not leave by itself");
	test_check_int_eq (raw_tls_handshake (client->raw), RAW_TLS_STEP_FAILED, "the client renegotiated");

	secure_client_delete (client);

	// and the cerver goes on
	client = secure_ws_open (server);
	secure_ws_close (client);
	secure_client_delete (client);

	secure_server_stop (server);

}

// the handler of a message of a connection sends to another connection with TLS of the same loop, while the
// parser of the first one still reads the plaintext of its record in the buffer of the loop: both get their
// messages whole, the records of one are not written over the plaintext of the other
static void test_secure_web_socket_relay (void) {

	const SecureOptions options = { NULL, 0, 0, 0, 0, SECURE_BURST_LOOPS, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *first = secure_ws_open (server);
	secure_ws_send (first, SECURE_WS_TEXT, SECURE_WS_FIRST_MESSAGE, sizeof (SECURE_WS_FIRST_MESSAGE) - 1);
	secure_ws_expect (first, SECURE_WS_TEXT, SECURE_WS_FIRST_MESSAGE, sizeof (SECURE_WS_FIRST_MESSAGE) - 1);

	SecureClient *second = secure_ws_open (server);

	u8 *message = (u8 *) malloc (SECURE_WS_RELAY_SIZE);
	test_check_ptr (message);

	u8 *frame = (u8 *) malloc (SECURE_WS_RELAY_SIZE + SECURE_WS_HEADER_SIZE);
	test_check_ptr (frame);

	// all of them in the session of the client before any leaves: many records in each read of the cerver
	for (unsigned int round = 0; round < SECURE_WS_RELAY_COUNT; round++) {
		(void) memcpy (message, SECURE_WS_RELAY_MESSAGE, sizeof (SECURE_WS_RELAY_MESSAGE) - 1);
		for (size_t idx = sizeof (SECURE_WS_RELAY_MESSAGE) - 1; idx < SECURE_WS_RELAY_SIZE; idx++) {
			message[idx] = (u8) secure_pattern (idx + round);
		}

		const size_t length = secure_ws_write (frame, SECURE_WS_BINARY, message, SECURE_WS_RELAY_SIZE);
		for (size_t offset = 0; offset < length; offset += SECURE_CHUNK_SIZE) {
			const size_t part = ((length - offset) < SECURE_CHUNK_SIZE) ? (length - offset) : SECURE_CHUNK_SIZE;

			test_check_int_eq (raw_tls_write (second->raw, frame + offset, part), RAW_TLS_STEP_DONE, NULL);
		}
	}

	secure_client_flush (second);

	for (unsigned int round = 0; round < SECURE_WS_RELAY_COUNT; round++) {
		(void) memcpy (message, SECURE_WS_RELAY_MESSAGE, sizeof (SECURE_WS_RELAY_MESSAGE) - 1);
		for (size_t idx = sizeof (SECURE_WS_RELAY_MESSAGE) - 1; idx < SECURE_WS_RELAY_SIZE; idx++) {
			message[idx] = (u8) secure_pattern (idx + round);
		}

		secure_ws_expect (first, SECURE_WS_BINARY, message, SECURE_WS_RELAY_SIZE);
		secure_ws_expect (second, SECURE_WS_BINARY, message, SECURE_WS_RELAY_SIZE);
	}

	free (frame);
	free (message);

	secure_ws_close (second);
	secure_client_delete (second);

	secure_ws_close (first);
	secure_client_delete (first);

	secure_server_stop (server);

}

// more small frames in one record than the events that a connection tells in a turn of its loop: the turn ends
// where a frame does, what is left of the record waits for the next one, and all of them come back in order,
// while another client of the same loop is answered
static void test_secure_web_socket_small_frames (void) {

	const SecureOptions options = { NULL, 0, 0, 0, 0, SECURE_BURST_LOOPS, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *other = secure_client_connect (server);

	SecureClient *client = secure_ws_open (server);

	u8 frames[SECURE_WS_SMALL_FRAMES * (SECURE_WS_HEADER_SIZE + SECURE_WS_SMALL_SIZE)];
	size_t length = 0;

	for (unsigned int idx = 0; idx < SECURE_WS_SMALL_FRAMES; idx++) {
		char text[SECURE_WS_SMALL_SIZE] = { 0 };
		(void) snprintf (text, sizeof (text), "n%04u", idx);

		length += secure_ws_write (frames + length, SECURE_WS_TEXT, text, strlen (text));
	}

	test_check_true (length <= SECURE_CHUNK_SIZE);
	test_check_int_eq (raw_tls_write (client->raw, frames, length), RAW_TLS_STEP_DONE, NULL);
	secure_client_flush (client);

	secure_client_thread (other, secure_thread_request, SECURE_EVENTS_THREAD);

	for (unsigned int idx = 0; idx < SECURE_WS_SMALL_FRAMES; idx++) {
		char text[SECURE_WS_SMALL_SIZE] = { 0 };
		(void) snprintf (text, sizeof (text), "n%04u", idx);

		secure_ws_expect (client, SECURE_WS_TEXT, text, strlen (text));
	}

	secure_client_delete (other);

	secure_ws_close (client);
	secure_client_delete (client);

	secure_server_stop (server);

}

// many small messages that the cerver sends in one turn: each one gets there whole, and in its order
static void test_secure_web_socket_many (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_ws_open (server);

	secure_ws_send (client, SECURE_WS_TEXT, SECURE_WS_MANY_MESSAGE, strlen (SECURE_WS_MANY_MESSAGE));

	for (u32 number = 0; number < SECURE_WS_MANY_COUNT; number++) {
		secure_ws_expect (client, SECURE_WS_BINARY, &number, sizeof (u32));
	}

	// the message that asked for them comes back after all of them
	secure_ws_expect (client, SECURE_WS_TEXT, SECURE_WS_MANY_MESSAGE, strlen (SECURE_WS_MANY_MESSAGE));

	secure_ws_close (client);
	secure_client_delete (client);

	secure_server_stop (server);

}

// a client that does not read a frame of many blocks of the TLS of its connection: its socket takes some of
// them, the backend has the next one, and the frame passes the time that it has to leave. The connection ends
// without its closing handshake, its client reads a frame that was cut and no close_notify after it, that would
// hide the cut, and the block that the backend had is of its TLS until the backend ends
static void test_secure_web_socket_unread (void) {

	SecureServer *server = secure_server_start (NULL);

	// the loops of the cerver listen once a client was answered
	SecureClient *client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_send_buffer (server, SECURE_SLOW_BUFFER_SIZE);

	const unsigned int closes = __atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST);

	client = secure_client_connect (server);

	// its socket takes little of what it does not read
	const int size = SECURE_SLOW_BUFFER_SIZE;
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);

	secure_client_send (client, secure_slow_upgrade_request);
	secure_ws_switched (client);

	secure_ws_send (client, SECURE_WS_TEXT, SECURE_WS_FLOOD_MESSAGE, sizeof (SECURE_WS_FLOOD_MESSAGE) - 1);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	secure_ws_closed_wait (closes + 1);

	test_check_true (secure_seconds_since (&start) >= (SECURE_SEND_TIMEOUT / SECURE_MILLISECONDS / 2));
	test_check_unsigned_eq (
		__atomic_load_n (&secure_web_socket_close_code, __ATOMIC_SEQ_CST), SECURE_WS_CLOSE_ABNORMAL, NULL
	);

	// what its client reads afterwards is a frame that was cut, never an end that was told
	test_check_true (secure_client_end (client) != SECURE_END_CLOSED);
	test_check_true (client->length < SECURE_WS_FLOOD_SIZE);

	secure_client_delete (client);

	// the cerver goes on
	client = secure_ws_open (server);
	secure_ws_close (client);
	secure_client_delete (client);

	secure_server_stop (server);

}

// a client of the WebSocket whose frames have a short time, with small sockets: a frame of many blocks does not fit
static SecureClient *secure_ws_open_slow (const SecureServer *server) {

	SecureClient *client = secure_client_connect (server);

	const int size = SECURE_WS_HOLD_BUFFER;
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);

	secure_client_send (client, secure_slow_upgrade_request);
	secure_ws_switched (client);

	return client;

}

// the time of a frame over TLS does not count what its loop works: a handler that holds the loop for longer than
// the send timeout, right after a frame that does not fit in its socket, does not end the frame of a client that
// reads everything. The bytes that its socket took are the ones of the records of its session
static void test_secure_web_socket_frame_held (void) {

	const SecureOptions options = { NULL, 0, 0, 0, 0, 1, 0, false };
	SecureServer *server = secure_server_start (&options);

	// the loop of the cerver listens once a client was answered
	SecureClient *client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_send_buffer (server, SECURE_WS_HOLD_BUFFER);

	const unsigned int closes = __atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST);

	for (unsigned int round = 0; round < SECURE_WS_HOLD_ROUNDS; round++) {
		client = secure_ws_open_slow (server);

		secure_ws_send (client, SECURE_WS_TEXT, SECURE_WS_HOLD_MESSAGE, sizeof (SECURE_WS_HOLD_MESSAGE) - 1);

		secure_ws_expect (client, SECURE_WS_BINARY, secure_big_body, SECURE_WS_FLOOD_SIZE);
		secure_ws_expect (client, SECURE_WS_TEXT, SECURE_WS_HOLD_MESSAGE, sizeof (SECURE_WS_HOLD_MESSAGE) - 1);

		test_check_unsigned_eq (
			__atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST), closes + round,
			"the frame of a client that reads ended with its loop held"
		);

		secure_ws_close (client);
		secure_ws_closed_wait (closes + round + 1);

		secure_client_delete (client);
	}

	secure_server_stop (server);

}

// the same with a loop that is busy with the messages of another connection, that came together and take longer
// than the send timeout between all of them. It is only a guard: it can also pass when what the loop works is counted
static void test_secure_web_socket_frame_turns (void) {

	const SecureOptions options = { NULL, 0, 0, 0, 0, 1, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_send_buffer (server, SECURE_WS_HOLD_BUFFER);

	const unsigned int closes = __atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST);

	u8 frame[SECURE_WS_HEADER_SIZE + SECURE_CHUNK_SIZE];

	for (unsigned int round = 0; round < SECURE_WS_TURNS_ROUNDS; round++) {
		SecureClient *busy = secure_ws_open (server);
		client = secure_ws_open_slow (server);

		// its frame starts, and the messages of the other connection arrive behind it
		secure_ws_send (client, SECURE_WS_TEXT, SECURE_WS_FLOOD_MESSAGE, sizeof (SECURE_WS_FLOOD_MESSAGE) - 1);
		(void) usleep (SECURE_WS_TURNS_PAUSE);

		for (unsigned int idx = 0; idx < SECURE_WS_TURNS_MESSAGES; idx++) {
			const size_t length = secure_ws_write (
				frame, SECURE_WS_TEXT, SECURE_WS_SLOW_MESSAGE, sizeof (SECURE_WS_SLOW_MESSAGE) - 1
			);

			test_check_int_eq (raw_tls_write (busy->raw, frame, length), RAW_TLS_STEP_DONE, NULL);
		}

		secure_client_flush (busy);

		secure_ws_expect (client, SECURE_WS_BINARY, secure_big_body, SECURE_WS_FLOOD_SIZE);
		secure_ws_expect (client, SECURE_WS_TEXT, SECURE_WS_FLOOD_MESSAGE, sizeof (SECURE_WS_FLOOD_MESSAGE) - 1);

		test_check_unsigned_eq (
			__atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST), closes + (round * 2),
			"the frame of a client that reads ended with its loop busy"
		);

		for (unsigned int idx = 0; idx < SECURE_WS_TURNS_MESSAGES; idx++) {
			secure_ws_expect (busy, SECURE_WS_TEXT, SECURE_WS_SLOW_MESSAGE, sizeof (SECURE_WS_SLOW_MESSAGE) - 1);
		}

		secure_ws_close (client);
		secure_ws_close (busy);
		secure_ws_closed_wait (closes + ((round + 1) * 2));

		secure_client_delete (client);
		secure_client_delete (busy);
	}

	secure_server_stop (server);

}

// the pings of a cerver and the pongs of its client over the TLS of a WebSocket, and a pong that arrives behind
// many messages, in the same read of the socket, each one in its record, whose handlers take longer than the
// time that the pong had: the connection is not ended as one whose client did not answer, it closes with its
// handshake. This does not tell apart whether what its TLS holds stops that time: the first message that is read
// already says that its client is alive
static void test_secure_web_socket_pong_held (void) {

	SecureServer *server = secure_server_start (NULL);

	const unsigned int closes = __atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST);

	SecureClient *client = secure_client_connect (server);
	secure_client_send (client, secure_ping_upgrade_request);
	secure_ws_switched (client);

	// its client says nothing, and the cerver pings it
	SecureFrame ping;
	(void) memset (&ping, 0, sizeof (SecureFrame));

	test_check (secure_ws_read_any (client, &ping), "no ping for a client that says nothing");
	test_check_unsigned_eq (ping.opcode, SECURE_WS_PING, NULL);

	u8 frame[SECURE_WS_HEADER_SIZE + SECURE_CHUNK_SIZE];

	for (unsigned int idx = 0; idx < SECURE_WS_PONG_MESSAGES; idx++) {
		const size_t length = secure_ws_write (
			frame, SECURE_WS_TEXT, SECURE_WS_SLOW_MESSAGE, sizeof (SECURE_WS_SLOW_MESSAGE) - 1
		);

		test_check_int_eq (raw_tls_write (client->raw, frame, length), RAW_TLS_STEP_DONE, NULL);
	}

	test_check_true (ping.size <= 125);
	const size_t length = secure_ws_write (frame, SECURE_WS_PONG, ping.payload, ping.size);
	test_check_int_eq (raw_tls_write (client->raw, frame, length), RAW_TLS_STEP_DONE, NULL);

	secure_ws_take (client, &ping);

	// all of them in one write of its socket
	secure_client_flush (client);

	for (unsigned int idx = 0; idx < SECURE_WS_PONG_MESSAGES; idx++) {
		secure_ws_expect (client, SECURE_WS_TEXT, SECURE_WS_SLOW_MESSAGE, sizeof (SECURE_WS_SLOW_MESSAGE) - 1);
	}

	test_check_unsigned_eq (__atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST), closes, NULL);

	secure_ws_close (client);

	secure_ws_closed_wait (closes + 1);
	test_check_unsigned_eq (
		__atomic_load_n (&secure_web_socket_close_code, __ATOMIC_SEQ_CST), SECURE_WS_CLOSE_NORMAL, NULL
	);

	secure_client_delete (client);

	secure_server_stop (server);

}

// a connection that the application keeps, and gives back after its cerver was deleted. Its client did not read
// a frame of many blocks, so its TLS still held some of them when the connection ended, and what a TLS holds is
// counted in its cerver: its TLS ended in its loop, with its socket, while its cerver was there, and the last
// one that has the connection, in any thread, finds nothing of it left to delete
static void test_secure_web_socket_retained (void) {

	SecureServer *server = secure_server_start (NULL);

	// the loops of the cerver listen once a client was answered
	SecureClient *client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_send_buffer (server, SECURE_SLOW_BUFFER_SIZE);

	const unsigned int closes = __atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST);

	client = secure_client_connect (server);

	// its socket takes little of what it does not read
	const int size = SECURE_SLOW_BUFFER_SIZE;
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);

	secure_client_send (client, secure_slow_upgrade_request);
	secure_ws_switched (client);

	secure_ws_send (client, SECURE_WS_TEXT, SECURE_WS_RETAIN_MESSAGE, sizeof (SECURE_WS_RETAIN_MESSAGE) - 1);
	secure_ws_expect (client, SECURE_WS_TEXT, SECURE_WS_RETAIN_MESSAGE, sizeof (SECURE_WS_RETAIN_MESSAGE) - 1);

	struct CerverHttpWebSocket *retained = __atomic_load_n (&secure_web_socket_retained, __ATOMIC_SEQ_CST);
	test_check_ptr (retained);

	// its frame passes the time that it has to leave, with blocks of it in the TLS of the connection
	secure_ws_send (client, SECURE_WS_TEXT, SECURE_WS_FLOOD_MESSAGE, sizeof (SECURE_WS_FLOOD_MESSAGE) - 1);

	secure_ws_closed_wait (closes + 1);

	secure_client_delete (client);

	// the cerver is deleted here, with the counters of its TLS
	secure_server_stop (server);

	__atomic_store_n (&secure_web_socket_retained, NULL, __ATOMIC_SEQ_CST);
	cerver_http_web_socket_release (retained);

}

// a frame of HTTP/2 in the plaintext of a client
typedef struct SecureH2Frame {

	u8 type;
	u8 flags;
	u32 stream;
	const u8 *payload;
	size_t size;

	// the bytes of the whole frame
	size_t length;

} SecureH2Frame;

// writes a frame of HTTP/2
// returns its size
static size_t secure_h2_write (
	u8 *buffer, const u8 type, const u8 flags, const u32 stream, const void *payload, const size_t size
) {

	buffer[0] = (u8) ((size >> 16) & 0xFF);
	buffer[1] = (u8) ((size >> 8) & 0xFF);
	buffer[2] = (u8) (size & 0xFF);
	buffer[3] = type;
	buffer[4] = flags;
	buffer[5] = (u8) ((stream >> 24) & 0x7F);
	buffer[6] = (u8) ((stream >> 16) & 0xFF);
	buffer[7] = (u8) ((stream >> 8) & 0xFF);
	buffer[8] = (u8) (stream & 0xFF);

	if (size) (void) memcpy (buffer + SECURE_H2_HEADER_SIZE, payload, size);

	return SECURE_H2_HEADER_SIZE + size;

}

// a length of two bytes, of a frame or of a handshake
static size_t secure_wire_length (const u8 *bytes) {

	return ((size_t) bytes[0] << 8) | bytes[1];

}

// writes the HEADERS of a GET of a path, whole and with the end of its stream: fields of the static table, and
// its path and its authority as they are
// returns its size
static size_t secure_h2_get_host (u8 *buffer, const u32 stream, const char *path, const char *host) {

	u8 block[SECURE_H2_BODY_SIZE];
	size_t length = 0;

	block[length++] = SECURE_H2_FIELD_GET;
	block[length++] = SECURE_H2_FIELD_HTTPS;

	block[length++] = SECURE_H2_NAME_PATH;
	block[length++] = (u8) strlen (path);
	(void) memcpy (block + length, path, strlen (path));
	length += strlen (path);

	block[length++] = SECURE_H2_NAME_AUTHORITY;
	block[length++] = (u8) strlen (host);
	(void) memcpy (block + length, host, strlen (host));
	length += strlen (host);

	return secure_h2_write (
		buffer, SECURE_H2_HEADERS, SECURE_H2_END_STREAM | SECURE_H2_END_HEADERS, stream, block, length
	);

}

static size_t secure_h2_get (u8 *buffer, const u32 stream, const char *path) {

	return secure_h2_get_host (buffer, stream, path, SECURE_SERVER_NAME);

}

// writes what a client of HTTP/2 says first: its preface, its settings, and a GET of the endpoint that answers
// the name of its thread
// returns its size
static size_t secure_h2_hello (u8 *buffer) {

	size_t length = sizeof (SECURE_H2_PREFACE) - 1;
	(void) memcpy (buffer, SECURE_H2_PREFACE, length);

	length += secure_h2_write (buffer + length, SECURE_H2_SETTINGS, 0, 0, NULL, 0);
	length += secure_h2_get (buffer + length, SECURE_H2_STREAM, "/secure/thread");

	return length;

}

// the frame of the cerver at the start of the plaintext of the client
// returns false when it is not whole yet
static bool secure_h2_frame (const SecureClient *client, SecureH2Frame *frame) {

	const u8 *bytes = (const u8 *) client->plain;

	bool whole = (client->length >= SECURE_H2_HEADER_SIZE);
	if (whole) {
		const size_t size = ((size_t) bytes[0] << 16) | ((size_t) bytes[1] << 8) | (size_t) bytes[2];

		whole = (client->length >= (SECURE_H2_HEADER_SIZE + size));
		if (whole) {
			frame->type = bytes[3];
			frame->flags = bytes[4];
			frame->stream = (((u32) bytes[5] & 0x7F) << 24) | ((u32) bytes[6] << 16) | ((u32) bytes[7] << 8) | bytes[8];
			frame->payload = bytes + SECURE_H2_HEADER_SIZE;
			frame->size = size;
			frame->length = SECURE_H2_HEADER_SIZE + size;
		}
	}

	return whole;

}

// reads until the next frame of the cerver is whole
// returns false when its connection ended before
static bool secure_h2_read (SecureClient *client, SecureH2Frame *frame) {

	secure_client_decrypt (client);

	while (!secure_h2_frame (client, frame) && !client->ended && !client->failed && !client->closed) {
		if (secure_client_pump (client)) secure_client_decrypt (client);
	}

	return secure_h2_frame (client, frame);

}

static void secure_h2_take (SecureClient *client, const SecureH2Frame *frame) {

	(void) memmove (client->plain, client->plain + frame->length, client->length - frame->length);
	client->length -= frame->length;

}

// the response of a stream: its HEADERS and its DATA, until the end of the stream. The settings of the cerver
// are acknowledged, and the bytes of the acknowledgments are counted
// returns false when its connection ended before, or the cerver reset the stream or said that it goes away
static bool secure_h2_response (
	SecureClient *client, const u32 stream, char *body, const size_t size, size_t *length, size_t *acknowledged
) {

	bool headers = false;
	bool ended = false;
	bool gone = false;

	*length = 0;

	SecureH2Frame frame;
	(void) memset (&frame, 0, sizeof (SecureH2Frame));

	while (!ended && !gone && secure_h2_read (client, &frame)) {
		if ((frame.type == SECURE_H2_SETTINGS) && !(frame.flags & SECURE_H2_ACK)) {
			u8 acknowledgment[SECURE_H2_HEADER_SIZE];
			const size_t written = secure_h2_write (acknowledgment, SECURE_H2_SETTINGS, SECURE_H2_ACK, 0, NULL, 0);

			test_check_int_eq (raw_tls_write (client->raw, acknowledgment, written), RAW_TLS_STEP_DONE, NULL);
			secure_client_flush (client);

			if (acknowledged) *acknowledged += written;
		}

		else if ((frame.type == SECURE_H2_HEADERS) && (frame.stream == stream)) {
			headers = true;

			ended = (frame.flags & SECURE_H2_END_STREAM) != 0;
		}

		else if ((frame.type == SECURE_H2_DATA) && (frame.stream == stream)) {
			const size_t taken = ((*length + frame.size) <= size) ? frame.size : (size - *length);
			(void) memcpy (body + *length, frame.payload, taken);
			*length += taken;

			ended = (frame.flags & SECURE_H2_END_STREAM) != 0;

			// the window of its stream and the one of its connection are given back: a large body goes on
			if (frame.size) {
				const u8 increment[4] = {
					(u8) ((frame.size >> 24) & 0x7F), (u8) ((frame.size >> 16) & 0xFF),
					(u8) ((frame.size >> 8) & 0xFF), (u8) (frame.size & 0xFF)
				};

				u8 updates[(SECURE_H2_HEADER_SIZE + sizeof (increment)) * 2];
				size_t written = secure_h2_write (updates, SECURE_H2_WINDOW_UPDATE, 0, 0, increment, sizeof (increment));
				if (!ended) {
					written += secure_h2_write (
						updates + written, SECURE_H2_WINDOW_UPDATE, 0, stream, increment, sizeof (increment)
					);
				}

				test_check_int_eq (raw_tls_write (client->raw, updates, written), RAW_TLS_STEP_DONE, NULL);
				secure_client_flush (client);

				if (acknowledged) *acknowledged += written;
			}
		}

		else if (
			(frame.type == SECURE_H2_GOAWAY)
			|| ((frame.type == SECURE_H2_RST_STREAM) && (frame.stream == stream))
		) {
			gone = true;
		}

		secure_h2_take (client, &frame);
	}

	return headers && ended && !gone;

}

// a client whose handshake chose HTTP/2
static SecureClient *secure_h2_connect (const SecureServer *server, const RawTlsVersion version) {

	SecureClient *client = secure_client_create_version (
		server, secure_alpn_wire_both, sizeof (secure_alpn_wire_both), version
	);

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	test_check (raw_tls_alpn_is (client->raw, "h2"), "a cerver that serves HTTP/2 did not choose it in its handshake");

	return client;

}

// the answer to the GET of a client of HTTP/2 is the name of a thread of the event loops
static void secure_h2_answered (SecureClient *client, size_t *acknowledged) {

	char body[SECURE_H2_BODY_SIZE] = { 0 };
	size_t length = 0;

	test_check (
		secure_h2_response (client, SECURE_H2_STREAM, body, sizeof (body) - 1, &length, acknowledged),
		"a request of HTTP/2 over TLS was not answered"
	);

	test_check_true (length >= strlen (SECURE_EVENTS_THREAD));
	test_check_int_eq (memcmp (body, SECURE_EVENTS_THREAD, strlen (SECURE_EVENTS_THREAD)), 0, NULL);

}

static SecureServer *secure_h2_server_start (const SecureOptions *options) {

	secure_http2 = true;
	SecureServer *server = secure_server_start (options);
	secure_http2 = false;

	return server;

}

// a cerver that serves HTTP/2 offers it in its handshake, before HTTP/1.1, without protocols in its settings; a
// client that takes it is one of HTTP/2, over TLS 1.3 and over TLS 1.2: its preface, its settings and its request
// come in a record, its response comes in frames, and the bytes of its preface are counted with the ones of its
// frames. Its close_notify, with nothing of the connection half sent, is answered with the one of the cerver. A
// client that only takes HTTP/1.1 is served as before
static void test_secure_http2 (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	u8 hello[SECURE_CHUNK_SIZE];
	const size_t length = secure_h2_hello (hello);

	u64 received = CERVER_STATS_GET (server->cerver->stats->total_bytes_received);

	static const RawTlsVersion versions[] = { RAW_TLS_VERSION_1_3, RAW_TLS_VERSION_1_2 };
	for (unsigned int idx = 0; idx < (sizeof (versions) / sizeof (versions[0])); idx++) {
		SecureClient *client = secure_h2_connect (server, versions[idx]);

		test_check_int_eq (raw_tls_write (client->raw, hello, length), RAW_TLS_STEP_DONE, NULL);
		secure_client_flush (client);

		size_t acknowledged = 0;
		secure_h2_answered (client, &acknowledged);

		raw_tls_close (client->raw);
		secure_client_flush (client);

		test_check_int_eq (
			secure_client_end (client), SECURE_END_CLOSED, "no close_notify for the one of a client of HTTP/2"
		);

		secure_client_delete (client);

		(void) secure_server_connections_wait (server, 0);
		test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

		received += length + acknowledged;
		test_check_unsigned_eq (
			(unsigned int) CERVER_STATS_GET (server->cerver->stats->total_bytes_received), (unsigned int) received,
			"the bytes of a client of HTTP/2 over TLS were not all counted"
		);
	}

	SecureClient *client = secure_client_create (server, secure_alpn_wire_http1, sizeof (secure_alpn_wire_http1));

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	test_check_true (raw_tls_alpn_is (client->raw, "http/1.1"));

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	secure_client_delete (client);

	secure_server_stop (server);

}

// the preface of a client of HTTP/2 in two records, and its preface, its settings and its request each one in a
// record, all of them in one write of its socket: what follows the preface in a read are its frames
static void test_secure_http2_preface (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	u8 hello[SECURE_CHUNK_SIZE];
	const size_t length = secure_h2_hello (hello);

	const size_t preface = sizeof (SECURE_H2_PREFACE) - 1;

	for (unsigned int form = 0; form < 2; form++) {
		SecureClient *client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);

		if (!form) {
			test_check_int_eq (raw_tls_write (client->raw, hello, preface / 2), RAW_TLS_STEP_DONE, NULL);
			test_check_int_eq (
				raw_tls_write (client->raw, hello + (preface / 2), length - (preface / 2)), RAW_TLS_STEP_DONE, NULL
			);
		}

		else {
			test_check_int_eq (raw_tls_write (client->raw, hello, preface), RAW_TLS_STEP_DONE, NULL);
			test_check_int_eq (
				raw_tls_write (client->raw, hello + preface, SECURE_H2_HEADER_SIZE), RAW_TLS_STEP_DONE, NULL
			);
			test_check_int_eq (
				raw_tls_write (
					client->raw, hello + preface + SECURE_H2_HEADER_SIZE, length - preface - SECURE_H2_HEADER_SIZE
				), RAW_TLS_STEP_DONE, NULL
			);
		}

		secure_client_flush (client);

		secure_h2_answered (client, NULL);

		secure_client_delete (client);
	}

	secure_server_stop (server);

}

// a client whose handshake chose HTTP/2 and that speaks HTTP/1.1: the cerver tells it that it broke the protocol
// and goes away, in frames. It is never answered as one of HTTP/1.1
static void test_secure_http2_invalid (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	SecureClient *client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);

	secure_client_send (client, secure_thread_request);

	bool gone = false;
	unsigned int error = 0;

	SecureH2Frame frame;
	(void) memset (&frame, 0, sizeof (SecureH2Frame));

	while (!gone && secure_h2_read (client, &frame)) {
		if ((frame.type == SECURE_H2_GOAWAY) && (frame.size >= 8)) {
			gone = true;
			error = ((unsigned int) frame.payload[4] << 24) | ((unsigned int) frame.payload[5] << 16)
				| ((unsigned int) frame.payload[6] << 8) | frame.payload[7];
		}

		// before it, only what a cerver says of its connection (its settings, its window): never a response
		else {
			test_check (!frame.stream, "a frame of a stream for a client that sent no request of HTTP/2");
		}

		secure_h2_take (client, &frame);
	}

	test_check (gone, "a client of HTTP/2 that spoke HTTP/1.1 was not told to go away");
	test_check_unsigned_eq (error, SECURE_H2_PROTOCOL_ERROR, NULL);

	(void) secure_client_end (client);
	test_check_unsigned_eq ((unsigned int) client->length, 0, "something after the frame of a cerver that goes away");

	secure_client_delete (client);

	secure_server_stop (server);

}

// a port with TLS never speaks HTTP/2 without its handshake choosing it: a client whose handshake chose HTTP/1.1,
// and one that chose nothing, that send the preface of HTTP/2 with a request, are answered as clients of
// HTTP/1.1 whose request is not valid, with a response of HTTP/1.1 and never with frames; and the preface without
// TLS is not a handshake
static void test_secure_http2_not_guessed (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	u8 hello[SECURE_CHUNK_SIZE];
	const size_t length = secure_h2_hello (hello);

	for (unsigned int form = 0; form < 2; form++) {
		SecureClient *client = form ?
			secure_client_create (server, NULL, 0)
			: secure_client_create (server, secure_alpn_wire_http1, sizeof (secure_alpn_wire_http1));

		test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
		test_check_false (raw_tls_alpn_is (client->raw, "h2"));

		test_check_int_eq (raw_tls_write (client->raw, hello, length), RAW_TLS_STEP_DONE, NULL);
		secure_client_flush (client);

		SecureAnswer answer;
		(void) memset (&answer, 0, sizeof (SecureAnswer));

		test_check (secure_client_answer (client, &answer), "no response of HTTP/1.1 for the preface of HTTP/2");
		test_check_true (answer.status >= SECURE_STATUS_REJECTED);
		test_check_int_eq (memcmp (client->plain, SECURE_H1_VERSION, sizeof (SECURE_H1_VERSION) - 1), 0, NULL);

		secure_client_delete (client);
	}

	// without TLS: its first bytes are not a record
	const int fd = secure_connect (server->port);
	test_check_true (send (fd, hello, length, MSG_NOSIGNAL) == (ssize_t) length);

	char answer[SECURE_H2_BODY_SIZE] = { 0 };
	const ssize_t received = recv (fd, answer, sizeof (answer) - 1, 0);

	// its alert, or the end of its socket: never a frame nor a response
	test_check_true ((received <= 0) || (answer[0] == SECURE_RECORD_ALERT));

	(void) close (fd);

	secure_server_stop (server);

}

// sends what a client of HTTP/2 says first, with a GET of a path in its first stream
static void secure_h2_begin (SecureClient *client, const char *path) {

	u8 hello[SECURE_CHUNK_SIZE];

	size_t length = sizeof (SECURE_H2_PREFACE) - 1;
	(void) memcpy (hello, SECURE_H2_PREFACE, length);

	length += secure_h2_write (hello + length, SECURE_H2_SETTINGS, 0, 0, NULL, 0);
	length += secure_h2_get (hello + length, SECURE_H2_STREAM, path);

	test_check_int_eq (raw_tls_write (client->raw, hello, length), RAW_TLS_STEP_DONE, NULL);
	secure_client_flush (client);

}

// the body of a response of HTTP/2 is the start of the pattern of the tests, these many bytes
static void secure_h2_body (SecureClient *client, const u32 stream, const size_t size) {

	char *body = (char *) malloc (size + 1);
	test_check_ptr (body);

	size_t length = 0;
	test_check (
		secure_h2_response (client, stream, body, size + 1, &length, NULL),
		"a request of HTTP/2 over TLS was not answered"
	);

	test_check_unsigned_eq ((unsigned int) length, (unsigned int) size, NULL);

	bool equal = (length == size);
	for (size_t index = 0; equal && (index < size); index++) equal = (body[index] == secure_pattern (index));

	test_check (equal, "the body is not the one that the cerver sent");

	free (body);

}

// responses of many records over streams of HTTP/2: a body of many frames of DATA, that goes on as its client
// gives back its windows, written by its loop; the same one in the next stream of the connection; and a file,
// whose bytes are read and encrypted by the loop, never given to the socket as they are
static void test_secure_http2_bodies (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	SecureClient *client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);

	secure_h2_begin (client, "/secure/big");
	secure_h2_body (client, SECURE_H2_STREAM, SECURE_BIG_SIZE);

	u8 request[SECURE_CHUNK_SIZE];
	size_t length = secure_h2_get (request, SECURE_H2_STREAM + 2, "/secure/big");
	test_check_int_eq (raw_tls_write (client->raw, request, length), RAW_TLS_STEP_DONE, NULL);
	secure_client_flush (client);

	secure_h2_body (client, SECURE_H2_STREAM + 2, SECURE_BIG_SIZE);

	length = secure_h2_get (request, SECURE_H2_STREAM + 4, "/secure/file");
	test_check_int_eq (raw_tls_write (client->raw, request, length), RAW_TLS_STEP_DONE, NULL);
	secure_client_flush (client);

	secure_h2_body (client, SECURE_H2_STREAM + 4, SECURE_FILE_SIZE);

	raw_tls_close (client->raw);
	secure_client_flush (client);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify for the one of its client");

	secure_client_delete (client);

	secure_server_stop (server);

}

// a client of HTTP/2 that updates its keys between its streams, and a record that is garbage after them: its
// streams are served with the new keys, the garbage fails its session with its alert, and the cerver goes on
static void test_secure_http2_records (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	SecureClient *client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);

	secure_h2_begin (client, "/secure/thread");
	secure_h2_answered (client, NULL);

	test_check_true (secure_client_update (client, true));

	u8 request[SECURE_CHUNK_SIZE];
	const size_t length = secure_h2_get (request, SECURE_H2_STREAM + 2, "/secure/big");
	test_check_int_eq (raw_tls_write (client->raw, request, length), RAW_TLS_STEP_DONE, NULL);
	secure_client_flush (client);

	secure_h2_body (client, SECURE_H2_STREAM + 2, SECURE_BIG_SIZE);

	char record[SECURE_RECORD_HEADER_SIZE + SECURE_GARBAGE_SIZE];
	(void) memset (record, 'x', sizeof (record));
	record[0] = SECURE_RECORD_APPLICATION;
	record[1] = SECURE_RECORD_MAJOR;
	record[2] = SECURE_RECORD_MINOR;
	record[3] = 0;
	record[4] = SECURE_GARBAGE_SIZE;

	test_check_true (send (client->fd, record, sizeof (record), MSG_NOSIGNAL) == (ssize_t) sizeof (record));

	test_check_int_eq (secure_client_end (client), SECURE_END_FAILED, "no alert for a record that is garbage");
	test_check_int_eq (raw_tls_alert (client->raw), RAW_TLS_ALERT_BAD_RECORD, "what failed its client was not an alert");

	secure_client_delete (client);

	(void) secure_server_connections_wait (server, 0);
	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

	client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);
	secure_h2_begin (client, "/secure/thread");
	secure_h2_answered (client, NULL);
	secure_client_delete (client);

	secure_server_stop (server);

}

static void *secure_h2_stop_thread (void *server_ptr) {

	secure_server_stop ((SecureServer *) server_ptr);

	return NULL;

}

// a cerver that stops with a connection of HTTP/2 over TLS that is at rest: its client is told that the cerver
// goes away, without an error, in a frame; after it comes the close_notify of the cerver, before the end of its
// socket; and the cerver ends
static void test_secure_http2_drain (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	SecureClient *client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);

	secure_h2_begin (client, "/secure/thread");
	secure_h2_answered (client, NULL);

	pthread_t thread = 0;
	test_check_int_eq (pthread_create (&thread, NULL, secure_h2_stop_thread, server), 0, NULL);

	bool gone = false;
	unsigned int error = SECURE_H2_PROTOCOL_ERROR;

	SecureH2Frame frame;
	(void) memset (&frame, 0, sizeof (SecureH2Frame));

	while (secure_h2_read (client, &frame)) {
		if ((frame.type == SECURE_H2_GOAWAY) && (frame.size >= 8)) {
			gone = true;
			error = ((unsigned int) frame.payload[4] << 24) | ((unsigned int) frame.payload[5] << 16)
				| ((unsigned int) frame.payload[6] << 8) | frame.payload[7];
		}

		secure_h2_take (client, &frame);
	}

	test_check (gone, "a client of HTTP/2 was not told that its cerver goes away");
	test_check_unsigned_eq (error, SECURE_H2_NO_ERROR, NULL);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, "no close_notify of a cerver that stops");

	secure_client_delete (client);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

}

// the certificates of a cerver that serves HTTP/2 are loaded again: its handshake still offers it, because what
// it offers is in the copy of its settings that its reloads use
static void test_secure_http2_reload (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	SecureClient *client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);
	secure_h2_begin (client, "/secure/thread");
	secure_h2_answered (client, NULL);
	secure_client_delete (client);

	test_check_unsigned_eq (cerver_tls_reload (server->cerver), 0, NULL);

	client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);
	secure_h2_begin (client, "/secure/thread");
	secure_h2_answered (client, NULL);
	secure_client_delete (client);

	secure_server_stop (server);

}

// the start of a client with more window than its bodies, in each of its streams and in its connection
static size_t secure_h2_hello_windows (u8 *hello) {

	static const u8 setting[6] = { 0x00, SECURE_H2_SETTING_WINDOW, 0x40, 0x00, 0x00, 0x00 };
	static const u8 increment[4] = { 0x40, 0x00, 0x00, 0x00 };

	size_t length = sizeof (SECURE_H2_PREFACE) - 1;
	(void) memcpy (hello, SECURE_H2_PREFACE, length);

	length += secure_h2_write (hello + length, SECURE_H2_SETTINGS, 0, 0, setting, sizeof (setting));
	length += secure_h2_write (hello + length, SECURE_H2_WINDOW_UPDATE, 0, 0, increment, sizeof (increment));

	return length;

}

// a client of HTTP/2 whose socket takes little, that asks for the large body with a window that takes all of it, and
// does not read it
static SecureClient *secure_h2_unread_begin (SecureServer *server, const int buffer_size) {

	// the loops of the cerver listen once a client was answered
	SecureClient *client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	(void) secure_server_connections_wait (server, 0);
	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

	secure_server_send_buffer (server, buffer_size);

	client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);

	// its socket takes little of what it does not read
	test_check_int_eq (
		setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof (buffer_size)), 0, NULL
	);

	u8 hello[SECURE_CHUNK_SIZE];

	size_t length = secure_h2_hello_windows (hello);
	length += secure_h2_get (hello + length, SECURE_H2_STREAM, "/secure/big");

	test_check_int_eq (raw_tls_write (client->raw, hello, length), RAW_TLS_STEP_DONE, NULL);
	secure_client_flush (client);

	// its response started: from here nobody reads the socket
	SecureH2Frame frame;
	(void) memset (&frame, 0, sizeof (SecureH2Frame));
	while (secure_h2_read (client, &frame) && (frame.type != SECURE_H2_DATA)) secure_h2_take (client, &frame);
	test_check_int_eq (frame.type, SECURE_H2_DATA, "the response did not start");

	return client;

}

// a frame that breaks the protocol, and the end of the session of its client, at once
static void secure_h2_break (SecureClient *client) {

	u8 broken[SECURE_H2_HEADER_SIZE];
	const size_t written = secure_h2_write (broken, SECURE_H2_DATA, 0, 0, NULL, 0);

	test_check_int_eq (raw_tls_write (client->raw, broken, written), RAW_TLS_STEP_DONE, NULL);
	raw_tls_close (client->raw);
	secure_client_flush (client);

}

// a client of HTTP/2 that gives its cerver the windows for a body of many frames and never reads its socket:
// what its socket does not take waits in the TLS of its connection, and the connection ends when the sends of
// its response pass their timeout, as the one of a client of HTTP/1.1 that does not read. What its client reads
// afterwards is a body that was cut, never an end that was told, and the cerver goes on
static void secure_h2_unread (const bool ends) {

	const SecureOptions options = { NULL, 0, 0, SECURE_SEND_TIMEOUT, 0, 0, 0, false };
	SecureServer *server = secure_h2_server_start (&options);

	SecureClient *client = secure_h2_unread_begin (server, SECURE_SLOW_BUFFER_SIZE);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	// the cerver has the connection while it waits for its client
	secure_pause ();
	test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

	if (ends) secure_h2_break (client);

	while (secure_server_connections (server) && (secure_seconds_since (&start) < SECURE_UNREAD_WAIT)) secure_pause ();

	const double elapsed = secure_seconds_since (&start);

	if (secure_server_connections (server)) {
		(void) fprintf (stderr, "\t\ta client of HTTP/2 that does not read still has its connection after %.3f seconds\n", elapsed);
	}

	test_check_unsigned_eq (secure_server_connections (server), 0, "a client of HTTP/2 that does not read kept its connection");
	test_check_true (elapsed >= (SECURE_SEND_TIMEOUT / SECURE_MILLISECONDS / 2));

	// what its client reads afterwards is a body that was cut
	test_check_true (secure_client_end (client) != SECURE_END_CLOSED);
	test_check_true (client->length < SECURE_BIG_SIZE);

	secure_client_delete (client);

	// the cerver goes on
	client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);
	secure_h2_begin (client, "/secure/thread");
	secure_h2_answered (client, NULL);
	secure_client_delete (client);

	secure_server_stop (server);

}

static void test_secure_http2_unread (void) {

	secure_h2_unread (false);

}

// the same client breaks the protocol and ends its session while a send of its response waits for it: its connection
// has the time of a send to leave too, and ends
static void test_secure_http2_unread_ended (void) {

	secure_h2_unread (true);

}

// a cerver that is shut down while that client holds a send: the connection ends when its send passes its timeout,
// and the cerver ends then, before the time that it gives to the connections that do not end
static void test_secure_http2_unread_shutdown (void) {

	const SecureOptions options = { NULL, 0, 0, SECURE_SEND_TIMEOUT, 0, 0, 0, false };
	SecureServer *server = secure_h2_server_start (&options);

	SecureClient *client = secure_h2_unread_begin (server, SECURE_SLOW_BUFFER_SIZE);
	secure_pause ();
	secure_h2_break (client);
	secure_pause ();

	test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	secure_server_stop (server);

	const double elapsed = secure_seconds_since (&start);
	if (elapsed >= SECURE_UNREAD_WAIT) (void) fprintf (stderr, "\t\tthe cerver ended after %.3f seconds\n", elapsed);
	test_check (elapsed < SECURE_UNREAD_WAIT, "a client that does not read held the end of its cerver");

	secure_client_delete (client);

}

// a client that ends its session while a send of its response waits for it, and reads it then: the close_notify of the
// cerver answers its own once what was being sent left
static void test_secure_http2_ended_sending (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	// the socket has room for the close_notify once the last send left
	SecureClient *client = secure_h2_unread_begin (server, SECURE_ROOM_BUFFER_SIZE);

	secure_pause ();

	raw_tls_close (client->raw);
	secure_client_flush (client);

	secure_pause ();

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	const SecureEnd end = secure_client_end (client);
	if (end != SECURE_END_CLOSED) {
		(void) fprintf (
			stderr, "\t\tan end of %d after %.3f seconds and %zu bytes\n",
			(int) end, secure_seconds_since (&start), client->length
		);
	}

	test_check_int_eq (end, SECURE_END_CLOSED, "no close_notify after what was being sent");

	secure_client_delete (client);

	secure_server_stop (server);

}

// what a stream of a connection with others gave
typedef struct SecureH2Body {

	char *bytes;
	size_t size;
	size_t length;
	bool ended;
	bool reset;

} SecureH2Body;

// reads the bodies of the first streams of a connection at once, until each one ended or was reset
static void secure_h2_bodies (SecureClient *client, SecureH2Body *bodies, const size_t count) {

	size_t left = count;

	SecureH2Frame frame;
	(void) memset (&frame, 0, sizeof (SecureH2Frame));

	while (left && secure_h2_read (client, &frame)) {
		// the streams of a client are the odd ones
		const size_t index = frame.stream / 2;
		if (frame.stream && (index < count)) {
			SecureH2Body *body = &bodies[index];

			test_check (!body->ended && !body->reset, "a frame after the end of its stream");

			if (frame.type == SECURE_H2_DATA) {
				test_check_true ((body->length + frame.size) <= body->size);
				(void) memcpy (body->bytes + body->length, frame.payload, frame.size);
				body->length += frame.size;

				body->ended = (frame.flags & SECURE_H2_END_STREAM) != 0;
			}

			else if (frame.type == SECURE_H2_RST_STREAM) body->reset = true;

			if (body->ended || body->reset) left -= 1;
		}

		test_check (frame.type != SECURE_H2_GOAWAY, "a file that was cut ended the connection of its stream");

		secure_h2_take (client, &frame);
	}

	test_check_unsigned_eq ((unsigned int) left, 0, "the connection ended before its streams");

}

// a file that is cut to these bytes while its stream sends it next to another one
static void secure_h2_file_cut (SecureServer *server, const off_t left) {

	__atomic_store_n (&secure_cut_left, left, __ATOMIC_SEQ_CST);
	secure_cut_create ();

	const unsigned int cuts = __atomic_load_n (&secure_cut_count, __ATOMIC_SEQ_CST);

	SecureH2Body bodies[2];
	(void) memset (bodies, 0, sizeof (bodies));
	bodies[0].size = SECURE_CUT_SIZE;
	bodies[1].size = SECURE_BIG_SIZE;
	for (size_t index = 0; index < 2; index++) {
		bodies[index].bytes = (char *) malloc (bodies[index].size);
		test_check_ptr (bodies[index].bytes);
	}

	SecureClient *client = secure_h2_connect (server, RAW_TLS_VERSION_1_3);

	u8 hello[SECURE_CHUNK_SIZE];
	size_t written = secure_h2_hello_windows (hello);
	written += secure_h2_get (hello + written, SECURE_H2_STREAM, "/secure/cut");
	written += secure_h2_get (hello + written, SECURE_H2_STREAM + 2, "/secure/big");
	test_check_int_eq (raw_tls_write (client->raw, hello, written), RAW_TLS_STEP_DONE, NULL);
	secure_client_flush (client);

	secure_h2_bodies (client, bodies, 2);

	test_check_unsigned_eq (__atomic_load_n (&secure_cut_count, __ATOMIC_SEQ_CST) - cuts, 1, "the file was not cut");

	// the bytes that the file had, the zeros of the frame that they did not complete, and its reset
	const size_t had = (size_t) left;
	const SecureH2Body *cut = &bodies[0];
	test_check (cut->reset, "the stream of a file that was cut was not reset");
	test_check_true (cut->length >= had);
	test_check_true (cut->length < SECURE_CUT_SIZE);
	test_check_int_eq (memcmp (cut->bytes, secure_big_body, had), 0, "the bytes that the file had");

	size_t zeros = 0;
	for (size_t index = had; index < cut->length; index++) zeros += !cut->bytes[index];
	test_check_true (zeros == (cut->length - had));

	// the other one is whole
	test_check_true (bodies[1].ended);
	test_check_true (bodies[1].length == SECURE_BIG_SIZE);
	test_check_int_eq (
		memcmp (bodies[1].bytes, secure_big_body, SECURE_BIG_SIZE), 0, "the body of another stream is not its own"
	);

	// and the same connection answers a new one
	u8 request[SECURE_CHUNK_SIZE];
	written = secure_h2_get (request, SECURE_H2_STREAM + 4, "/secure/thread");
	test_check_int_eq (raw_tls_write (client->raw, request, written), RAW_TLS_STEP_DONE, NULL);
	secure_client_flush (client);

	size_t length = 0;
	test_check (
		secure_h2_response (client, SECURE_H2_STREAM + 4, bodies[0].bytes, bodies[0].size, &length, NULL),
		"a file that was cut ended the connection of its stream"
	);

	secure_client_delete (client);

	for (size_t index = 0; index < 2; index++) free (bodies[index].bytes);

}

// a file that is cut while a stream sends it: its client gets the bytes that the file had, the zeros that complete
// its last frame, and the reset of the stream; the other streams of the connection go on. The cut is before the
// first byte of a frame, in its first ones, in the middle and in its last ones, also once a part of it was encrypted
static void test_secure_http2_file_cut (void) {

	SecureServer *server = secure_h2_server_start (NULL);

	const off_t lefts[] = {
		0, 1, SECURE_CUT_LEFT - 100, SECURE_CUT_LEFT - 99, SECURE_CUT_LEFT,
		SECURE_CUT_LEFT + (1 << 13), SECURE_CUT_LEFT - 100 + (1 << 14) - 9, SECURE_CUT_LEFT - 100 + (1 << 14) - 1
	};

	for (size_t index = 0; index < (sizeof (lefts) / sizeof (lefts[0])); index++) {
		secure_h2_file_cut (server, lefts[index]);
	}

	__atomic_store_n (&secure_cut_left, SECURE_CUT_LEFT, __ATOMIC_SEQ_CST);

	secure_server_stop (server);

}

// HTTP/2 is never spoken over a cipher of TLS 1.2 that it forbids (RFC 9113 section 9.2.2), also in a cerver whose
// settings take one: a client that only has that cipher and offers both protocols is one of HTTP/1.1, and one
// that only offers HTTP/2 has no handshake; nor when the session of that cipher is resumed
static void test_secure_http2_ciphers (void) {

	secure_ciphers12 = SECURE_H2_CIPHER_IANA;
	SecureServer *server = secure_h2_server_start (NULL);
	secure_ciphers12 = NULL;

	// the last one resumes the session of the first one, that has the cipher in it
	static const unsigned int only_http2 = 1;
	static const unsigned int resumes = 2;
	struct ssl_session_st *session = NULL;

	for (unsigned int form = 0; form < 3; form++) {
		SecureClient *client = (SecureClient *) calloc (1, sizeof (SecureClient));
		test_check_ptr (client);

		RawTlsOptions options;
		(void) memset (&options, 0, sizeof (options));

		options.server_name = SECURE_SERVER_NAME;
		options.authority = secure_certificates.authority;
		options.alpn = (form == only_http2) ? secure_alpn_wire_http2 : secure_alpn_wire_both;
		options.alpn_size = (form == only_http2) ? sizeof (secure_alpn_wire_http2) : sizeof (secure_alpn_wire_both);
		options.max_version = raw_tls_versions (RAW_TLS_VERSION_1_2);
		options.ciphers12 = SECURE_H2_CIPHER_OPENSSL;
		if (form == resumes) options.session = session;

		client->raw = raw_tls_create (&options);
		test_check_ptr (client->raw);

		client->plain = (char *) malloc (SECURE_PLAIN_SIZE);
		test_check_ptr (client->plain);

		client->fd = secure_connect (server->port);

		if (form != only_http2) {
			test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
			test_check (raw_tls_alpn_is (client->raw, "http/1.1"), "HTTP/2 over a cipher that it forbids");

			test_check_int_eq ((int) raw_tls_resumed (client->raw), (form == resumes) ? 1 : 0, NULL);

			secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

			if (!session) session = raw_tls_session_get (client->raw);
			test_check_ptr (session);

			// without the end of its session, it would not be resumed
			raw_tls_close (client->raw);
			secure_client_flush (client);
			(void) secure_client_end (client);
		}

		else {
			test_check_int_eq (
				secure_client_handshake (client, true), RAW_TLS_STEP_FAILED, "HTTP/2 over a cipher that it forbids"
			);
		}

		secure_client_delete (client);
	}

	raw_tls_session_free (session);

	secure_server_stop (server);

}

// a web cerver whose settings offer HTTP/2 does not offer it in its handshake, because its loops do not serve it
// over TLS: the handshake of a client that only takes HTTP/2 fails with its alert, it is never handled as one of
// HTTP/1.1, and the cerver goes on with the ones that take HTTP/1.1
static void test_secure_alpn_http2 (void) {

	const SecureOptions options = { secure_alpn_both, 0, 0, 0, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *client = secure_client_create (server, secure_alpn_wire_http2, sizeof (secure_alpn_wire_http2));

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_FAILED, NULL);

	test_check_true (secure_client_end (client) != SECURE_END_NEVER);
	test_check_unsigned_eq ((unsigned int) client->length, 0, "bytes for a client of a protocol that is not served");

	test_check_unsigned_eq ((unsigned int) secure_server_failures (server, TLS_FAILURE_ALPN), 1, NULL);

	secure_client_delete (client);

	client = secure_client_create (server, secure_alpn_wire_http1, sizeof (secure_alpn_wire_http1));

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	test_check_true (raw_tls_alpn_is (client->raw, "http/1.1"));

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	secure_client_delete (client);

	secure_server_stop (server);

}

#pragma endregion

#pragma region reload

// the same after the cerver reloaded its certificates: its new context has the protocols that its handshake had,
// so a client that offers HTTP/2 and HTTP/1.1 is one of HTTP/1.1, and one that only takes HTTP/2 fails
static void test_secure_alpn_reload (void) {

	const SecureOptions options = { secure_alpn_both, 0, 0, 0, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	// the cerver runs once a client was answered
	SecureClient *client = secure_client_create (server, secure_alpn_wire_both, sizeof (secure_alpn_wire_both));

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	test_check_true (raw_tls_alpn_is (client->raw, "http/1.1"));

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	test_check_unsigned_eq (cerver_tls_reload (server->cerver), 0, NULL);

	TlsStats stats;
	(void) memset (&stats, 0, sizeof (stats));
	test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.reloads, 1, NULL);

	// the connection of before the reload goes on
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	secure_client_delete (client);

	client = secure_client_create (server, secure_alpn_wire_http2, sizeof (secure_alpn_wire_http2));

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_FAILED, NULL);

	test_check_true (secure_client_end (client) != SECURE_END_NEVER);
	test_check_unsigned_eq ((unsigned int) client->length, 0, "bytes for a client of a protocol that is not served");

	test_check_unsigned_eq ((unsigned int) secure_server_failures (server, TLS_FAILURE_ALPN), 1, NULL);

	secure_client_delete (client);

	client = secure_client_create (server, secure_alpn_wire_both, sizeof (secure_alpn_wire_both));

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	test_check_true (raw_tls_alpn_is (client->raw, "http/1.1"));

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	secure_client_delete (client);

	secure_server_stop (server);

}

#pragma endregion

#pragma region reset

// the client ends its connection with a reset: its socket is closed without sending what it had and without
// reading what it was sent
static void secure_client_reset (SecureClient *client) {

	const struct linger linger = { 1, 0 };
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_LINGER, &linger, sizeof (struct linger)), 0, NULL);

	(void) close (client->fd);
	client->fd = -1;

}

// waits until the cerver has these connections
// returns the seconds that it took, or the most that it waits when it never had them
static double secure_server_connections_wait (const SecureServer *server, const unsigned int count) {

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	const double most = SECURE_RESET_WAIT * test_time_scale ();

	double elapsed = 0;
	while ((secure_server_connections (server) != count) && (elapsed < most)) {
		secure_pause ();

		elapsed = secure_seconds_since (&start);
	}

	return (secure_server_connections (server) == count) ? elapsed : most;

}

// the cerver has no connection left soon after the reset of its client, and goes on
static void secure_reset_check (const SecureServer *server, const char *state) {

	const double elapsed = secure_server_connections_wait (server, 0);

	if (secure_server_connections (server)) {
		(void) fprintf (stderr, "a connection that was reset in %s did not end\n", state);
	}

	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);
	test_check_true (elapsed < (SECURE_RESET_WAIT * test_time_scale ()));

	SecureClient *client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	(void) secure_server_connections_wait (server, 0);
	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

}

// a client whose socket takes little of a response that it does not read, of a cerver whose socket takes little
static SecureClient *secure_reset_client (const SecureServer *server) {

	SecureClient *client = secure_client_connect (server);

	const int size = SECURE_SLOW_BUFFER_SIZE;
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);

	return client;

}

// a client that resets its connection in each of its states: in its handshake, with its flight to send, that is
// counted as a handshake that the system failed, once; with half of a request; with a response that it does not
// read, written by its loop, by a thread of a pool that returned and by one that still writes it. Each one ends
// at once, without waiting for a timeout, and the cerver goes on
static void test_secure_reset (void) {

	const SecureOptions options = { NULL, 0, 0, SECURE_RESET_SEND_TIMEOUT, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	// the loops of the cerver listen once a client was answered
	SecureClient *client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	(void) secure_server_connections_wait (server, 0);
	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

	secure_server_send_buffer (server, SECURE_SLOW_BUFFER_SIZE);

	// in its handshake, before its hello: the read of its socket fails
	const u64 failures = secure_server_failures (server, TLS_FAILURE_SYSTEM);

	client = secure_client_create (server, NULL, 0);

	(void) secure_server_connections_wait (server, 1);
	test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

	secure_client_reset (client);

	secure_reset_check (server, "its handshake, before its hello");

	test_check_unsigned_eq (
		(unsigned int) (secure_server_failures (server, TLS_FAILURE_SYSTEM) - failures), 1,
		"a handshake that ended with a reset before its hello was not counted once"
	);

	secure_client_delete (client);

	// and with its hello: the flight of the cerver has nowhere to go

	client = secure_client_create (server, NULL, 0);

	(void) secure_server_connections_wait (server, 1);
	test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

	test_check_int_eq (raw_tls_handshake (client->raw), RAW_TLS_STEP_READ, NULL);
	secure_client_flush (client);
	secure_client_reset (client);

	secure_reset_check (server, "its handshake");

	test_check_unsigned_eq (
		(unsigned int) (secure_server_failures (server, TLS_FAILURE_SYSTEM) - failures), 2,
		"a handshake that ended with a reset was not counted once"
	);

	secure_client_delete (client);

	// with half of a request
	client = secure_client_connect (server);

	secure_client_send (client, secure_partial_request);

	secure_pause ();
	test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

	secure_client_reset (client);

	secure_reset_check (server, "its request");

	secure_client_delete (client);

	// with a response that it does not read
	const char *requests[] = { secure_big_request, secure_medium_request, secure_parts_request };
	const char *states[] = {
		"a response of its loop", "a response of a thread that returned", "a response of a thread"
	};

	for (unsigned int index = 0; index < (sizeof (requests) / sizeof (requests[0])); index++) {
		client = secure_reset_client (server);

		secure_client_send (client, requests[index]);

		// its response does not fit in the two sockets
		for (unsigned int pause = 0; pause < (1 << 4); pause++) secure_pause ();
		test_check_unsigned_eq (secure_server_connections (server), 1, NULL);

		secure_client_reset (client);

		secure_reset_check (server, states[index]);

		secure_client_delete (client);
	}

	test_check_unsigned_eq (
		(unsigned int) (secure_server_failures (server, TLS_FAILURE_SYSTEM) - failures), 2,
		"a connection that was reset after its handshake was counted as a handshake that failed"
	);

	secure_server_stop (server);

}

#pragma endregion

#pragma region files

// a file that is cut while its response is sent: its loop reads less bytes than the head of its response said, so
// its output fails and the connection ends without the close_notify that would say that the response was whole.
// Its client never takes what it got as the response, and the cerver goes on
static void secure_file_cut (const char *request) {

	SecureServer *server = secure_server_start (NULL);

	secure_cut_create ();

	const unsigned int cuts = __atomic_load_n (&secure_cut_count, __ATOMIC_SEQ_CST);

	SecureClient *client = secure_client_connect (server);

	secure_client_send (client, request);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	const bool answered = secure_client_answer (client, &answer);
	const SecureEnd end = secure_client_end (client);

	test_check_unsigned_eq (__atomic_load_n (&secure_cut_count, __ATOMIC_SEQ_CST) - cuts, 1, "the file was not cut");

	test_check_false (answered);
	test_check (end != SECURE_END_CLOSED, "a response whose file was cut ended as a whole one");
	test_check (end != SECURE_END_NEVER, "a response whose file was cut never ended");
	test_check_true (client->length < SECURE_CUT_SIZE);

	secure_client_delete (client);

	(void) secure_server_connections_wait (server, 0);
	test_check_unsigned_eq (secure_server_connections (server), 0, NULL);

	client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_delete (client);

	secure_server_stop (server);

}

static void test_secure_file_cut (void) {

	secure_file_cut (secure_cut_request);
	secure_file_cut (secure_cut_range_request);

}

// the records of a range only have its bytes
static void test_secure_file_range (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_send (client, secure_file_range_request);
	test_check_true (secure_client_answer (client, &answer));
	test_check_unsigned_eq (answer.status, HTTP_STATUS_PARTIAL_CONTENT, NULL);
	test_check_unsigned_eq ((unsigned int) answer.body_length, (unsigned int) (SECURE_FILE_SIZE - SECURE_RANGE_START), NULL);

	bool equal = true;
	for (size_t index = 0; equal && (index < answer.body_length); index++) {
		equal = (answer.body[index] == secure_pattern (index + SECURE_RANGE_START));
	}

	test_check (equal, "the body is not the range of the file");

	// the whole file, in the same connection
	secure_client_send (client, secure_file_request);
	test_check_true (secure_client_answer (client, &answer));
	secure_body_check (&answer, SECURE_FILE_SIZE);

	secure_client_delete (client);

	secure_server_stop (server);

}

// a file without bytes: its response is its head, and its connection takes the next request
static void test_secure_file_empty (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_send (client, secure_empty_request);
	test_check_true (secure_client_answer (client, &answer));
	test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);
	test_check_unsigned_eq ((unsigned int) answer.body_length, 0, NULL);

	secure_client_send (client, secure_file_request);
	test_check_true (secure_client_answer (client, &answer));
	secure_body_check (&answer, SECURE_FILE_SIZE);

	secure_client_send (client, secure_close_request);
	test_check_true (secure_client_answer (client, &answer));
	test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);

	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, NULL);

	secure_client_delete (client);

	secure_server_stop (server);

}

#pragma endregion

#pragma region certificates

// a client with a certificate, or without one
static SecureClient *secure_mutual_connect (
	const SecureServer *server, const char *chain, const char *key, const bool http2
) {

	SecureClient *client = (SecureClient *) calloc (1, sizeof (SecureClient));
	test_check_ptr (client);

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));

	options.server_name = SECURE_SERVER_NAME;
	options.authority = secure_certificates.authority;
	options.client_chain = chain;
	options.client_key = key;
	options.alpn = http2 ? secure_alpn_wire_both : NULL;
	options.alpn_size = http2 ? (unsigned int) sizeof (secure_alpn_wire_both) : 0;

	client->raw = raw_tls_create (&options);
	test_check_ptr (client->raw);

	client->plain = (char *) malloc (SECURE_PLAIN_SIZE);
	test_check_ptr (client->plain);

	client->fd = secure_connect (server->port);

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);

	return client;

}

// a GET of a path: its status, and its body when it is asked for
static void secure_mutual_get (
	SecureClient *client, const char *path, const unsigned int status, const char *body
) {

	char request[SECURE_TLS_REQUEST_SIZE] = { 0 };
	(void) snprintf (request, sizeof (request), "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n", path);

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_send (client, request);

	test_check_true (secure_client_answer (client, &answer));
	test_check_unsigned_eq (answer.status, status, path);

	if (body) {
		test_check_unsigned_eq ((unsigned int) answer.body_length, (unsigned int) strlen (body), path);
		if (answer.body_length == strlen (body)) {
			test_check_int_eq (memcmp (answer.body, body, answer.body_length), 0, path);
		}
	}

	(void) memmove (client->plain, client->plain + answer.size, client->length - answer.size);
	client->length -= answer.size;

}

// what a request knows of the TLS of its connection, and the routes that ask for the certificate of the client: with
// one that its TLS verified they answer, in the loop and in a thread of a pool; without one they answer a 403,
// also to a request with a body that its client did not send yet. The routes that do not ask for it answer both
static void test_secure_certificates (void) {

	secure_client_verify = true;
	SecureServer *server = secure_server_start (NULL);
	secure_client_verify = false;

	static const char *asked[] = { "/secure/certificate", "/mutual/loop", "/mutual/pool" };
	static const char *own[] = { SECURE_ADMIN_URL, SECURE_STATIC_URL };

	SecureClient *client = secure_mutual_connect (
		server, secure_certificates.client_chain, secure_certificates.client_key, false
	);

	secure_mutual_get (client, "/secure/tls", SECURE_STATUS_OK, "1 localhost client.test 1");
	secure_mutual_get (client, "/mutual/open", SECURE_STATUS_OK, "1 localhost client.test 1");
	for (unsigned int index = 0; index < (sizeof (asked) / sizeof (asked[0])); index++) {
		secure_mutual_get (client, asked[index], SECURE_STATUS_OK, "1 localhost client.test 1");
	}

	for (unsigned int index = 0; index < (sizeof (own) / sizeof (own[0])); index++) {
		secure_mutual_get (client, own[index], SECURE_STATUS_OK, NULL);
	}

	secure_client_delete (client);

	for (unsigned int index = 0; index < (sizeof (own) / sizeof (own[0])); index++) {
		client = secure_mutual_connect (server, NULL, NULL, false);
		secure_mutual_get (client, own[index], SECURE_STATUS_FORBIDDEN, NULL);
		secure_client_delete (client);
	}

	client = secure_mutual_connect (server, NULL, NULL, false);
	secure_mutual_get (client, "/secure/tls", SECURE_STATUS_OK, "1 localhost - 0");
	secure_mutual_get (client, "/mutual/open", SECURE_STATUS_OK, "1 localhost - 0");
	secure_client_delete (client);

	for (unsigned int index = 0; index < (sizeof (asked) / sizeof (asked[0])); index++) {
		client = secure_mutual_connect (server, NULL, NULL, false);
		secure_mutual_get (client, asked[index], SECURE_STATUS_FORBIDDEN, NULL);
		secure_client_delete (client);
	}

	client = secure_mutual_connect (server, NULL, NULL, false);
	secure_client_send (client, "POST /mutual/upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 64\r\n\r\n");

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));
	test_check_true (secure_client_answer (client, &answer));
	test_check_unsigned_eq (answer.status, SECURE_STATUS_FORBIDDEN, "a body was waited for");
	secure_client_delete (client);

	secure_server_stop (server);

}

// a request to an endpoint that counts, and how many run: it can have another one after it, or in its body
typedef struct SecureCounted {

	const char *method;
	const char *endpoint;
	const char *rest;
	unsigned int runs;

} SecureCounted;

static const SecureCounted secure_counted[] = {
	{ "GET", "counted", "\r\n", 1 },
	{ "POST", "counted", "Content-Length: 4\r\n\r\nbody", 1 },
	{ "POST", "counted", "Content-Length: 0\r\n\r\n", 1 },
	{ "POST", "counted", "Transfer-Encoding: chunked\r\n\r\n4\r\nbody\r\n0\r\n\r\n", 1 },
	{ "POST", "pieces", "Content-Length: 4\r\n\r\nbody", 1 },
	{ "GET", "counted", "\r\n" SECURE_COUNTED_OPEN, 2 },
	{ "POST", "counted", "Content-Length: " SECURE_COUNTED_OPEN_LENGTH "\r\n\r\n" SECURE_COUNTED_OPEN, 1 },
	{ "POST", "pieces", "Content-Length: " SECURE_COUNTED_OPEN_LENGTH "\r\n\r\n" SECURE_COUNTED_OPEN, 1 },
	{ "POST", "counted", "Transfer-Encoding: chunked\r\n\r\n" SECURE_COUNTED_OPEN_CHUNKED, 1 },
	{ "POST", "pieces", "Transfer-Encoding: chunked\r\n\r\n" SECURE_COUNTED_OPEN_CHUNKED, 1 }
};

static const char *secure_counted_groups[] = {
	"/mutual/events", "/mutual/threads", "/endpoints/events", "/endpoints/threads"
};

// without its certificate the client reads one 403 until the cerver closes the connection, and nothing else
static void secure_counted_refused (SecureClient *client, const char *request) {

	secure_client_send (client, request);
	test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, request);

	static const char start[] = "HTTP/1.1 403";
	const size_t line_size = sizeof ("HTTP/1.1 ") - 1;

	test_check_true (client->length > sizeof (start));
	test_check_int_eq (memcmp (client->plain, start, sizeof (start) - 1), 0, request);
	test_check_null_ptr (memmem (client->plain + line_size, client->length - line_size, "HTTP/1.1 ", line_size));
	test_check_null_ptr (
		memmem (client->plain, client->length, SECURE_COUNTED_TEXT, sizeof (SECURE_COUNTED_TEXT) - 1)
	);

}

static void secure_counted_requests (
	const SecureServer *server, const char *group, const bool with, unsigned int *runs
) {

	const char *chain = with ? secure_certificates.client_chain : NULL;
	const char *key = with ? secure_certificates.client_key : NULL;

	for (unsigned int index = 0; index < (sizeof (secure_counted) / sizeof (secure_counted[0])); index++) {
		const SecureCounted *counted = &secure_counted[index];

		char buffer[SECURE_TLS_REQUEST_SIZE] = { 0 };
		const char *request = buffer;
		(void) snprintf (
			buffer, sizeof (buffer), "%s %s/%s HTTP/1.1\r\nHost: localhost\r\n%s",
			counted->method, group, counted->endpoint, counted->rest
		);

		SecureClient *client = secure_mutual_connect (server, chain, key, false);

		if (!with) secure_counted_refused (client, request);

		else {
			secure_client_send (client, request);

			SecureAnswer answer;
			(void) memset (&answer, 0, sizeof (SecureAnswer));
			for (unsigned int run = 0; run < counted->runs; run++) {
				test_check_true (secure_client_answer (client, &answer));
				test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, request);
			}
		}

		secure_client_delete (client);

		if (with) *runs += counted->runs;
		test_check_unsigned_eq (__atomic_load_n (&secure_counted_runs, __ATOMIC_SEQ_CST), *runs, request);
	}

}

// the same with HTTP/2: a GET and a POST with a body, in the streams of one connection
static void secure_counted_http2 (
	const SecureServer *server, const char *group, const bool with, unsigned int *runs
) {

	static const char *const endpoints[] = { "counted", "counted", "pieces" };

	const char *chain = with ? secure_certificates.client_chain : NULL;
	const char *key = with ? secure_certificates.client_key : NULL;

	for (unsigned int index = 0; index < (sizeof (endpoints) / sizeof (endpoints[0])); index++) {
		char buffer[SECURE_H2_BODY_SIZE / 4] = { 0 };
		const char *path = buffer;
		(void) snprintf (buffer, sizeof (buffer), "%s/%s", group, endpoints[index]);

		SecureClient *client = secure_mutual_connect (server, chain, key, true);

		u8 bytes[SECURE_H2_BODY_SIZE * 2];
		size_t length = sizeof (SECURE_H2_PREFACE) - 1;
		(void) memcpy (bytes, SECURE_H2_PREFACE, length);
		length += secure_h2_write (bytes + length, SECURE_H2_SETTINGS, 0, 0, NULL, 0);

		u8 *headers = bytes + length;
		length += secure_h2_get (headers, SECURE_H2_STREAM, path);
		if (index) {
			headers[SECURE_H2_FLAGS_OFFSET] = SECURE_H2_END_HEADERS;
			headers[SECURE_H2_HEADER_SIZE] = SECURE_H2_FIELD_POST;
			length += secure_h2_write (bytes + length, SECURE_H2_DATA, SECURE_H2_END_STREAM, SECURE_H2_STREAM, "body", 4);
		}

		test_check_int_eq (raw_tls_write (client->raw, bytes, length), RAW_TLS_STEP_DONE, NULL);
		secure_client_flush (client);

		char body[SECURE_H2_BODY_SIZE] = { 0 };
		size_t size = 0;
		test_check (secure_h2_response (client, SECURE_H2_STREAM, body, sizeof (body) - 1, &size, NULL), path);
		test_check_int_eq (!strcmp (body, SECURE_COUNTED_TEXT), with, path);

		secure_client_delete (client);

		if (with) *runs += 1;
		test_check_unsigned_eq (__atomic_load_n (&secure_counted_runs, __ATOMIC_SEQ_CST), *runs, path);
	}

}

// the requests that their endpoints refuse because of the certificate of the client never get to a handler
static void test_secure_certificates_refused (void) {

	test_check_unsigned_eq (
		(unsigned int) atoi (SECURE_COUNTED_OPEN_LENGTH), (unsigned int) strlen (SECURE_COUNTED_OPEN), NULL
	);

	for (unsigned int with = 0; with < 2; with++) {
		unsigned int runs = 0;
		__atomic_store_n (&secure_counted_runs, 0, __ATOMIC_SEQ_CST);

		secure_client_verify = true;
		SecureServer *server = secure_h2_server_start (NULL);
		secure_client_verify = false;

		for (unsigned int index = 0; index < (sizeof (secure_counted_groups) / sizeof (secure_counted_groups[0])); index++) {
			secure_counted_requests (server, secure_counted_groups[index], with, &runs);
			secure_counted_http2 (server, secure_counted_groups[index], with, &runs);
		}

		// no request is left in a thread of the pool when the cerver ends
		secure_server_stop (server);
		test_check_unsigned_eq (__atomic_load_n (&secure_counted_runs, __ATOMIC_SEQ_CST), runs, NULL);
	}

}

// a client of HTTP/2 that leaves at once, with its streams in the threads of a pool: its connection ended and left its
// loop, and its name and its certificate are still there until the last one of them returns
static void test_secure_certificates_left (void) {

	secure_client_verify = true;
	SecureServer *server = secure_h2_server_start (NULL);
	secure_client_verify = false;

	__atomic_store_n (&secure_left_open, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&secure_left_count, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&secure_left_done, 0, __ATOMIC_SEQ_CST);
	(void) memset (secure_left_texts, 0, sizeof (secure_left_texts));

	SecureClient *client = secure_mutual_connect (
		server, secure_certificates.client_chain, secure_certificates.client_key, true
	);

	secure_h2_begin (client, "/mutual/left");

	u8 bytes[SECURE_H2_BODY_SIZE * 2];
	for (u32 idx = 1; idx < SECURE_THREADS; idx++) {
		const size_t length = secure_h2_get (bytes, SECURE_H2_STREAM + (2 * idx), "/mutual/left");
		test_check_int_eq (raw_tls_write (client->raw, bytes, length), RAW_TLS_STEP_DONE, NULL);
	}

	secure_client_flush (client);

	const double most = SECURE_DEFERRED_WAIT * test_time_scale ();
	test_check_unsigned_eq (test_wait_counter (&secure_left_count, SECURE_THREADS, most), SECURE_THREADS, NULL);

	secure_client_reset (client);

	(void) secure_server_connections_wait (server, 0);
	test_check_unsigned_eq (secure_server_connections (server), 0, "the connection of a client that left did not end");
	test_check_unsigned_eq (__atomic_load_n (&secure_left_done, __ATOMIC_SEQ_CST), 0, NULL);

	__atomic_store_n (&secure_left_open, true, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (test_wait_counter (&secure_left_done, SECURE_THREADS, most), SECURE_THREADS, NULL);

	for (unsigned int idx = 0; idx < SECURE_THREADS; idx++) {
		test_check_str_eq (secure_left_texts[idx], "1 localhost client.test 1", NULL);
	}

	secure_client_delete (client);

	secure_server_stop (server);

}

// the certificate of a client expires while its connection is open: the routes that ask for it answer a 403 from
// then on, and the connection ends; with HTTP/2 the cerver says with a GOAWAY that it takes no more streams
static void test_secure_certificates_expired (void) {

	for (unsigned int version = 0; version < 2; version++) {
		const bool http2 = (version == 1);

		secure_client_verify = true;
		SecureServer *server = http2 ? secure_h2_server_start (NULL) : secure_server_start (NULL);
		secure_client_verify = false;

		char chain[TEST_CERTIFICATE_PATH_SIZE] = { 0 };
		char key[TEST_CERTIFICATE_PATH_SIZE] = { 0 };
		test_certificates_client_short (&secure_certificates, SECURE_SHORT_SECONDS, chain, key);

		SecureClient *client = secure_mutual_connect (server, chain, key, http2);

		const struct timespec wait = { SECURE_SHORT_WAIT, 0 };

		if (!http2) {
			secure_mutual_get (client, "/mutual/loop", SECURE_STATUS_OK, "1 localhost short.test 1");

			// a request that does not ask for it keeps the connection open past its end
			(void) nanosleep (&wait, NULL);

			secure_mutual_get (client, "/secure/tls", SECURE_STATUS_OK, NULL);
			secure_mutual_get (client, "/mutual/loop", SECURE_STATUS_FORBIDDEN, NULL);

			test_check_int_eq (secure_client_end (client), SECURE_END_CLOSED, NULL);
		}

		else {
			u8 bytes[SECURE_H2_BODY_SIZE * 2];
			size_t length = secure_h2_hello (bytes);
			test_check_int_eq (raw_tls_write (client->raw, bytes, length), RAW_TLS_STEP_DONE, NULL);
			secure_client_flush (client);
			secure_h2_answered (client, NULL);

			(void) nanosleep (&wait, NULL);

			length = secure_h2_get (bytes, SECURE_H2_STREAM + 2, "/mutual/loop");
			test_check_int_eq (raw_tls_write (client->raw, bytes, length), RAW_TLS_STEP_DONE, NULL);
			secure_client_flush (client);

			bool gone = false;
			SecureH2Frame frame;
			(void) memset (&frame, 0, sizeof (SecureH2Frame));
			while (!gone && secure_h2_read (client, &frame)) {
				gone = (frame.type == SECURE_H2_GOAWAY);
				secure_h2_take (client, &frame);
			}

			test_check (gone, "no GOAWAY after the certificate of the client expired");
		}

		secure_client_delete (client);

		(void) remove (chain);
		(void) remove (key);

		secure_server_stop (server);
	}

}

#pragma endregion

#pragma region https

#define SECURE_HTTPS_SIZE			(1 << 12)
#define SECURE_HTTPS_HEALTH			"/health"
#define SECURE_HTTPS_HSTS			"Strict-Transport-Security: "
#define SECURE_HTTPS_LONG			300

// all that a cerver without TLS answers to a request, until it closes the connection
static void secure_clear_exchange (const SecureServer *server, const char *request, char *response) {

	const int fd = secure_connect (server->port);
	test_check_int_eq ((int) send (fd, request, strlen (request), MSG_NOSIGNAL), (int) strlen (request), NULL);

	size_t length = 0;
	ssize_t received = 0;
	while (
		(length < (SECURE_HTTPS_SIZE - 1))
		&& ((received = recv (fd, response + length, SECURE_HTTPS_SIZE - 1 - length, 0)) > 0)
	) {
		length += (size_t) received;
	}

	response[length] = '\0';

	// the end of the connection, and not the time of its client
	test_check_int_eq ((int) received, 0, request);

	(void) close (fd);

}

static void secure_https_redirect_set (CerverHttp *http_cerver) {

	static const char *invalid[] = {
		"", "a b.test", "host\r\nX: y", "user@host.test", "host.test/path", "-a.test", "a-.test", "a..test", "a.test.",
		"[::1", "[nothing]", "[]", "host.test:80"
	};

	for (unsigned int index = 0; index < (sizeof (invalid) / sizeof (invalid[0])); index++) {
		test_check_unsigned_eq (
			cerver_http_set_https_redirect (http_cerver, CERVER_LISTENER_MAIN, invalid[index], 0), 1, invalid[index]
		);
	}

	char large[SECURE_HTTPS_LONG] = { 0 };
	for (unsigned int index = 0; index < (sizeof (large) - 1); index++) large[index] = (index % 2) ? '.' : 'a';
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, CERVER_LISTENER_MAIN, large, 0), 1, NULL);

	test_check_unsigned_eq (cerver_http_set_https_redirect (NULL, CERVER_LISTENER_MAIN, "a.test", 0), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, CERVER_LISTENER_MAIN, NULL, 0), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, CERVER_LISTENER_MAIN + 1, "a.test", 0), 1, NULL);

	// the last one is the one that stays
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, CERVER_LISTENER_MAIN, "[::1]", 443), 0, NULL);
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, CERVER_LISTENER_MAIN, "site.test", 8443), 0, NULL);

	cerver_http_set_health_route (http_cerver, SECURE_HTTPS_HEALTH);

	// in the clear it is never sent
	test_check_unsigned_eq (cerver_http_set_hsts (http_cerver, 60, false, false), 0, NULL);

}

// a listener without TLS that redirects answers a 308 to the host of its settings, with the path and the query of
// the request and never with its Host, before its body arrives, and closes; its health route is still answered
static void test_secure_https_redirect (void) {

	secure_clear = true;
	secure_https_set = secure_https_redirect_set;
	SecureServer *server = secure_server_start (NULL);
	secure_https_set = NULL;

	char *response = (char *) calloc (1, SECURE_HTTPS_SIZE);
	test_check_ptr (response);

	secure_clear_exchange (server, "GET /secure/thread?a=1&b=2 HTTP/1.1\r\nHost: other.test\r\n\r\n", response);
	test_check (!strncmp (response, "HTTP/1.1 308 ", 13), response);
	test_check (strstr (response, "\r\nLocation: https://site.test:8443/secure/thread?a=1&b=2\r\n") != NULL, response);
	test_check (!strstr (response, "other.test"), response);
	test_check (!strstr (response, SECURE_HTTPS_HSTS), response);

	secure_clear_exchange (
		server, "POST /not/found HTTP/1.1\r\nHost: other.test\r\nContent-Length: 64\r\n\r\n", response
	);
	test_check (!strncmp (response, "HTTP/1.1 308 ", 13), response);
	test_check (strstr (response, "\r\nLocation: https://site.test:8443/not/found\r\n") != NULL, response);

	secure_clear_exchange (server, "OPTIONS * HTTP/1.1\r\nHost: other.test\r\n\r\n", response);
	test_check (strstr (response, "\r\nLocation: https://site.test:8443/\r\n") != NULL, response);

	// the target goes as it came, always after the authority that the application set
	static const char *targets[] = {
		"//other.host/x", "///other.host", "/@other.host/", "/%0d%0aX-Other:%20y", "/%2f%2fother.host", "/a?", "/a??b",
		"/?//other.host"
	};

	for (unsigned int idx = 0; idx < (sizeof (targets) / sizeof (targets[0])); idx++) {
		char text[SECURE_TLS_TEXT_SIZE] = { 0 };
		(void) snprintf (text, sizeof (text), "GET %s HTTP/1.1\r\nHost: other.test\r\n\r\n", targets[idx]);
		secure_clear_exchange (server, text, response);
		test_check (!strncmp (response, "HTTP/1.1 308 ", 13), response);

		(void) snprintf (text, sizeof (text), "\r\nLocation: https://site.test:8443%s\r\n", targets[idx]);
		test_check (strstr (response, text) != NULL, response);
		test_check (!strstr (response, "\r\nX-Other"), response);
	}

	secure_clear_exchange (server, "GET /health HTTP/1.1\r\nHost: other.test\r\nConnection: close\r\n\r\n", response);
	test_check (!strncmp (response, "HTTP/1.1 200 ", 13), response);

	secure_server_stop (server);

	// without it the routes are answered in the clear
	server = secure_server_start (NULL);
	secure_clear = false;

	secure_clear_exchange (
		server, "GET /secure/thread HTTP/1.1\r\nHost: other.test\r\nConnection: close\r\n\r\n", response
	);
	test_check (!strncmp (response, "HTTP/1.1 200 ", 13), response);

	secure_server_stop (server);

	free (response);

}

// where the first frame of a type in a stream is in these bytes, their length without one
static size_t secure_h2_find (const u8 *bytes, const size_t length, const u8 type, const u32 stream) {

	size_t at = 0;
	while ((at + SECURE_H2_HEADER_SIZE) <= length) {
		const size_t id = (secure_wire_length (bytes + at + 5) << 16) | secure_wire_length (bytes + at + 7);
		if ((bytes[at + 3] == type) && (id == stream)) return at;

		at += SECURE_H2_HEADER_SIZE + ((size_t) bytes[at] << 16) + secure_wire_length (bytes + at + 1);
	}

	return length;

}

// a client of HTTP/2 in clear text that knew it before: its request is redirected in its stream, and it is told at once
// that its connection goes away. A request that it had already sent is redirected too (RFC 9113 section 6.8), after it
static void test_secure_https_redirect_http2 (void) {

	secure_clear = true;
	secure_https_set = secure_https_redirect_set;
	SecureServer *server = secure_h2_server_start (NULL);
	secure_https_set = NULL;
	secure_clear = false;

	u8 bytes[SECURE_HTTPS_SIZE];
	size_t size = secure_h2_hello (bytes);

	const int fd = secure_connect (server->port);
	test_check_int_eq ((int) send (fd, bytes, size, MSG_NOSIGNAL), (int) size, NULL);

	size_t length = 0;
	ssize_t received = 1;
	while ((received > 0) && (secure_h2_find (bytes, length, SECURE_H2_HEADERS, SECURE_H2_STREAM) == length)) {
		received = recv (fd, bytes + length, sizeof (bytes) - length, 0);
		if (received > 0) length += (size_t) received;
	}

	test_check (received > 0, "the request was not answered");

	// the cerver can have closed it already
	u8 next[SECURE_H2_BODY_SIZE * 2];
	size = secure_h2_get (next, SECURE_H2_STREAM + 2, "/secure/thread");
	(void) send (fd, next, size, MSG_NOSIGNAL);

	while ((received > 0) && (length < sizeof (bytes))) {
		received = recv (fd, bytes + length, sizeof (bytes) - length, 0);
		if (received > 0) length += (size_t) received;
	}

	(void) close (fd);

	const size_t gone = secure_h2_find (bytes, length, SECURE_H2_GOAWAY, 0);
	test_check (gone < length, "the client was not told that its connection goes away");
	test_check (
		gone < secure_h2_find (bytes, length, SECURE_H2_HEADERS, SECURE_H2_STREAM + 2),
		"the connection went on after its redirect"
	);

	// the route is never answered in clear text
	test_check_unsigned_eq (
		(unsigned int) secure_h2_find (bytes, length, SECURE_H2_DATA, SECURE_H2_STREAM), (unsigned int) length, NULL
	);
	test_check_unsigned_eq (
		(unsigned int) secure_h2_find (bytes, length, SECURE_H2_DATA, SECURE_H2_STREAM + 2), (unsigned int) length, NULL
	);

	secure_server_stop (server);

}

// a cerver whose listener has TLS does not start when it redirects to https
static void test_secure_https_redirect_circles (void) {

	Cerver *cerver = cerver_create_web ("secure-circles", (u16) secure_port++, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);
	cerver_set_events_backend (cerver, test_events_backend ());

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, secure_certificates.server_chain, secure_certificates.server_key), 0, NULL
	);
	test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);

	test_check_unsigned_eq (
		cerver_http_set_https_redirect (cerver_http_get (cerver), CERVER_LISTENER_MAIN, "site.test", 0), 0, NULL
	);

	test_check_unsigned_eq (cerver_start (cerver), 1, "a cerver that redirects to itself started");

	(void) cerver_teardown (cerver);

}

static void secure_https_hsts_set (CerverHttp *http_cerver) {

	test_check_unsigned_eq (cerver_http_set_hsts (NULL, 60, false, false), 1, NULL);
	test_check_unsigned_eq (
		cerver_http_set_hsts (http_cerver, CERVER_HTTP_HSTS_PRELOAD_MAX_AGE, false, true), 1, "a preload without subdomains"
	);
	test_check_unsigned_eq (
		cerver_http_set_hsts (http_cerver, CERVER_HTTP_HSTS_PRELOAD_MAX_AGE - 1, true, true), 1, "a short preload"
	);

	test_check_unsigned_eq (
		cerver_http_set_hsts (http_cerver, CERVER_HTTP_HSTS_PRELOAD_MAX_AGE, true, true), 0, NULL
	);

}

// a response over TLS has the header once the application asks for it, and none without that
static void test_secure_https_hsts (void) {

	for (unsigned int asked = 0; asked < 2; asked++) {
		secure_https_set = asked ? secure_https_hsts_set : NULL;
		SecureServer *server = secure_server_start (NULL);
		secure_https_set = NULL;

		SecureClient *client = secure_client_connect (server);
		secure_client_send (client, "GET /secure/thread HTTP/1.1\r\nHost: localhost\r\n\r\n");

		SecureAnswer answer;
		(void) memset (&answer, 0, sizeof (SecureAnswer));
		test_check_true (secure_client_answer (client, &answer));
		test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);

		static const char expected[] = SECURE_HTTPS_HSTS "max-age=31536000; includeSubDomains; preload\r\n";
		const bool found = memmem (client->plain, answer.size, expected, sizeof (expected) - 1) != NULL;
		const bool any = memmem (client->plain, answer.size, SECURE_HTTPS_HSTS, sizeof (SECURE_HTTPS_HSTS) - 1) != NULL;

		test_check_int_eq ((int) found, (int) asked, NULL);
		test_check_int_eq ((int) any, (int) asked, NULL);

		secure_client_delete (client);
		secure_server_stop (server);
	}

}

#pragma endregion

#pragma region alpn

// the only version of the next clients with a name, 0 for any
static int secure_named_version = 0;
// they are asked for a second hello, and the name that it has
static bool secure_named_retries = false;
static const char *secure_named_second = NULL;

// a client that asks for a name, or for none, and can resume a session
static SecureClient *secure_named_client (
	const SecureServer *server, const char *server_name, struct ssl_session_st *session, const bool http2
) {

	SecureClient *client = (SecureClient *) calloc (1, sizeof (SecureClient));
	test_check_ptr (client);

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));

	options.server_name = server_name;
	options.min_version = secure_named_version;
	options.max_version = secure_named_version;
	options.retries = secure_named_retries;
	options.second_name = secure_named_second;
	options.authority = secure_certificates.authority;
	options.session = session;
	options.alpn = http2 ? secure_alpn_wire_both : NULL;
	options.alpn_size = http2 ? (unsigned int) sizeof (secure_alpn_wire_both) : 0;

	client->raw = raw_tls_create (&options);
	test_check_ptr (client->raw);

	client->plain = (char *) malloc (SECURE_PLAIN_SIZE);
	test_check_ptr (client->plain);

	client->fd = secure_connect (server->port);

	return client;

}

// the settings of a cerver offer HTTP/2 and not HTTP/1.1: a client that chose no protocol in its handshake is not
// answered, and is counted; with the two of them it is one of HTTP/1.1
static void test_secure_alpn_missing (void) {

	static const char *offers[] = { "h2", "h2,http/1.1" };

	for (unsigned int index = 0; index < 2; index++) {
		const bool answered = (index == 1);

		const SecureOptions options = { offers[index], 0, 0, 0, 0, 0, 0, false };
		SecureServer *server = secure_h2_server_start (&options);

		// one that chose HTTP/2 is always served
		SecureClient *client = secure_h2_connect (server, RAW_TLS_VERSION_ANY);
		u8 hello[SECURE_H2_BODY_SIZE * 2];
		const size_t length = secure_h2_hello (hello);
		test_check_int_eq (raw_tls_write (client->raw, hello, length), RAW_TLS_STEP_DONE, NULL);
		secure_client_flush (client);
		secure_h2_answered (client, NULL);
		secure_client_delete (client);

		client = secure_named_client (server, SECURE_SERVER_NAME, NULL, false);
		test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
		secure_client_send (client, secure_thread_request);

		SecureAnswer answer;
		(void) memset (&answer, 0, sizeof (SecureAnswer));
		test_check_int_eq ((int) secure_client_answer (client, &answer), (int) answered, offers[index]);
		if (answered) test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);
		test_check_false (client->timed_out);
		secure_client_delete (client);

		TlsStats stats;
		(void) memset (&stats, 0, sizeof (stats));
		test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);
		test_check_unsigned_eq ((unsigned int) stats.alpn_missing, answered ? 0 : 1, offers[index]);

		secure_server_stop (server);
	}

}

#pragma endregion

#pragma region misdirected

typedef struct SecureHost {

	// the name that the client asks for in its handshake, NULL without one
	const char *server_name;
	const char *host;
	bool answered;

} SecureHost;

// asks twice for a host in a connection of HTTP/2 whose handshake is done, from the stream that was not used yet: a
// request that was rejected does not end the connection of the others
static void secure_host_check (SecureClient *client, u32 *next, const char *name, const bool answered) {

	u8 bytes[SECURE_H2_BODY_SIZE * 2];
	size_t length = 0;
	if (*next == SECURE_H2_STREAM) {
		length = sizeof (SECURE_H2_PREFACE) - 1;
		(void) memcpy (bytes, SECURE_H2_PREFACE, length);
		length += secure_h2_write (bytes + length, SECURE_H2_SETTINGS, 0, 0, NULL, 0);
	}

	for (unsigned int turn = 0; turn < 2; turn++) {
		const u32 stream = *next;
		*next += 2;

		length += secure_h2_get_host (bytes + length, stream, "/secure/replay", name);
		test_check_int_eq (raw_tls_write (client->raw, bytes, length), RAW_TLS_STEP_DONE, NULL);
		secure_client_flush (client);
		length = 0;

		char body[SECURE_H2_BODY_SIZE] = { 0 };
		size_t size = 0;
		test_check (secure_h2_response (client, stream, body, sizeof (body) - 1, &size, NULL), name);

		if (answered) test_check_int_eq (strcmp (body, SECURE_REPLAY_LATE), 0, name);
		else test_check (strstr (body, "Misdirected") != NULL, name);
	}

}

// a client of HTTP/2 that asked for a name only sends the requests of the hosts that the certificate of its
// connection has: the others get a 421, also the one of another certificate of the cerver, and its connection goes
// on. Without a name, with a host that is an IP, and with HTTP/1.1, the host is not judged
static void test_secure_misdirected (void) {

	static const SecureHost hosts[] = {
		{ "localhost", "localhost", true },
		{ "localhost", "LOCALHOST:8443", true },
		{ "localhost", "localhost.:8443", true },
		{ "localhost", "127.0.0.1:8443", true },
		{ "localhost", "[::1]:8443", true },
		{ "localhost", "other.test", false },
		{ "nobody.test", "NoBody.test.:8443", true },
		{ "nobody.test", "other.test", false },
		{ "localhost", "a.wild.test", false },
		{ "a.wild.test", "b.wild.test", true },
		{ "a.wild.test", "x.b.wild.test", false },
		{ "a.wild.test", "wild.test", false },
		{ "a.wild.test", "localhost", false },
		{ NULL, "other.test", true }
	};

	secure_wildcard = true;
	SecureServer *server = secure_h2_server_start (NULL);
	secure_wildcard = false;

	for (unsigned int index = 0; index < (sizeof (hosts) / sizeof (hosts[0])); index++) {
		const SecureHost *host = &hosts[index];

		SecureClient *client = secure_named_client (server, host->server_name, NULL, true);
		test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, host->host);

		u32 next = SECURE_H2_STREAM;
		secure_host_check (client, &next, host->host, host->answered);

		secure_client_delete (client);
	}

	SecureClient *client = secure_named_client (server, SECURE_SERVER_NAME, NULL, false);
	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	secure_client_send (client, "GET /secure/replay HTTP/1.1\r\nHost: other.test\r\n\r\n");

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));
	test_check_true (secure_client_answer (client, &answer));
	test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);
	secure_client_delete (client);

	secure_server_stop (server);

}

// a session of a name, that is offered with another one and then with its own
static void secure_resumed_check (const SecureServer *server, const char *name, const char *other) {

	SecureClient *first = secure_named_client (server, name, NULL, true);
	test_check_int_eq (secure_client_handshake (first, true), RAW_TLS_STEP_DONE, NULL);
	u32 next = SECURE_H2_STREAM;
	secure_host_check (first, &next, name ? name : SECURE_SERVER_NAME, true);

	struct ssl_session_st *session = raw_tls_session_get (first->raw);
	struct ssl_session_st *again = raw_tls_session_get (first->raw);
	test_check_ptr (session);
	test_check_ptr (again);
	raw_tls_close (first->raw);
	secure_client_flush (first);
	secure_client_delete (first);

	SecureClient *second = secure_named_client (server, other, session, true);
	test_check_int_eq (secure_client_handshake (second, true), RAW_TLS_STEP_DONE, NULL);
	test_check_false (raw_tls_resumed (second->raw));

	// the certificate of its own name, or the default one of the cerver
	const bool wildcard = other && !strcmp (other, "a.wild.test");
	test_check_true (raw_tls_covers (second->raw, wildcard ? other : SECURE_SERVER_NAME));

	next = SECURE_H2_STREAM;
	secure_host_check (second, &next, other ? other : SECURE_SERVER_NAME, true);
	if (name && other) secure_host_check (second, &next, name, false);
	secure_client_delete (second);

	// the session is a good one with its own name
	SecureClient *same = secure_named_client (server, name, again, true);
	test_check_int_eq (secure_client_handshake (same, true), RAW_TLS_STEP_DONE, NULL);
	test_check_true (raw_tls_resumed (same->raw));
	secure_client_delete (same);

	raw_tls_session_free (again);
	raw_tls_session_free (session);

}

// a session that is offered with another name is not resumed (RFC 6066 section 3): the requests of that client are
// judged by the name of its own handshake and the certificate that it has there, never by the ones of the session.
// With tickets, with the cache of the cerver, and with a client that is asked for a second hello
static void test_secure_misdirected_resumed (void) {

	static const char *names[][2] = {
		{ "nobody.test", "localhost" },
		{ "localhost", "a.wild.test" },
		{ "a.wild.test", "nobody.test" },
		{ "a.wild.test", NULL },
		{ NULL, "a.wild.test" }
	};

	static const RawTlsVersion versions[] = { RAW_TLS_VERSION_1_2, RAW_TLS_VERSION_1_3 };

	for (unsigned int cached = 0; cached < 2; cached++) {
		secure_wildcard = true;
		secure_cached = (cached == 1);
		SecureServer *server = secure_h2_server_start (NULL);
		secure_wildcard = false;
		secure_cached = false;

		for (size_t version = 0; version < (sizeof (versions) / sizeof (versions[0])); version++) {
			secure_named_version = raw_tls_versions (versions[version]);

			for (unsigned int retries = 0; retries < 2; retries++) {
				secure_named_retries = (retries == 1);

				for (size_t index = 0; index < (sizeof (names) / sizeof (names[0])); index++) {
					secure_resumed_check (server, names[index][0], names[index][1]);
				}
			}
		}

		secure_named_retries = false;
		secure_named_version = 0;
		secure_server_stop (server);
	}

}

// a hello of TLS 1.2: the header of its record and the place of the length in it, the one of its message, where its
// session is, and the header of an extension
#define SECURE_HELLO_RECORD			5
#define SECURE_HELLO_RECORD_LENGTH	3
#define SECURE_HELLO_MESSAGE		4
#define SECURE_HELLO_SESSION		43
#define SECURE_HELLO_EXTENSION		4

// the most bytes of a hello of a test, and an extension of SNI whose name has 256
#define SECURE_HELLO_SIZE			8192
#define SECURE_HELLO_NAME_SIZE		261

#define SECURE_RECORD_CIPHER		20
#define SECURE_RECORD_ALERT			21
#define SECURE_MESSAGE_CERTIFICATE	11

// how a cerver answers a hello of TLS 1.2 that offers a session
typedef enum SecureHelloAnswer {

	SECURE_HELLO_NONE = 0,
	// a handshake with its certificate
	SECURE_HELLO_WHOLE = 1,
	SECURE_HELLO_RESUMED = 2,
	SECURE_HELLO_OTHER = 3,
	// the alerts, with their values (RFC 8446 section 6)
	SECURE_HELLO_DECODE_ERROR = 50,
	SECURE_HELLO_UNRECOGNIZED_NAME = 112

} SecureHelloAnswer;

static void secure_wire_length_set (u8 *bytes, const size_t length) {

	bytes[0] = (u8) (length >> 8);
	bytes[1] = (u8) (length & 0xff);

}

// a hello, in its only record, with these bytes in its extension of SNI; returns its new size
static size_t secure_hello_name (const u8 *hello, const size_t size, const u8 *name, const size_t name_size, u8 *output) {

	// the headers of the record and of the message, the version and the random
	size_t at = SECURE_HELLO_SESSION;
	at += 1 + (size_t) hello[at];
	at += 2 + secure_wire_length (hello + at);
	at += 1 + (size_t) hello[at];

	const size_t extensions = at;
	at += 2;

	(void) memcpy (output, hello, at);
	size_t length = at;

	bool found = false;
	while (at < size) {
		const size_t whole = SECURE_HELLO_EXTENSION + secure_wire_length (hello + at + 2);

		// the type of SNI is 0
		if (!secure_wire_length (hello + at)) {
			found = true;
			secure_wire_length_set (output + length, 0);
			secure_wire_length_set (output + length + 2, name_size);
			(void) memcpy (output + length + SECURE_HELLO_EXTENSION, name, name_size);
			length += SECURE_HELLO_EXTENSION + name_size;
		}

		else {
			(void) memcpy (output + length, hello + at, whole);
			length += whole;
		}

		at += whole;
	}

	test_check_true (found);
	test_check_unsigned_eq ((unsigned int) at, (unsigned int) size, NULL);

	secure_wire_length_set (output + extensions, length - extensions - 2);
	secure_wire_length_set (output + SECURE_HELLO_RECORD_LENGTH, length - SECURE_HELLO_RECORD);
	output[SECURE_HELLO_RECORD + 1] = 0;
	secure_wire_length_set (output + SECURE_HELLO_RECORD + 2, length - SECURE_HELLO_RECORD - SECURE_HELLO_MESSAGE);

	return length;

}

// the first thing in the answer that tells how the handshake goes on
static SecureHelloAnswer secure_hello_answer (const u8 *bytes, const size_t length) {

	SecureHelloAnswer answer = SECURE_HELLO_NONE;

	size_t at = 0;
	while (!answer && ((at + SECURE_HELLO_RECORD) <= length)) {
		const size_t size = secure_wire_length (bytes + at + SECURE_HELLO_RECORD_LENGTH);
		const u8 *record = bytes + at + SECURE_HELLO_RECORD;
		if ((at + SECURE_HELLO_RECORD + size) > length) break;

		if (bytes[at] == SECURE_RECORD_ALERT) {
			// its level and what it says
			const u8 alert = (size > 1) ? record[1] : 0;
			answer = SECURE_HELLO_OTHER;
			if (alert == (u8) SECURE_HELLO_DECODE_ERROR) answer = SECURE_HELLO_DECODE_ERROR;
			if (alert == (u8) SECURE_HELLO_UNRECOGNIZED_NAME) answer = SECURE_HELLO_UNRECOGNIZED_NAME;
		}

		else if (bytes[at] == SECURE_RECORD_CIPHER) answer = SECURE_HELLO_RESUMED;

		size_t message = 0;
		while (!answer && ((message + SECURE_HELLO_MESSAGE) <= size)) {
			if (record[message] == SECURE_MESSAGE_CERTIFICATE) answer = SECURE_HELLO_WHOLE;
			message += SECURE_HELLO_MESSAGE + secure_wire_length (record + message + 2);
		}

		at += SECURE_HELLO_RECORD + size;
	}

	return answer;

}

static SecureHelloAnswer secure_hello_offer (
	const SecureServer *server, struct ssl_session_st *session, const u8 *name, const size_t name_size
) {

	SecureClient *client = secure_named_client (server, SECURE_SERVER_NAME, session, true);
	test_check_int_eq (raw_tls_handshake (client->raw), RAW_TLS_STEP_READ, NULL);

	u8 hello[SECURE_HELLO_SIZE];
	u8 renamed[SECURE_HELLO_SIZE + SECURE_HELLO_NAME_SIZE];
	const size_t size = raw_tls_take (client->raw, hello, sizeof (hello));
	test_check (size && (size < sizeof (hello)), "the hello is not whole");

	const size_t length = secure_hello_name (hello, size, name, name_size, renamed);
	test_check_int_eq ((int) send (client->fd, renamed, length, MSG_NOSIGNAL), (int) length, NULL);

	u8 bytes[SECURE_HELLO_SIZE];
	size_t received = 0;
	SecureHelloAnswer answer = SECURE_HELLO_NONE;
	ssize_t result = 1;
	while (!answer && (result > 0) && (received < sizeof (bytes))) {
		result = recv (client->fd, bytes + received, sizeof (bytes) - received, 0);
		if (result > 0) {
			received += (size_t) result;
			answer = secure_hello_answer (bytes, received);
		}
	}

	secure_client_delete (client);

	return answer;

}

// a hello of TLS 1.2 that offers a good session with a name that is not well formed: the provider does not check
// all of it when it resumes, so it has to be a session that is not resumed
static void test_secure_hello_names (void) {

	SecureServer *server = secure_h2_server_start (NULL);
	secure_named_version = raw_tls_versions (RAW_TLS_VERSION_1_2);

	SecureClient *first = secure_named_client (server, SECURE_SERVER_NAME, NULL, true);
	test_check_int_eq (secure_client_handshake (first, true), RAW_TLS_STEP_DONE, NULL);
	struct ssl_session_st *session = raw_tls_session_get (first->raw);
	test_check_ptr (session);
	raw_tls_close (first->raw);
	secure_client_flush (first);
	secure_client_delete (first);

	// the length of the list, the type, the length of the name and the name
	static const u8 good[] = { 0, 12, 0, 0, 9, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't' };
	static const u8 empty[] = { 0, 3, 0, 0, 0 };
	static const u8 zero[] = { 0, 14, 0, 0, 11, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't', 0, 'x' };
	static const u8 ends_zero[] = { 0, 13, 0, 0, 10, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't', 0 };
	static const u8 other_type[] = { 0, 12, 1, 0, 9, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't' };
	static const u8 short_list[] = { 0, 11, 0, 0, 9, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't' };

	u8 large[SECURE_HELLO_NAME_SIZE];
	(void) memset (large, 'a', sizeof (large));
	secure_wire_length_set (large, sizeof (large) - 2);
	large[2] = 0;
	secure_wire_length_set (large + 3, sizeof (large) - 5);

	// the hello that is written again is a good one
	test_check_int_eq ((int) secure_hello_offer (server, session, good, sizeof (good)), SECURE_HELLO_RESUMED, NULL);

	// an empty name is a name for the provider
	test_check_int_eq ((int) secure_hello_offer (server, session, empty, sizeof (empty)), SECURE_HELLO_WHOLE, NULL);

	test_check_int_eq (
		(int) secure_hello_offer (server, session, zero, sizeof (zero)), SECURE_HELLO_UNRECOGNIZED_NAME, NULL
	);
	test_check_int_eq (
		(int) secure_hello_offer (server, session, ends_zero, sizeof (ends_zero)), SECURE_HELLO_UNRECOGNIZED_NAME, NULL
	);
	test_check_int_eq (
		(int) secure_hello_offer (server, session, large, sizeof (large)), SECURE_HELLO_UNRECOGNIZED_NAME, NULL
	);
	test_check_int_eq (
		(int) secure_hello_offer (server, session, other_type, sizeof (other_type)), SECURE_HELLO_DECODE_ERROR, NULL
	);
	test_check_int_eq (
		(int) secure_hello_offer (server, session, short_list, sizeof (short_list)), SECURE_HELLO_DECODE_ERROR, NULL
	);

	// none of them spoiled the session
	test_check_int_eq ((int) secure_hello_offer (server, session, good, sizeof (good)), SECURE_HELLO_RESUMED, NULL);

	raw_tls_session_free (session);
	secure_named_version = 0;
	secure_server_stop (server);

}

// a client that asks for another name in its second hello has the certificate of that one, also when it is the
// default one of the cerver
static void test_secure_second_name (void) {

	secure_wildcard = true;
	SecureServer *server = secure_h2_server_start (NULL);
	secure_wildcard = false;

	secure_named_retries = true;
	secure_named_second = "nobody.test";
	SecureClient *client = secure_named_client (server, "a.wild.test", NULL, true);
	secure_named_retries = false;
	secure_named_second = NULL;

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	u32 next = SECURE_H2_STREAM;
	secure_host_check (client, &next, "nobody.test", true);
	secure_host_check (client, &next, SECURE_SERVER_NAME, true);
	secure_host_check (client, &next, "a.wild.test", false);
	secure_client_delete (client);

	secure_server_stop (server);

}

#pragma endregion

#pragma region early

#define SECURE_REPLAY_GET	"GET /secure/replay HTTP/1.1\r\nHost: localhost\r\n\r\n"

// a client whose first bytes are the early data of its session: a session that allows it is taken once, so each one
// has a new session
static SecureClient *secure_early_connect (
	const SecureServer *server, const bool http2, const void *bytes, const size_t length
) {

	SecureClient *first = secure_named_client (server, SECURE_SERVER_NAME, NULL, http2);
	test_check_int_eq (secure_client_handshake (first, true), RAW_TLS_STEP_DONE, NULL);

	if (http2) {
		u8 hello[SECURE_H2_BODY_SIZE * 2];
		const size_t size = secure_h2_hello (hello);
		test_check_int_eq (raw_tls_write (first->raw, hello, size), RAW_TLS_STEP_DONE, NULL);
		secure_client_flush (first);
		secure_h2_answered (first, NULL);
	}

	else {
		secure_mutual_get (first, "/secure/replay", SECURE_STATUS_OK, SECURE_REPLAY_LATE);
	}

	struct ssl_session_st *session = raw_tls_session_get (first->raw);
	test_check_ptr (session);
	test_check (raw_tls_session_is_resumable (session), "the cerver gave no ticket");

	// without the end of its session, the cerver would forget it
	raw_tls_close (first->raw);
	secure_client_flush (first);
	(void) secure_client_end (first);
	secure_client_delete (first);

	SecureClient *client = secure_named_client (server, SECURE_SERVER_NAME, session, http2);
	raw_tls_session_free (session);

	test_check_int_eq (raw_tls_write_early (client->raw, bytes, length), RAW_TLS_STEP_DONE, NULL);
	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	test_check (raw_tls_early_accepted (client->raw), "the cerver did not take the early data");

	return client;

}

// the next answer of a client: its status, and its body when it is asked for
static void secure_early_answered (
	SecureClient *client, SecureAnswer *answer, const unsigned int status, const char *body
) {

	test_check_true (secure_client_answer (client, answer));
	test_check_unsigned_eq (answer->status, status, body);

	if (body) {
		test_check_unsigned_eq ((unsigned int) answer->body_length, (unsigned int) strlen (body), body);
		test_check_int_eq (strncmp (answer->body, body, strlen (body)), 0, body);
	}

}

// a request that starts in the early data of its client is known as one, also when others are before it, when its
// end came after the handshake or when it is of HTTP/2; the one that starts after it is not. Only a request that can
// be sent again is answered: one with a body or with an upgrade gets a 425
static void test_secure_early (void) {

	secure_early_data = true;
	SecureServer *server = secure_h2_server_start (NULL);
	secure_early_data = false;

	SecureAnswer answer;

	// two in a pipeline, and one that its client sends after its handshake
	static const char two[] = SECURE_REPLAY_GET SECURE_REPLAY_GET;
	SecureClient *client = secure_early_connect (server, false, two, sizeof (two) - 1);
	secure_client_send (client, SECURE_REPLAY_GET);

	(void) memset (&answer, 0, sizeof (SecureAnswer));
	secure_early_answered (client, &answer, SECURE_STATUS_OK, SECURE_REPLAY_EARLY);
	secure_early_answered (client, &answer, SECURE_STATUS_OK, SECURE_REPLAY_EARLY);
	secure_early_answered (client, &answer, SECURE_STATUS_OK, SECURE_REPLAY_LATE);
	secure_client_delete (client);

	// the head of a request goes on after the handshake, with another one after it
	static const char half[] = "GET /secure/replay HTTP/1.1\r\nHo";
	client = secure_early_connect (server, false, half, sizeof (half) - 1);
	secure_client_send (client, "st: localhost\r\n\r\n" SECURE_REPLAY_GET);

	(void) memset (&answer, 0, sizeof (SecureAnswer));
	secure_early_answered (client, &answer, SECURE_STATUS_OK, SECURE_REPLAY_EARLY);
	secure_early_answered (client, &answer, SECURE_STATUS_OK, SECURE_REPLAY_LATE);
	secure_client_delete (client);

	static const char *rejected[] = {
		"POST /secure/replay HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody",
		"POST /secure/replay HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n",
		"GET /secure/replay HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody",
		"GET /secure/ping/socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
	};

	for (unsigned int index = 0; index < (sizeof (rejected) / sizeof (rejected[0])); index++) {
		client = secure_early_connect (server, false, rejected[index], strlen (rejected[index]));

		(void) memset (&answer, 0, sizeof (SecureAnswer));
		secure_early_answered (client, &answer, SECURE_STATUS_TOO_EARLY, NULL);
		secure_client_delete (client);
	}

	// a stream of the early data and one after it
	u8 bytes[SECURE_H2_BODY_SIZE * 2];
	size_t length = sizeof (SECURE_H2_PREFACE) - 1;
	(void) memcpy (bytes, SECURE_H2_PREFACE, length);
	length += secure_h2_write (bytes + length, SECURE_H2_SETTINGS, 0, 0, NULL, 0);
	length += secure_h2_get (bytes + length, SECURE_H2_STREAM, "/secure/replay");

	client = secure_early_connect (server, true, bytes, length);

	static const char *expected[] = { SECURE_REPLAY_EARLY, SECURE_REPLAY_LATE };
	for (unsigned int index = 0; index < 2; index++) {
		const u32 stream = SECURE_H2_STREAM + (index * 2);
		if (index) {
			length = secure_h2_get (bytes, stream, "/secure/replay");
			test_check_int_eq (raw_tls_write (client->raw, bytes, length), RAW_TLS_STEP_DONE, NULL);
			secure_client_flush (client);
		}

		char body[SECURE_H2_BODY_SIZE] = { 0 };
		size_t size = 0;
		test_check_true (secure_h2_response (client, stream, body, sizeof (body) - 1, &size, NULL));
		test_check_int_eq (strcmp (body, expected[index]), 0, expected[index]);
	}

	secure_client_delete (client);

	// four in the early data of HTTP/1.1 and HTTP/2 were answered, the others were rejected
	TlsStats stats;
	(void) memset (&stats, 0, sizeof (stats));
	test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.early_data_accepted, 4, NULL);
	test_check_unsigned_eq (
		(unsigned int) stats.early_data_rejected, (unsigned int) (sizeof (rejected) / sizeof (rejected[0])), NULL
	);

	secure_server_stop (server);

}

#pragma endregion

#pragma region updates

// a key update of the client, in a record of its own that stays in its session
static bool secure_client_update (SecureClient *client, const bool requested) {

	return raw_tls_key_update (client->raw, requested) && (raw_tls_handshake (client->raw) == RAW_TLS_STEP_DONE);

}

// what the cerver sent, without waiting for it
// returns the bytes of its socket
static size_t secure_client_poll (SecureClient *client) {

	char chunk[SECURE_CHUNK_SIZE];

	const ssize_t received = recv (client->fd, chunk, sizeof (chunk), MSG_DONTWAIT);
	if (received > 0) {
		if (!raw_tls_give (client->raw, chunk, (size_t) received)) client->failed = true;

		secure_client_decrypt (client);
	}

	else if (!received) {
		client->ended = true;
	}

	return (received > 0) ? (size_t) received : 0;

}

// the key updates of a client are records without data for its connection. Each one in the segment of a request:
// the request is answered, with the new keys of the cerver when the update asked for them; also when the update
// arrived alone, some time before its request
static void test_secure_key_updates (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_connect (server);

	for (unsigned int round = 0; round < SECURE_UPDATE_ROUNDS; round++) {
		const bool pool = (round % 4) >= 2;

		test_check_true (secure_client_update (client, (round % 2) == 0));

		secure_client_thread (
			client, pool ? secure_pool_request : secure_thread_request, pool ? SECURE_POOL_THREAD : SECURE_EVENTS_THREAD
		);
	}

	// one alone that asks for the keys of the cerver, and a request later
	test_check_true (secure_client_update (client, true));
	secure_client_flush (client);

	secure_pause ();
	(void) secure_client_poll (client);

	test_check_false (client->failed);
	test_check_false (client->closed);
	test_check_unsigned_eq ((unsigned int) client->length, 0, "data for a key update");

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	secure_client_delete (client);

	secure_server_stop (server);

}

// the next response of the client, that a thread of the loop wrote
static void secure_client_expect (SecureClient *client) {

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	const bool answered = secure_client_answer (client, &answer);
	test_check (answered, "no response to a request of small records");

	if (answered) {
		test_check_unsigned_eq (answer.status, SECURE_STATUS_OK, NULL);

		(void) memmove (client->plain, client->plain + answer.size, client->length - answer.size);
		client->length -= answer.size;
	}

}

// bytes in records of one byte each, that leave together with what is written after them
static void secure_client_write_small (SecureClient *client, const char *bytes, const size_t length) {

	for (size_t index = 0; index < length; index++) {
		test_check_int_eq (raw_tls_write (client->raw, bytes + index, 1), RAW_TLS_STEP_DONE, NULL);
	}

}

// records of one byte, more than the ones that a loop reads in a row, in one segment: its requests are answered, also
// the ones that wait for the next turn of their connection with nothing else in its socket; and a request that
// never ends has the time of a request, although its last bytes were read in another turn than their socket
static void test_secure_records_small (void) {

	const SecureOptions options = { NULL, 0, SECURE_REQUEST_TIMEOUT, 0, 0, 0, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *client = secure_client_connect (server);

	for (unsigned int index = 0; index < SECURE_SMALL_REQUESTS; index++) {
		secure_client_write_small (client, secure_thread_request, sizeof (secure_thread_request) - 1);
	}

	secure_client_flush (client);

	for (unsigned int index = 0; index < SECURE_SMALL_REQUESTS; index++) secure_client_expect (client);

	secure_client_write_small (client, secure_upgrade_request, SECURE_SMALL_PART);
	secure_client_flush (client);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	(void) secure_client_end (client);

	test_check_false (client->timed_out);
	test_check_true (secure_seconds_since (&start) < ((SECURE_REQUEST_TIMEOUT + 1) * test_time_scale ()));

	secure_client_delete (client);

	secure_server_stop (server);

}

// a body in records of one byte whose parts come one after the other for longer than the cerver waits for more bytes:
// each part gives its request more time, also when it takes more than a turn
static void test_secure_records_slow (void) {

	secure_idle_timeout = SECURE_SLOW_IDLE * test_time_scale ();
	SecureServer *server = secure_server_start (NULL);
	secure_idle_timeout = 0;

	SecureClient *client = secure_client_connect (server);

	char request[SECURE_SLOW_RECORDS * 2] = { 0 };
	(void) snprintf (
		request, sizeof (request), "POST /secure/upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: %d\r\n\r\n",
		SECURE_SLOW_PARTS * SECURE_SLOW_RECORDS
	);
	secure_client_send (client, request);

	char part[SECURE_SLOW_RECORDS];
	(void) memset (part, 'a', sizeof (part));

	const long step = SECURE_SLOW_STEP * (long) test_time_scale ();
	const struct timespec wait = { step / 1000, (step % 1000) * 1000000L };

	for (unsigned int index = 0; index < SECURE_SLOW_PARTS; index++) {
		(void) nanosleep (&wait, NULL);

		secure_client_write_small (client, part, sizeof (part));
		secure_client_flush (client);
	}

	secure_client_expect (client);

	secure_client_delete (client);

	secure_server_stop (server);

}

// the place that a response of the order has
static unsigned int secure_client_place (SecureClient *client) {

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	char place[SECURE_ORDER_SIZE] = { 0 };

	const bool answered = secure_client_answer (client, &answer) && (answer.body_length < sizeof (place));
	test_check (answered, "a request without its place");
	if (answered) (void) memcpy (place, answer.body, answer.body_length);

	return (unsigned int) strtoul (place, NULL, 10);

}

// the only loop of a cerver is held while two clients send a request each: the first one in records of one byte, more
// than the ones of a turn, the second one in one record. The first one has its turn before, and the second one is
// answered before it: its loop does not read all that a connection has before its other connections
static void test_secure_records_turns (void) {

	const SecureOptions options = { NULL, 0, 0, 0, 0, SECURE_BURST_LOOPS, 0, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *gate = secure_client_connect (server);
	SecureClient *small = secure_client_connect (server);
	SecureClient *whole = secure_client_connect (server);

	secure_client_thread (small, secure_thread_request, SECURE_EVENTS_THREAD);
	secure_client_thread (whole, secure_thread_request, SECURE_EVENTS_THREAD);

	__atomic_store_n (&secure_loop_gate_open, false, __ATOMIC_SEQ_CST);
	const unsigned int gates = __atomic_load_n (&secure_loop_gate_count, __ATOMIC_SEQ_CST);

	secure_client_send (gate, secure_loop_gate_request);
	test_check_unsigned_eq (
		test_wait_counter (&secure_loop_gate_count, gates + 1, SECURE_DEFERRED_WAIT * test_time_scale ()), gates + 1, NULL
	);

	char header[SECURE_TURN_HEADER] = { 0 };
	(void) memset (header, 'x', sizeof (header) - 1);

	char request[SECURE_TURN_HEADER * 2] = { 0 };
	(void) snprintf (
		request, sizeof (request), "GET /secure/order HTTP/1.1\r\nHost: localhost\r\nX-Turns: %s\r\n\r\n", header
	);

	secure_client_write_small (small, request, strlen (request));
	secure_client_flush (small);

	secure_pause ();

	secure_client_send (whole, secure_order_request);

	secure_pause ();

	__atomic_store_n (&secure_loop_gate_open, true, __ATOMIC_SEQ_CST);

	const unsigned int small_place = secure_client_place (small);
	const unsigned int whole_place = secure_client_place (whole);

	test_check (whole_place < small_place, "a client of small records was read whole before the other clients of its loop");

	secure_client_delete (gate);
	secure_client_delete (small);
	secure_client_delete (whole);

	secure_server_stop (server);

}

// an upgrade whose request ends in each one of the reads around the last one that a loop takes in a row, with a
// frame after it in the same segment: the WebSocket goes on with what its TLS still has
static void test_secure_upgrade_turn (void) {

	SecureServer *server = secure_server_start (NULL);

	static const char text[] = "turn";

	for (size_t small = SECURE_TURN_READS - SECURE_TURN_AROUND; small <= (SECURE_TURN_READS + SECURE_TURN_AROUND); small++) {
		SecureClient *client = secure_client_connect (server);

		secure_client_write_small (client, secure_upgrade_request, small);
		secure_client_write (client, secure_upgrade_request + small);
		secure_ws_send (client, SECURE_WS_TEXT, text, sizeof (text) - 1);

		secure_ws_switched (client);
		secure_ws_expect (client, SECURE_WS_TEXT, text, sizeof (text) - 1);

		secure_ws_close (client);

		secure_client_delete (client);
	}

	secure_server_stop (server);

}

// a client of a WebSocket that sends as many key updates in a row as a cerver takes, with its message after them in
// the same segment: each message comes back. One that sends more of them is ended
static void test_secure_web_socket_key_updates_row (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_ws_open (server);

	const unsigned int closes = __atomic_load_n (&secure_web_socket_closes, __ATOMIC_SEQ_CST);

	static const char text[] = "row";

	for (unsigned int round = 0; round < SECURE_UPDATE_ROUNDS; round++) {
		for (unsigned int index = 0; index < SECURE_BURST_UPDATES_ROW; index++) {
			test_check_true (secure_client_update (client, false));
		}

		secure_ws_send (client, SECURE_WS_TEXT, text, sizeof (text) - 1);
		secure_ws_expect (client, SECURE_WS_TEXT, text, sizeof (text) - 1);
	}

	for (unsigned int index = 0; index <= SECURE_BURST_UPDATES_ROW; index++) {
		test_check_true (secure_client_update (client, false));
	}

	secure_client_flush (client);

	secure_ws_closed_wait (closes + 1);

	secure_client_delete (client);

	secure_server_stop (server);

}

// a client of TLS 1.2 that asks to renegotiate: its hello is a record without data for its connection, that the
// session of the cerver answers with an alert while it reads. The alert leaves then, it does not wait for a
// response to go with
static void test_secure_renegotiation (void) {

	SecureServer *server = secure_server_start (NULL);

	SecureClient *client = secure_client_create_version (server, NULL, 0, RAW_TLS_VERSION_1_2);

	test_check_int_eq (secure_client_handshake (client, true), RAW_TLS_STEP_DONE, NULL);
	test_check_int_eq (raw_tls_version (client->raw), raw_tls_versions (RAW_TLS_VERSION_1_2), NULL);

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	test_check_true (raw_tls_renegotiate (client->raw));
	test_check_int_eq (raw_tls_handshake (client->raw), RAW_TLS_STEP_READ, NULL);
	secure_client_flush (client);

	// the alert of the cerver arrives without anything else from its client
	test_check (secure_client_pump (client), "the answer to a renegotiation did not leave by itself");
	test_check_int_eq (raw_tls_handshake (client->raw), RAW_TLS_STEP_FAILED, "the client renegotiated");

	secure_client_delete (client);

	// and the cerver goes on
	client = secure_client_connect (server);
	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	secure_client_delete (client);

	secure_server_stop (server);

}

// an idle connection whose client only updates its keys: its records give its cerver nothing to handle, so they
// do not give the connection more time, and it ends when the cerver has kept it for its keep alive timeout
static void test_secure_key_updates_idle (void) {

	const SecureOptions options = { NULL, 0, 0, 0, 0, 0, SECURE_UPDATE_KEEP_ALIVE, false };
	SecureServer *server = secure_server_start (&options);

	SecureClient *client = secure_client_connect (server);

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	const struct timespec interval = { 0, SECURE_UPDATE_INTERVAL };

	unsigned int updates = 0;
	double elapsed = 0;
	while (!client->closed && !client->ended && !client->failed && (elapsed < SECURE_UPDATE_SECONDS)) {
		if (secure_client_update (client, false)) updates += 1;
		secure_client_flush (client);

		(void) nanosleep (&interval, NULL);

		(void) secure_client_poll (client);

		elapsed = secure_seconds_since (&start);
	}

	if (!client->closed) {
		(void) fprintf (stderr, "%u key updates in %.3f seconds and no close_notify\n", updates, elapsed);
	}

	test_check (client->closed, "key updates kept an idle connection past its keep alive timeout");
	test_check_false (client->failed);
	test_check_true (elapsed < SECURE_UPDATE_WAIT);
	test_check_true (elapsed >= (SECURE_UPDATE_KEEP_ALIVE / SECURE_MILLISECONDS / 2));
	test_check_true (updates > 1);

	secure_client_delete (client);

	secure_server_stop (server);

}

// what a client that keeps its loop busy does without a pause
typedef enum SecureBurstKind {

	// it sends key updates, many in each segment, with a byte of the body of a request each few of them
	SECURE_BURST_UPDATES_KIND		= 0,
	// it asks for the large body and reads it
	SECURE_BURST_DOWNLOAD_KIND		= 1,
	// it sends a request with a large body
	SECURE_BURST_UPLOAD_KIND		= 2,
	// it sends key updates and nothing else: its cerver ends its connection
	SECURE_BURST_FLOOD_KIND			= 3

} SecureBurstKind;

// a client that keeps the loop of its connection busy
typedef struct SecureBurst {

	const SecureServer *server;
	SecureBurstKind kind;
	pthread_t thread;

	// the test tells it to end
	bool stop;

	// the segments that its cerver took or the requests that it answered, and whether its cerver ended its
	// connection
	unsigned int segments;
	bool ended;

} SecureBurst;

// a segment of key updates, with bytes of a body between them or without anything else
static bool secure_burst_updates (SecureClient *client, const bool bytes) {

	bool updated = true;
	for (unsigned int index = 0; updated && (index < SECURE_BURST_UPDATES); index++) {
		updated = secure_client_update (client, false);

		if (updated && bytes && !((index + 1) % SECURE_BURST_UPDATES_ROW)) {
			updated = (raw_tls_write (client->raw, secure_big_body, 1) == RAW_TLS_STEP_DONE);
		}
	}

	secure_client_flush (client);

	(void) secure_client_poll (client);

	return updated;

}

// the large body, read whole
static bool secure_burst_download (SecureClient *client) {

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	secure_client_send (client, secure_big_request);

	const bool answered = secure_client_answer (client, &answer) && (answer.body_length == SECURE_BIG_SIZE);

	client->length = 0;

	return answered;

}

// a request with the large body, in records of the most plaintext that one takes, and its response
static bool secure_burst_upload (SecureClient *client) {

	SecureAnswer answer;
	(void) memset (&answer, 0, sizeof (SecureAnswer));

	bool written = (raw_tls_write (client->raw, secure_upload_head, sizeof (secure_upload_head) - 1) == RAW_TLS_STEP_DONE);

	for (size_t offset = 0; written && (offset < SECURE_BIG_SIZE); offset += SECURE_CHUNK_SIZE) {
		written = (raw_tls_write (client->raw, secure_big_body + offset, SECURE_CHUNK_SIZE) == RAW_TLS_STEP_DONE);

		if (!(offset % SECURE_PART_SIZE)) secure_client_flush (client);
	}

	secure_client_flush (client);

	const bool answered = written && secure_client_answer (client, &answer) && (answer.status == SECURE_STATUS_OK);

	client->length = 0;

	return answered;

}

static void *secure_burst_thread (void *burst_ptr) {

	SecureBurst *burst = (SecureBurst *) burst_ptr;

	SecureClient *client = secure_client_connect (burst->server);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	// the head of the request whose body has the bytes that go between its key updates
	if (burst->kind == SECURE_BURST_UPDATES_KIND) {
		(void) raw_tls_write (client->raw, secure_upload_head, sizeof (secure_upload_head) - 1);
	}

	// it ends by itself when its test does not come back
	const double seconds = SECURE_BURST_SECONDS * test_time_scale () * 2;

	while (
		!__atomic_load_n (&burst->stop, __ATOMIC_SEQ_CST)
		&& !client->ended && !client->failed && (secure_seconds_since (&start) < seconds)
	) {
		bool done = false;
		switch (burst->kind) {
			case SECURE_BURST_DOWNLOAD_KIND: done = secure_burst_download (client); break;
			case SECURE_BURST_UPLOAD_KIND: done = secure_burst_upload (client); break;
			case SECURE_BURST_FLOOD_KIND: done = secure_burst_updates (client, false); break;
			default: done = secure_burst_updates (client, true); break;
		}

		if (done && !client->ended && !client->failed) {
			(void) __atomic_add_fetch (&burst->segments, 1, __ATOMIC_SEQ_CST);
		}
	}

	__atomic_store_n (&burst->ended, client->ended || client->failed || client->closed, __ATOMIC_SEQ_CST);

	secure_client_delete (client);

	return NULL;

}

// clients that keep the one loop of a cerver busy, each one in its way, and what the loop does meanwhile for two
// other clients: the requests of one of them, that are answered in the time of a few reads, and the handshake of
// another one that never speaks, that ends when its timeout says
static void secure_busy (
	const SecureBurstKind *kinds, const unsigned int count, const unsigned int cut, const char *what
) {

	// its measured client makes thousands of requests through one connection
	const SecureOptions options = { NULL, SECURE_HANDSHAKE_TIMEOUT, 0, 0, 0, SECURE_BURST_LOOPS, 0, true };
	SecureServer *server = secure_server_start (&options);

	SecureClient *client = secure_client_connect (server);

	secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

	SecureBurst bursts[SECURE_BURST_CLIENTS];
	(void) memset (bursts, 0, sizeof (bursts));

	for (unsigned int index = 0; index < count; index++) {
		bursts[index].server = server;
		bursts[index].kind = kinds[index];

		test_check_int_eq (
			pthread_create (&bursts[index].thread, NULL, secure_burst_thread, &bursts[index]), 0, NULL
		);
	}

	// every one of them is at it
	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	unsigned int sending = 0;
	while ((sending < count) && (secure_seconds_since (&start) < (SECURE_BURST_SECONDS * test_time_scale ()))) {
		secure_pause ();

		sending = 0;
		for (unsigned int index = 0; index < count; index++) {
			if (
				(__atomic_load_n (&bursts[index].segments, __ATOMIC_SEQ_CST) > 1)
				|| __atomic_load_n (&bursts[index].ended, __ATOMIC_SEQ_CST)
			) {
				sending += 1;
			}
		}
	}

	// its client says nothing: the timer of its handshake ends it
	const int silent = secure_connect (server->port);

	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	unsigned int requests = 0;
	double worst = 0;
	double silence = 0;
	bool silenced = false;
	while (secure_seconds_since (&start) < SECURE_BURST_SECONDS) {
		struct timespec asked;
		(void) clock_gettime (CLOCK_MONOTONIC, &asked);

		secure_client_thread (client, secure_thread_request, SECURE_EVENTS_THREAD);

		const double latency = secure_seconds_since (&asked);
		if (latency > worst) worst = latency;

		requests += 1;

		// the alert of the cerver or the end of its socket
		char byte = 0;
		const ssize_t received = recv (silent, &byte, sizeof (byte), MSG_DONTWAIT | MSG_PEEK);
		if (!silenced && ((received >= 0) || ((errno != EAGAIN) && (errno != EWOULDBLOCK)))) {
			silence = secure_seconds_since (&start);
			silenced = true;
		}
	}

	unsigned int segments = 0;
	unsigned int ended = 0;
	for (unsigned int index = 0; index < count; index++) {
		__atomic_store_n (&bursts[index].stop, true, __ATOMIC_SEQ_CST);

		test_check_int_eq (pthread_join (bursts[index].thread, NULL), 0, NULL);

		segments += bursts[index].segments;
		if (bursts[index].ended) ended += 1;
	}

	(void) printf (
		"\t\t%s: %u requests, the worst one in %.3f seconds, a handshake timeout of %.3f in %.3f, %u rounds, %u cut\n",
		what, requests, worst, SECURE_HANDSHAKE_TIMEOUT / SECURE_MILLISECONDS, silence, segments, ended
	);

	test_check_unsigned_eq (sending, count, "not every client kept the loop busy");
	test_check_unsigned_eq (ended, cut, "the clients whose connection the cerver ended are not the ones of the test");
	test_check_true (requests >= SECURE_BURST_REQUESTS_LEAST);
	test_check (
		worst < (SECURE_BURST_LATENCY * test_time_scale ()), "a request waited for the other clients of its loop"
	);

	test_check (silenced, "the handshake of a client that never spoke did not end");
	test_check_true (silence >= (SECURE_HANDSHAKE_TIMEOUT / SECURE_MILLISECONDS / 2));
	test_check (
		silence < ((SECURE_HANDSHAKE_TIMEOUT / SECURE_MILLISECONDS) + (SECURE_BURST_LATENCY * test_time_scale ())),
		"a timer waited for the other clients of its loop"
	);

	(void) close (silent);

	secure_client_delete (client);

	secure_server_stop (server);

}

// clients that send key updates without a pause: the loop takes of each connection what one read of its socket
// gave and goes on with the other ones, however much they send
static void test_secure_key_updates_burst (void) {

	const SecureBurstKind kinds[SECURE_BURST_CLIENTS] = {
		SECURE_BURST_UPDATES_KIND, SECURE_BURST_UPDATES_KIND, SECURE_BURST_UPDATES_KIND
	};

	secure_busy (kinds, SECURE_BURST_CLIENTS, 0, "key updates");

}

// clients that send key updates and nothing else: their cerver ends their connections, and its other clients do
// not wait for them
static void test_secure_key_updates_flood (void) {

	const SecureBurstKind kinds[SECURE_BURST_CLIENTS] = {
		SECURE_BURST_FLOOD_KIND, SECURE_BURST_FLOOD_KIND, SECURE_BURST_FLOOD_KIND
	};

	secure_busy (kinds, SECURE_BURST_CLIENTS, SECURE_BURST_CLIENTS, "a flood of key updates");

}

// clients that read a large body as fast as the cerver encrypts it: the loop leaves a connection after some sends
static void test_secure_busy_downloads (void) {

	const SecureBurstKind kinds[SECURE_BURST_CLIENTS] = {
		SECURE_BURST_DOWNLOAD_KIND, SECURE_BURST_DOWNLOAD_KIND, SECURE_BURST_DOWNLOAD_KIND
	};

	secure_busy (kinds, SECURE_BURST_CLIENTS, 0, "downloads");

}

// and clients that send one as fast as the cerver reads it: the loop leaves a connection after each read
static void test_secure_busy_uploads (void) {

	const SecureBurstKind kinds[SECURE_BURST_CLIENTS] = {
		SECURE_BURST_UPLOAD_KIND, SECURE_BURST_UPLOAD_KIND, SECURE_BURST_UPLOAD_KIND
	};

	secure_busy (kinds, SECURE_BURST_CLIENTS, 0, "uploads");

}

#pragma endregion

void http_tests_secure (void) {

	(void) printf ("Testing HTTP secure...\n");

	test_certificates_create (&secure_certificates);

	secure_bodies_create ();

	test_run (test_secure_requests);
	test_run (test_secure_handshake_with_request);
	test_run (test_secure_pipeline);
	test_run (test_secure_held);
	test_run (test_secure_idle_blocks);
	test_run (test_secure_bodies);
	test_run (test_secure_held_sleeps);
	test_run (test_secure_held_wakes);
	test_run (test_secure_plaintext);
	test_run (test_secure_handshake_timeout);
	test_run (test_secure_handshake_behind);
	test_run (test_secure_half_behind);
	test_run (test_secure_handshake_trickle);
	test_run (test_secure_client_close);
	test_run (test_secure_garbage);
	test_run (test_secure_linger);
	test_run (test_secure_deferred_unanswered);
	test_run (test_secure_deferred_started);
	test_run (test_secure_stream_aborted);
	test_run (test_secure_unread);
	test_run (test_secure_unread_returned);
	test_run (test_secure_stop_pending);
	test_run (test_secure_evicted_queued);
	test_run (test_secure_parts_unread);
	test_run (test_secure_parts_slow);
	test_run (test_secure_renew);
	test_run (test_secure_upgrade);
	test_run (test_secure_upgrade_frames);
	test_run (test_secure_web_socket_large);
	test_run (test_secure_web_socket_garbage);
	test_run (test_secure_web_socket_ends);
	test_run (test_secure_web_socket_pool);
	test_run (test_secure_web_socket_ended);
	test_run (test_secure_web_socket_key_updates);
	test_run (test_secure_web_socket_drain);
	test_run (test_secure_web_socket_renegotiation);
	test_run (test_secure_web_socket_relay);
	test_run (test_secure_web_socket_small_frames);
	test_run (test_secure_web_socket_many);
	test_run (test_secure_web_socket_unread);
	test_run (test_secure_web_socket_frame_held);
	test_run (test_secure_web_socket_frame_turns);
	test_run (test_secure_web_socket_pong_held);
	test_run (test_secure_web_socket_retained);
	test_run (test_secure_alpn_http2);
	test_run (test_secure_alpn_reload);
	test_run (test_secure_http2);
	test_run (test_secure_http2_preface);
	test_run (test_secure_http2_invalid);
	test_run (test_secure_http2_not_guessed);
	test_run (test_secure_http2_ciphers);
	test_run (test_secure_http2_bodies);
	test_run (test_secure_http2_records);
	test_run (test_secure_http2_drain);
	test_run (test_secure_http2_reload);
	test_run (test_secure_http2_unread);
	test_run (test_secure_http2_unread_ended);
	test_run (test_secure_http2_unread_shutdown);
	test_run (test_secure_http2_ended_sending);
	test_run (test_secure_http2_file_cut);
	test_run (test_secure_file_cut);
	test_run (test_secure_file_range);
	test_run (test_secure_file_empty);
	test_run (test_secure_reset);
	test_run (test_secure_key_updates);
	test_run (test_secure_https_redirect);
	test_run (test_secure_https_redirect_http2);
	test_run (test_secure_https_redirect_circles);
	test_run (test_secure_https_hsts);
	test_run (test_secure_alpn_missing);
	test_run (test_secure_misdirected);
	test_run (test_secure_misdirected_resumed);
	test_run (test_secure_hello_names);
	test_run (test_secure_second_name);
	test_run (test_secure_early);
	test_run (test_secure_certificates);
	test_run (test_secure_certificates_refused);
	test_run (test_secure_certificates_left);
	test_run (test_secure_certificates_expired);
	test_run (test_secure_records_small);
	test_run (test_secure_records_slow);
	test_run (test_secure_records_turns);
	test_run (test_secure_upgrade_turn);
	test_run (test_secure_web_socket_key_updates_row);
	test_run (test_secure_renegotiation);
	test_run (test_secure_key_updates_idle);

	// what these four measure is how long a loop that is kept busy takes with its other clients, against clients
	// that run at the speed of the machine: under a runner that slows the cerver many times (valgrind, that sets the
	// scale of the times) the measure says nothing, and a client that only sends key updates is idle for a cerver
	// that ends it in a few seconds
	if (getenv (TEST_TIME_SCALE_VARIABLE)) {
		(void) printf (
			"\ttest_secure_key_updates_burst, test_secure_key_updates_flood, test_secure_busy_downloads and test_secure_busy_uploads are skipped: "
			"%s is set, the run is slowed and they measure times\n", TEST_TIME_SCALE_VARIABLE
		);
	}

	else {
		test_run (test_secure_key_updates_burst);
		test_run (test_secure_key_updates_flood);
		test_run (test_secure_busy_downloads);
		test_run (test_secure_busy_uploads);
	}

	secure_bodies_delete ();

	test_certificates_delete (&secure_certificates);

}
