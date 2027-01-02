#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include "cerver/events/internal.h"

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limiter.h>
#include "cerver/http/core/connection.h"
#include "cerver/http/core/internal.h"
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/http2/priority.h>
#include "cerver/http/http2/internal.h"
#include <cerver/http/http2/stream.h>
#include <cerver/http/responses/compression.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "../far.h"
#include "../handler.h"
#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// a real web cerver that serves HTTP/2 in a thread of the test, and a raw client that checks the frames that
// RFC 9113 asks for

// the ports of the servers, after the ones of the other suites that run a cerver
#define SERVER_TEST_PORT_BASE				((1 << 13) + (1 << 12) + (1 << 10))

#define SERVER_TEST_THREADS					4

// the clients that do not open their windows, more than the threads, and their response: 3 * 2^20 bytes
#define SERVER_TEST_READERS					6
#define SERVER_TEST_HUGE_SIZE				(3 << 20)
#define SERVER_TEST_QUEUE_SIZE				(1 << 4)
#define SERVER_TEST_DRAIN_TIMEOUT			(1 << 3)
#define SERVER_TEST_STOP_TIMEOUT			(1 << 4)

// the nanoseconds between two looks at something that a test waits for
#define SERVER_TEST_PAUSE_INTERVAL			(20 * 1000 * 1000)

// the threads of the process, and the names of the ones of the event loops
#define SERVER_TEST_TASK_DIRECTORY			"/proc/self/task"
#define SERVER_TEST_TASK_PATH_SIZE			(1 << 7)
#define SERVER_TEST_THREAD_NAME_SIZE		(1 << 5)

// the seconds that a thread that was joined can still be listed
#define SERVER_TEST_THREAD_EXIT_WAIT		1.0

// the seconds after the first pass of a drain when a request that it gave up is completed
#define SERVER_TEST_SECOND_PASS_DELAY		1.5

// the seconds after a drain started when a verdict is given: its loops are quiet and it waits for a pool
#define SERVER_TEST_DRAIN_PARKED_DELAY		0.25

// the stream that was parked in a drain of SERVER_TEST_DRAIN_SHORT has its answer when the first pass of the drain
// ends. The grace of the drain rejects the requests that still wait when its share of its time passed, and the
// test asks for the answer this many seconds before that: the times of that drain are not scaled
#define SERVER_TEST_DRAIN_PARKED_MARGIN		0.25
#define SERVER_TEST_DRAIN_PARKED_LIMIT		\
	((double) SERVER_TEST_DRAIN_SHORT + ((double) CERVER_DRAIN_GRACE_TIMEOUT / (double) EVENT_LOOP_GROUP_REJECT_SHARE) \
		- SERVER_TEST_DRAIN_PARKED_MARGIN)

// the large bodies of a connection of HTTP/2, and the requests of HTTP/1.1 that are answered while they arrive
#define SERVER_TEST_SETTLE_BODIES			8
#define SERVER_TEST_PLAIN_REQUESTS			(1 << 5)

// the streams of a client that takes its responses slowly, the window that it gives to each one and to its
// connection, and the milliseconds that a response of its cerver has to leave
#define SERVER_TEST_SLOW_STREAMS			(1 << 6)
#define SERVER_TEST_SLOW_WINDOW				(1 << 30)
#define SERVER_TEST_SLOW_SEND_TIMEOUT		2000

// a client that reads slowly: the nanoseconds that it waits after each frame and the milliseconds that a response of
// its cerver has to leave, both for the scale of the times, and the buffer of its socket. The socket of the cerver
// takes nothing until a part of its buffer is free, a few hundred milliseconds of this client: the time to send is
// several times that, and less than what the client takes to read everything
#define SERVER_TEST_SLOW_FRAME_PAUSE		(4 * 1000 * 1000)
#define SERVER_TEST_SLOW_READ_TIMEOUT		2000
#define SERVER_TEST_SLOW_READ_BUFFER		(1 << 16)

// the cervers that the test of the second pass of the drain starts
#define SERVER_TEST_SECOND_PASSES			8

// what an authentication handler that deferred its verdict returns: it is not read, and it would reject
#define SERVER_TEST_VERDICT_IGNORED			1

// the milliseconds that a request has when its response is deferred and nobody completes it, with the scale of
// the run
#define SERVER_TEST_DEFERRED_TIMEOUT		2000

// a guard for a test that hangs
#define SERVER_TEST_ALARM					(1 << 9)

// a file that fits in the sockets, and what a client reads of it at once
#define SERVER_TEST_STOP_FILE_SIZE			(1 << 14)
#define SERVER_TEST_STOP_READ_SIZE			(1 << 12)

// the milliseconds of the last second of a drain when a handler that waited answers: only the sockets that are full
// are cut then
#define SERVER_TEST_STOP_PAUSE				(1 << 7)

// the times that a client that reads slowly opens its window in that second, more than what one that stopped has, and
// the size of a file that the sockets do not take whole
#define SERVER_TEST_STOP_WINDOWS			5
#define SERVER_TEST_STOP_SLOW_SIZE			(1 << 23)

// the milliseconds between the pieces of a response that never ends: its client reads each one before the next
#define SERVER_TEST_ENDLESS_PAUSE			(1 << 3)
// 2^29 ns between the ones of a slow one
#define SERVER_TEST_ENDLESS_SLOW_PAUSE		536870912L

#define SERVER_TEST_BODY_PATH_SIZE			64

// the settings that a cerver tells its clients
#define SERVER_TEST_SETTINGS				7

// a window update of the whole connection takes it from the one of the protocol to the one of cerver
#define SERVER_TEST_CONNECTION_WINDOW		(1 << 20)

// small limits, so a test reaches them with a few frames
#define SERVER_TEST_CONTROL_FRAMES			8
#define SERVER_TEST_RESETS					4
#define SERVER_TEST_SETTINGS_TIMEOUT		1

// more PING frames than the answers of a client that can wait for it, some times
#define SERVER_TEST_ANSWERS_BATCH			300
#define SERVER_TEST_ANSWERS_ROUNDS			7

// a client that does not read: the streams whose responses are more than the sockets of both sides take, and
// the milliseconds between the PING frames that it sends meanwhile
#define SERVER_TEST_UNREAD_STREAMS			96

// the receive buffer of a client of HTTP/1.1 that does not read, the size of its request and the seconds that its
// cerver would wait for it
#define SERVER_TEST_UNREAD_BUFFER			(1 << 12)
#define SERVER_TEST_UNREAD_REQUEST			(1 << 7)
#define SERVER_TEST_UNREAD_SEND_TIMEOUT		(1 << 9)
#define SERVER_TEST_UNREAD_PAUSE			(1 << 8)

// the milliseconds between two looks at the socket of a client that does not read, and the looks in a row
// without more bytes that tell that it is full
#define SERVER_TEST_UNREAD_CHECK			(1 << 7)
#define SERVER_TEST_UNREAD_CHECKS			8

// the descriptors of the process
#define SERVER_TEST_DESCRIPTORS_DIRECTORY	"/proc/self/fd"

// a client that does not read files: the bytes that the sockets of both sides keep, the streams that ask for a byte
// of their file at a time, and the times that each one asks: all their frames are far more than the ones that can wait
#define SERVER_TEST_FILES_SOCKET_BUFFER		(1 << 16)
#define SERVER_TEST_FILES_STREAMS			(1 << 5)
#define SERVER_TEST_FILES_ROUNDS			(1 << 4)

// the frames that fill the sockets of both sides before that: the ones of each stream leave a part of its file,
// so it stays open; the most streams that send them; and the ones that are left in the output of the connection
// once the sockets are full, far less than the bytes that it takes
#define SERVER_TEST_FILES_FILL_FRAMES		(1 << 4)
#define SERVER_TEST_FILES_FILL_STREAMS		48
#define SERVER_TEST_FILES_FILL_LEFT			4

// the time that its responses have to leave, in times of the longest wait of the test: a connection that ends
// closes its descriptors, and they would look like the ones that did not wait
#define SERVER_TEST_FILES_SEND_WAITS		8

// a client that reads slowly: the frames that it reads between two PING frames of its own, and the milliseconds
// that it rests after each one
#define SERVER_TEST_SLOW_READ_FRAMES		5
#define SERVER_TEST_SLOW_READ_PAUSE		2

// the answers to the frames of a client that does not read that can wait for it
#define SERVER_TEST_SLOW_READ_ANSWERS		(1 << 8)

// a size of frame that a client can take, far bigger than the one of the protocol
#define SERVER_TEST_FRAME_BIG				(1 << 20)

// a drain that waits the send timeout of a connection takes less than this part of its own time
#define SERVER_TEST_FAILED_DRAIN_SHARE		2.0

// the GOAWAY frames of a cerver that stops: the one that tells it, and the one with its last stream
#define SERVER_TEST_STOP_GOAWAYS			2

// the seconds that a send timeout has over a drain, so it ends in the grace of that drain, and the seconds that its
// teardown can take over them
#define SERVER_TEST_FAILED_DRAIN_OVER		2
#define SERVER_TEST_FAILED_DRAIN_MARGIN	1.0

// a header block that does not end: the milliseconds that it has, the ones between its frames, the frames that
// continue it before its time ends and the bytes of each one
#define SERVER_TEST_BLOCK_TIMEOUT			1200
#define SERVER_TEST_BLOCK_PAUSE			400
#define SERVER_TEST_BLOCK_IDLE_TIMEOUT		(1 << 14)
#define SERVER_TEST_BLOCK_CONTINUATIONS		2
#define SERVER_TEST_BLOCK_FRAGMENT			(1 << 4)
#define SERVER_TEST_FRAME_STREAM			3
#define SERVER_TEST_FRAME_PINGS				4
#define SERVER_TEST_FRAME_REQUEST_TIMEOUT	(1 << 16)

// the rounds of the cuts of a stream: the ones of the full matrix of test/disconnect.sh, and the ones of any other run
#define SERVER_TEST_CUT_ROUNDS				(1 << 4)
#define SERVER_TEST_CUT_LEVEL_VARIABLE		"DISCONNECT_LEVEL"
#define SERVER_TEST_CUT_LEVEL_FULL			"full"

// the stream that asks for something after another one was cut
#define SERVER_TEST_CUT_NEXT_STREAM		9
#define SERVER_TEST_CUT_RESPONSES			3

// the bytes of a request of HTTP/1.1, and of a line of the head of its response
#define SERVER_TEST_PLAIN_SIZE				(1 << 8)
#define SERVER_TEST_LINE_SIZE				(1 << 9)

// a setting that a frame has more than once
#define SERVER_TEST_SETTINGS_TWICE			2

// the streams that a client can have open at once, in a test that opens one more
#define SERVER_TEST_OPEN_STREAMS			2

// a stream that its client never opened
#define SERVER_TEST_IDLE_STREAM				5

// a client that gives back the bytes of each DATA frame at once: the window of its streams, so the frames of a
// large response are of that size, and the only control frame that it can send, its settings
#define SERVER_TEST_UPDATE_WINDOW			(1 << 10)
#define SERVER_TEST_UPDATE_WINDOW_SHORT		(1 << 8)
#define SERVER_TEST_UPDATE_CONTROL_FRAMES	1

// the frames that a header block in pieces is sent in, and the full frames that take one to the most bytes that
// the cerver keeps: the list of headers that it told its client, and a frame more
#define SERVER_TEST_BLOCK_PIECES			2
#define SERVER_TEST_BLOCK_FRAMES			\
	((HTTP2_DEFAULT_MAX_HEADER_LIST_SIZE + HTTP2_FRAME_DEFAULT_MAX_SIZE) / HTTP2_FRAME_DEFAULT_MAX_SIZE)

// a type of frame that RFC 9113 does not have
#define SERVER_TEST_UNKNOWN_TYPE			0xFA

// the send timeout of a connection that fails, in times of the longest wait of the test
#define SERVER_TEST_FAILED_SEND_WAITS		3

#define SERVER_TEST_STATUS_OK				200
#define SERVER_TEST_STATUS_NOT_FOUND		404
#define SERVER_TEST_STATUS_TOO_LARGE		413

// the body of a handler that says another length, larger than the smallest one that is compressed
#define SERVER_TEST_WRONG_SIZE				(1 << 12)

// a small limit for the bodies of a connection that are kept in memory
#define SERVER_TEST_BUFFERED_SIZE			(1 << 10)

// a small window for the streams of a client, and the limit of the bodies of its connection: three of them
#define SERVER_TEST_HOLD_WINDOW				(1 << 12)
#define SERVER_TEST_HOLD_LIMIT				(3 * SERVER_TEST_HOLD_WINDOW)

// a body whose buffer is one of those windows, and the bytes of its first frame: more than half of a window,
// so the cerver gives them back at once
#define SERVER_TEST_HOLD_SMALL				3000
#define SERVER_TEST_HOLD_PART				2100

// the streams of the connection whose requests are counted when it ends
#define SERVER_TEST_COUNTED_STREAMS			3

// the most bytes of the body of a form of a test, and the letter of the value of its field
#define SERVER_TEST_FORM_SIZE				(1 << 13)
#define SERVER_TEST_FORM_LETTER				'a'

// the values of a field: one over the small limit of the bodies of a connection, one under it, and one that
// fits in the small window of a stream with the head of its form: three of them pass the limit of the hold
#define SERVER_TEST_FORM_LARGE				4000
#define SERVER_TEST_FORM_SMALL				100
#define SERVER_TEST_FORM_PART				3500

// the seconds that a stream is held back: more than the ones that a read waits for its client
#define SERVER_TEST_HOLD_ROUNDS				(CERVER_HTTP_DEFAULT_IDLE_TIMEOUT + 1)

// the milliseconds without frames of the cerver before a window is looked at, with the scale of the run
#define SERVER_TEST_HOLD_QUIET				(test_milliseconds (200))

// the most milliseconds that a stream that is late takes to be answered: some times the ones that a read waits
// for its client, and far less than the ones that a whole request has
#define SERVER_TEST_LATE_TIMES				3
#define SERVER_TEST_LATE_WAIT				(SERVER_TEST_LATE_TIMES * CERVER_HTTP_DEFAULT_IDLE_TIMEOUT_MILLISECONDS)

// a small window that a client gives to its streams, the bytes that it gives back after it takes it to nothing, that
// leave it under zero, and the ones that then leave room for one byte
#define SERVER_TEST_WINDOW_SMALL			100
#define SERVER_TEST_WINDOW_UNDER			50
#define SERVER_TEST_WINDOW_OVER				51

// a DATA frame with one byte of a body and its padding, with the byte that says its length, and the frames of a
// body whose padding is more than the small window of its stream
#define SERVER_TEST_PADDED_DATA				1
#define SERVER_TEST_PADDED_PADDING			200
#define SERVER_TEST_PADDED_FRAME			(1 + SERVER_TEST_PADDED_DATA + SERVER_TEST_PADDED_PADDING)
#define SERVER_TEST_PADDED_FRAMES			(1 << 6)

// the first byte of a header block that takes the dynamic table to nothing, and the bits that tell that a
// field of a block is a change of the size of the table (RFC 7541 section 6.3)
#define SERVER_TEST_TABLE_EMPTY				0x20
#define SERVER_TEST_TABLE_UPDATE_MASK		0xE0

// the milliseconds that a response has to leave when its client never opens the window of its stream, with the
// scale of the run
#define SERVER_TEST_CUT_TIMEOUT				2000

// the part of a time that the clock of a loop, that it reads once in each turn, can be behind the one of a test
#define SERVER_TEST_LASTED_PARTS			(1 << 3)

#define SERVER_TEST_STATUS_TIMEOUT			408

// the seconds that a request waits for a place in the pool of one thread
#define SERVER_TEST_NARROW_WAIT				(1 << 8)

// the seconds that a request waits for a place in the pool of one thread with a short wait, the streams of one
// connection that ask for it at once, and the seconds that a request of another connection can take to be
// answered after its wait ended
#define SERVER_TEST_BRIEF_WAIT				1
#define SERVER_TEST_BRIEF_STREAMS			64
#define SERVER_TEST_BRIEF_MARGIN			2.0

#define SERVER_TEST_STATUS_UNAVAILABLE		503

// a drain that ends while a handler is still held
#define SERVER_TEST_DRAIN_SHORT				1

// the third stream of a client, the one that is parked for the pool of one thread and one place
#define SERVER_TEST_PARKED_STREAM			5

// the stream whose request is still being read when its cerver stops, after the ones that fill the narrow pool
#define SERVER_TEST_READ_STREAM				7

// the requests of a connection in a test
#define SERVER_TEST_REQUESTS				4

// the streams that a client has open at the same time
#define SERVER_TEST_CONCURRENT				8

#define SERVER_TEST_MILLISECONDS			1000
#define SERVER_TEST_DECIMAL_BASE			10

// a body of more than the window of a stream (64 KiB) and than the one of its connection after some responses
#define SERVER_TEST_LARGE_SIZE				((1 << 18) + (1 << 10) + 7)

// the files that are asked together over the limit of the open ones
#define SERVER_TEST_CLOSED_FILES				24

// the bytes of a response that does not end in this test, and the ones of a response that a thread writes: more than
// the ones that its output takes before the thread waits
#define SERVER_ORDER_ENDLESS_SIZE			(1 << 25)
#define SERVER_ORDER_WAITS_SIZE				(1 << 21)
#define SERVER_DRIP_PIECE					4096
// in ms, more than the time between two looks of the threads of a pool and less than the one that an end counts
#define SERVER_DRIP_LEAVES					150
// less than what a connection keeps, and the ms that a handler stops after it
#define SERVER_LATE_SIZE					(HTTP_CONNECTION_OUTPUT_LIMIT - (1 << 17))
#define SERVER_LATE_PAUSE					600
#define SERVER_PAUSE_SIZE					(HTTP_CONNECTION_OUTPUT_LIMIT + (1 << 21))
// the milliseconds that a handler takes before it writes more
#define SERVER_PAUSE_LONG					6000

// what is left of the file whose handler cuts it after it wrote the head of its response: less than a frame
#define SERVER_TEST_FILE_SHORT_SIZE			(1 << 10)
#define SERVER_TEST_FILE_SHORT_WINDOW		(1 << 20)
#define SERVER_TEST_FILE_SHORT_WHOLE		(3 << 15)
#define SERVER_TEST_FILE_SHORT_RESPONSES	2
#define SERVER_TEST_BODY_LETTERS			23

#define SERVER_TEST_PIECES					3

// the most that a handler is held
#define SERVER_TEST_HOLD_SECONDS			8

// the last stream of a GOAWAY frame that refuses none
#define SERVER_TEST_LAST_STREAM_NONE		0x7FFFFFFFU

// the time that a connection without requests is kept, in a test that waits for it
#define SERVER_TEST_IDLE_MILLISECONDS		1000
#define SERVER_TEST_NANOSECONDS_PER_MILLISECOND		1000000L

static const char server_test_piece[] = "a piece of a response\n";

// the length that a request whose body never arrives whole says, more than a piece
static const char server_test_read_length[] = "64";

// the name of the field of the head of a response that has its status
static const char server_test_status_name[] = ":status";

// the first byte of a range, that is also what it leaves at the end of the file
#define SERVER_TEST_RANGE_START				1000
#define SERVER_TEST_RANGE_SIZE				64

static const char server_test_file_name[] = "/tmp/cerver-http2-test-file.txt";
static const char server_test_file_kept[] = "/tmp/cerver-http2-test-kept.txt";

// a form with one text field: its type, what comes before the value of the field and what ends it
static const char server_test_form_type[] = "multipart/form-data; boundary=cerver-http2-test";
static const char server_test_form_head[] = {
	"--cerver-http2-test\r\n"
	"Content-Disposition: form-data; name=\"text\"\r\n"
	"\r\n"
};
static const char server_test_form_end[] = "\r\n--cerver-http2-test--\r\n";

static const char server_test_narrow_name[] = "narrow";

static const char server_test_brief_name[] = "brief";

// the seconds of the drain of the next cerver that a test starts, 0 for the ones of every test
static unsigned int server_test_drain_timeout = 0;

// the most connections of the next cerver, 0 for the default of the library
static unsigned int server_test_max_connections = 0;

// the milliseconds that a response of the next cerver that a test starts has to leave, 0 for the default
static unsigned int server_test_send_timeout = 0;
// the secs of the one that nobody chose
static u32 server_test_default_send_timeout = 0;

// the milliseconds of the headers timeout of the next cerver that starts; 0 keeps the default
static unsigned int server_test_headers_timeout = 0;
static unsigned int server_test_idle_timeout = 0;

// the milliseconds of the request timeout of the next cerver that starts; 0 keeps the default
static unsigned int server_test_request_timeout = 0;

static const u8 server_test_ping[HTTP2_FRAME_PING_SIZE] = { 1, 2, 3, 4, 5, 6, 7, 8 };

static const char server_test_preface[] = HTTP2_CLIENT_PREFACE;

static const char *server_test_ok_request = {
	"GET /http2/ok HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

// the same request for the default pool, and for the pool of one thread with a short wait
static const char *server_test_pool_request = {
	"GET /http2/pool HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *server_test_brief_request = {
	"GET /http2/brief HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

// a request whose connection is kept, and one that never arrives whole
static const char *server_test_ok_keep_request = {
	"GET /http2/ok HTTP/1.1\r\nHost: localhost\r\n\r\n"
};

static const char *server_test_partial_request = {
	"GET /http2/ok HTTP/1.1\r\nHost: local"
};

// a request of HTTP/1.1 whose first byte is the one of the preface of HTTP/2, without that byte
static const char *server_test_post_first = { "P" };
static const char *server_test_post_rest = {
	"OST /http2/ok HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
};

#define SERVER_TEST_LIMITER_HOUR				(60 * 60 * 1000)
#define SERVER_TEST_STATUS_LIMITED				429
#define SERVER_TEST_STATUS_SATURATED			503

static unsigned int server_test_port = SERVER_TEST_PORT_BASE;

// the requests that the ok route handled, added by the threads of the cervers
static unsigned int server_test_handled = 0;

// the handlers that a test holds: the ones that entered, and whether they go on
static unsigned int server_test_entered = 0;
static unsigned int server_test_released = 0;

// the handlers that deferred their responses, and the context of the request of the last one
static CerverHttpContext *server_test_deferred_context = NULL;
static unsigned int server_test_deferred_count = 0;

// the name of the threads of the event loops starts with this
static const char server_test_events_thread[] = "events-";

typedef struct ServerTest {

	Cerver *cerver;
	CerverHttp *http_cerver;
	u16 port;

	pthread_t thread;

} ServerTest;

#pragma region server

static void server_test_ok_handler (CerverHttpContext *context) {

	test_counter_add (&server_test_handled);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

// a body larger than the window of a stream and than a frame, with bytes that tell where they are
static void server_test_body_fill (char *body, const size_t size) {

	for (size_t index = 0; index < size; index++) body[index] = (char) ('a' + (index % SERVER_TEST_BODY_LETTERS));

}

static bool server_test_body_check (const u8 *body, const size_t size) {

	bool equal = true;

	for (size_t index = 0; equal && (index < size); index++) {
		equal = (body[index] == (u8) ('a' + (index % SERVER_TEST_BODY_LETTERS)));
	}

	return equal;

}

static void server_test_body_send (CerverHttpContext *context, const size_t size) {

	char *body = (char *) malloc (size);
	test_check_ptr (body);

	server_test_body_fill (body, size);

	(void) cerver_http_response_send_text (context, body, size);

	free (body);

}

static void server_test_large_handler (CerverHttpContext *context) {

	server_test_body_send (context, SERVER_TEST_LARGE_SIZE);

}

static void server_test_huge_handler (CerverHttpContext *context) {

	server_test_body_send (context, SERVER_TEST_HUGE_SIZE);

}

// a response without a body: its head says so
static void server_test_empty_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, "", 0);

}

// GET /http2/bodies/:status/:kind, a response with a body whose status never has one
static void server_test_body_handler (CerverHttpContext *context) {

	unsigned int status = 0;
	(void) sscanf (cerver_http_request_param (context, "status").data, "%u", &status);
	const char *kind = cerver_http_request_param (context, "kind").data;

	cerver_http_response_set_status (context, (CerverHttpStatus) status);

	if (!strcmp (kind, "text")) (void) cerver_http_response_send_text (context, "body", 4);

	else if (!strcmp (kind, "message")) {
		(void) cerver_http_response_send_json_message (context, (CerverHttpStatus) status, "body");
	}

	else if (!strcmp (kind, "file")) (void) cerver_http_response_send_file (context, server_test_file_name);

	else if (!strcmp (kind, "prepared")) {
		CerverHttpPrepared *prepared = cerver_http_prepared_create (
			(CerverHttpStatus) status, HTTP_CONTENT_TYPE_TXT, "body", 4
		);
		test_check_unsigned_eq (cerver_http_response_send_prepared (context, prepared), 0, NULL);
		cerver_http_prepared_delete (prepared);
	}

	else if (!strcmp (kind, "length")) {
		(void) cerver_http_response_set_header (context, HTTP_HEADER_CONTENT_LENGTH, "4");
		(void) cerver_http_response_send (context, NULL, 0);
	}

	// a body with the length of another one
	else if (!strcmp (kind, "wrong")) {
		char body[SERVER_TEST_WRONG_SIZE + 1];
		(void) snprintf (body, sizeof (body), "%0*d", SERVER_TEST_WRONG_SIZE, 0);

		(void) cerver_http_response_set_header (context, HTTP_HEADER_CONTENT_TYPE, "text/plain");
		(void) cerver_http_response_set_header (context, HTTP_HEADER_CONTENT_LENGTH, "4");
		(void) cerver_http_response_send (context, body, SERVER_TEST_WRONG_SIZE);
	}

	else {
		test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
		test_check_unsigned_eq (cerver_http_response_stream_write (context, "bo", 2), 0, NULL);
		test_check_unsigned_eq (cerver_http_response_stream_write (context, "dy", 2), 0, NULL);
		test_check_unsigned_eq (cerver_http_response_stream_end (context), 0, NULL);
	}

}

// a response in pieces, without a length: the end of its handler ends it
static void server_test_pieces_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	for (unsigned int index = 0; index < SERVER_TEST_PIECES; index++) {
		test_check_unsigned_eq (
			cerver_http_response_stream_write (context, server_test_piece, sizeof (server_test_piece) - 1), 0, NULL
		);
	}

	test_check_unsigned_eq (cerver_http_response_stream_end (context), 0, NULL);

}

// a response in pieces whose handler could not produce the rest
static void server_test_pieces_aborted_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	test_check_unsigned_eq (
		cerver_http_response_stream_write (context, server_test_piece, sizeof (server_test_piece) - 1), 0, NULL
	);

	test_check_unsigned_eq (cerver_http_response_stream_abort (context), 0, NULL);

}

// a handler that a test holds in its thread, so its client can do something while its request is handled
static void server_test_hold (void) {

	test_counter_add (&server_test_entered);

	(void) test_wait_counter (&server_test_released, 1, SERVER_TEST_HOLD_SECONDS * test_time_scale ());

}

static void server_test_held_handler (CerverHttpContext *context) {

	server_test_hold ();

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

	test_counter_add (&server_test_handled);

}

// defers its response and returns: a test completes its request
static void server_test_deferred_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);

	__atomic_store_n (&server_test_deferred_context, context, __ATOMIC_SEQ_CST);

	test_counter_add (&server_test_deferred_count);

}

// starts a response in pieces, writes the first one and defers the rest
static void server_test_deferred_pieces_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	test_check_unsigned_eq (
		cerver_http_response_stream_write (context, server_test_piece, sizeof (server_test_piece) - 1), 0, NULL
	);

	server_test_deferred_handler (context);

}

// defers the verdict of its request and returns: a test gives it. What it returns is not read
static unsigned int server_test_verdict_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_authentication_defer (context), 0, NULL);

	__atomic_store_n (&server_test_deferred_context, context, __ATOMIC_SEQ_CST);

	test_counter_add (&server_test_deferred_count);

	return SERVER_TEST_VERDICT_IGNORED;

}

// accepts its request once a test releases it
static unsigned int server_test_held_auth_handler (CerverHttpContext *context) {

	(void) context;

	server_test_hold ();

	return 0;

}

// a response in pieces that is held between its first piece and its end
static void server_test_pieces_held_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	test_check_unsigned_eq (
		cerver_http_response_stream_write (context, server_test_piece, sizeof (server_test_piece) - 1), 0, NULL
	);

	server_test_hold ();

	(void) cerver_http_response_stream_end (context);

	test_counter_add (&server_test_handled);

}

// the body of a request, as its response
static void server_test_echo_handler (CerverHttpContext *context) {

	test_counter_add (&server_test_handled);

	const CerverHttpView body = cerver_http_request_body (context);

	(void) cerver_http_response_send_text (context, body.data ? body.data : "", body.length);

}

static void server_test_file_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_file (context, server_test_file_name);

}

static void server_test_video_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_video (context, server_test_file_name);

}

// a response that only ends when its client, or its cerver, does not take more of it
static void server_test_endless_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	test_counter_add (&server_test_entered);

	const struct timespec pause = { 0, (long) SERVER_TEST_ENDLESS_PAUSE * 1000000L };
	while (!cerver_http_response_stream_write (context, server_test_piece, sizeof (server_test_piece) - 1)) {
		(void) nanosleep (&pause, NULL);
	}

	(void) cerver_http_response_stream_end (context);

}

// a response that never ends, with more time between its pieces than what the last cut of a drain takes
static void server_test_endless_slow_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	test_counter_add (&server_test_entered);

	const struct timespec pause = { 0, SERVER_TEST_ENDLESS_SLOW_PAUSE };
	while (!cerver_http_response_stream_write (context, server_test_piece, sizeof (server_test_piece) - 1)) {
		(void) nanosleep (&pause, NULL);
	}

	(void) cerver_http_response_stream_end (context);

}

static void server_test_held_file_handler (CerverHttpContext *context) {

	server_test_hold ();

	(void) cerver_http_response_send_file (context, server_test_file_name);

}

// the head of its response says the length of the file, that is cut before a frame takes its bytes: the handler
// runs in the loop
static void server_test_file_short_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_file (context, server_test_file_name);

	(void) truncate (server_test_file_name, SERVER_TEST_FILE_SHORT_SIZE);

}

// a large response with a priority header
static void server_order_send (CerverHttpContext *context, const char *priority) {

	(void) cerver_http_response_set_header_with_name (context, HTTP2_PRIORITY_HEADER, priority);

	server_test_large_handler (context);

}

// GET /order/late
static void server_order_late_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (
		cerver_http_response_set_priority (context, HTTP2_PRIORITY_URGENCIES - 1, false), 0, NULL
	);

	// an urgency out of its range does not change it
	test_check_unsigned_eq (cerver_http_response_set_priority (context, HTTP2_PRIORITY_URGENCIES, true), 1, NULL);
	test_check_unsigned_eq (cerver_http_response_set_priority (NULL, 0, false), 1, NULL);

	server_test_large_handler (context);

}

// GET /order/turns
static void server_order_turns_handler (CerverHttpContext *context) {

	server_order_send (context, "i");

}

// GET /order/least
static void server_order_least_handler (CerverHttpContext *context) {

	server_order_send (context, "u=7");

}

// the requests that a pool ran, and the positions of the urgent one of a connection and of the one of another
static unsigned int server_turns_count = 0;
static unsigned int server_turns_urgent = 0;
static unsigned int server_turns_other = 0;

// GET /turns/rest
static void server_turns_rest_handler (CerverHttpContext *context) {

	server_test_ok_handler (context);

	test_counter_add (&server_turns_count);

}

static void server_turns_position (CerverHttpContext *context, unsigned int *position) {

	__atomic_store_n (position, __atomic_load_n (&server_turns_count, __ATOMIC_SEQ_CST) + 1, __ATOMIC_SEQ_CST);

	server_turns_rest_handler (context);

}

// GET /turns/urgent
static void server_turns_urgent_handler (CerverHttpContext *context) {

	server_turns_position (context, &server_turns_urgent);

}

// GET /turns/other
static void server_turns_other_handler (CerverHttpContext *context) {

	server_turns_position (context, &server_turns_other);

}

// they run in a pool with one thread
static void server_turns_route (CerverHttpGroup *turns, const char *path, const CerverHttpHandler handler) {

	CerverHttpEndpoint *endpoint = cerver_http_group_get (turns, path, handler);
	test_check_ptr (endpoint);
	cerver_http_endpoint_set_pool (endpoint, server_test_narrow_name);

}

static void server_turns_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *turns = cerver_http_group_create (http_cerver, "turns");
	test_check_ptr (turns);

	server_turns_route (turns, "rest", server_turns_rest_handler);
	server_turns_route (turns, "urgent", server_turns_urgent_handler);
	server_turns_route (turns, "other", server_turns_other_handler);

}

// GET /order/endless
static void server_order_endless_handler (CerverHttpContext *context) {

	server_test_body_send (context, SERVER_ORDER_ENDLESS_SIZE);

	test_counter_add (&server_test_handled);

}

// GET /member/waits
static void server_order_waits_handler (CerverHttpContext *context) {

	test_counter_add (&server_test_handled);

	server_test_body_send (context, SERVER_ORDER_WAITS_SIZE);

}

static void server_order_sleep (const unsigned int milliseconds) {

	const struct timespec pause = {
		(time_t) (milliseconds / SERVER_TEST_MILLISECONDS),
		(long) (milliseconds % SERVER_TEST_MILLISECONDS) * SERVER_TEST_NANOSECONDS_PER_MILLISECOND
	};

	(void) nanosleep (&pause, NULL);

}

#define SERVER_ORDER_PIECE					(1 << 21)

// GET /member/stream: its thread takes a moment to go back when its response ends, and only one ends meanwhile
static void server_order_stream_handler (CerverHttpContext *context) {

	test_counter_add (&server_test_handled);

	static const char piece[SERVER_DRIP_PIECE] = { 0 };

	u8 failed = cerver_http_response_stream_begin (context);
	while (!failed) failed = cerver_http_response_stream_write (context, piece, SERVER_DRIP_PIECE);

	server_order_sleep (SERVER_DRIP_LEAVES);

}

// GET /member/piece: all of it in one write, more than what a client that is slow takes in some send timeouts
static void server_order_piece_handler (CerverHttpContext *context) {

	test_counter_add (&server_test_handled);

	char *piece = (char *) calloc (1, SERVER_ORDER_PIECE);
	test_check_ptr (piece);

	// the thread goes back when the piece left, or when it was refused
	if (!cerver_http_response_stream_begin (context)) (void) cerver_http_response_stream_write (context, piece, SERVER_ORDER_PIECE);

	free (piece);

}

// the stream whose places are looked at
static HttpConnection *server_places_stream = NULL;

// GET /member/places
static void server_order_places_handler (CerverHttpContext *context) {

	__atomic_store_n (&server_places_stream, context->connection, __ATOMIC_SEQ_CST);

	server_order_stream_handler (context);

}

// GET /member/pause: more than what a connection keeps, then nothing for some seconds, and then all that its client takes
static void server_order_pause_handler (CerverHttpContext *context) {

	test_counter_add (&server_test_handled);

	static const char piece[SERVER_DRIP_PIECE] = { 0 };

	u8 failed = cerver_http_response_stream_begin (context);
	for (size_t sent = 0; !failed && (sent < SERVER_PAUSE_SIZE); sent += SERVER_DRIP_PIECE) {
		failed = cerver_http_response_stream_write (context, piece, SERVER_DRIP_PIECE);
	}

	server_order_sleep (SERVER_PAUSE_LONG);

	while (!failed) failed = cerver_http_response_stream_write (context, piece, SERVER_DRIP_PIECE);

}

// GET /member/late: less than what a connection keeps, then nothing for a moment, and then all that its client takes: its
// first wait is after that
static void server_order_paused_handler (CerverHttpContext *context) {

	test_counter_add (&server_test_handled);

	static const char piece[SERVER_DRIP_PIECE] = { 0 };

	u8 failed = cerver_http_response_stream_begin (context);
	for (size_t sent = 0; !failed && (sent < SERVER_LATE_SIZE); sent += SERVER_DRIP_PIECE) {
		failed = cerver_http_response_stream_write (context, piece, SERVER_DRIP_PIECE);
	}

	server_order_sleep (SERVER_LATE_PAUSE);
	test_counter_add (&server_test_handled);

	while (!failed) failed = cerver_http_response_stream_write (context, piece, SERVER_DRIP_PIECE);

}

static void server_order_pool_route (CerverHttpGroup *group, const char *name, const CerverHttpHandler handler) {

	CerverHttpEndpoint *endpoint = cerver_http_group_get (group, name, handler);
	test_check_ptr (endpoint);
	cerver_http_endpoint_set_pool (endpoint, HTTP_POOL_DEFAULT_NAME);

}

static void server_order_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *order = cerver_http_group_create (http_cerver, "order");
	test_check_ptr (order);

	// the endpoints of a group inherit its priority
	cerver_http_group_set_priority (order, 0, false);

	test_check_ptr (cerver_http_group_get (order, "urgent", server_test_large_handler));
	test_check_ptr (cerver_http_group_get (order, "late", server_order_late_handler));
	test_check_ptr (cerver_http_group_get (order, "endless", server_order_endless_handler));

	CerverHttpEndpoint *shared = cerver_http_group_get (order, "shared", server_test_large_handler);
	test_check_ptr (shared);
	cerver_http_endpoint_set_priority (shared, HTTP2_PRIORITY_DEFAULT_URGENCY, true);

	CerverHttpGroup *member = cerver_http_group_create (http_cerver, "member");
	test_check_ptr (member);

	test_check_ptr (cerver_http_group_get (member, "turns", server_order_turns_handler));
	test_check_ptr (cerver_http_group_get (member, "least", server_order_least_handler));

	CerverHttpEndpoint *waits = cerver_http_group_get (member, "waits", server_order_waits_handler);
	test_check_ptr (waits);
	cerver_http_endpoint_set_pool (waits, HTTP_POOL_DEFAULT_NAME);

	server_order_pool_route (member, "stream", server_order_stream_handler);
	server_order_pool_route (member, "piece", server_order_piece_handler);
	server_order_pool_route (member, "places", server_order_places_handler);
	server_order_pool_route (member, "pause", server_order_pause_handler);
	server_order_pool_route (member, "late", server_order_paused_handler);

	// the same in a pool of its own, with one thread
	server_turns_route (member, "narrow", server_order_waits_handler);
	server_turns_route (member, "narrow/ok", server_test_ok_handler);

}

// the limits of the routes of test_server_limits (): one request in an hour, and one at the same time
static void server_test_limits_routes (CerverHttp *http_cerver, CerverHttpGroup *group) {

	CerverHttpLimiter *rate = cerver_http_limiter_create (http_cerver, "rate");
	cerver_http_limiter_set_rate (rate, 1, SERVER_TEST_LIMITER_HOUR, 1);
	cerver_http_endpoint_set_limiter (cerver_http_group_get (group, "limited", server_test_ok_handler), rate);

	CerverHttpLimiter *places = cerver_http_limiter_create (http_cerver, "places");
	cerver_http_limiter_set_max_concurrent (places, 1);

	CerverHttpEndpoint *placed = cerver_http_group_get (group, "placed", server_test_held_handler);
	cerver_http_endpoint_set_pool (placed, HTTP_POOL_DEFAULT_NAME);
	cerver_http_endpoint_set_limiter (placed, places);

}

// more than the default of the headers of a response
#define SERVER_TEST_HEADERS_MAX				(1 << 16)

#define SERVER_TEST_LONG_HEADER_SIZE		50000

#define SERVER_TEST_OWN_SIZE				4096

// a body that is compressed, with the Vary and the entity tag of the application
static void server_test_own_handler (CerverHttpContext *context) {

	char body[SERVER_TEST_OWN_SIZE];
	(void) memset (body, 'o', sizeof (body));

	(void) cerver_http_response_set_header (context, HTTP_HEADER_ETAG, "\"own-1\"");
	(void) cerver_http_response_add_header_with_name (context, "Vary", "Cookie");
	(void) cerver_http_response_send_text (context, body, sizeof (body));

}

// a response whose header is encoded in several frames; the bytes of an 'X' are not compressed
static void server_test_long_header_handler (CerverHttpContext *context) {

	char *value = (char *) malloc (SERVER_TEST_LONG_HEADER_SIZE + 1);
	test_check_ptr (value);
	(void) memset (value, 'X', SERVER_TEST_LONG_HEADER_SIZE);
	value[SERVER_TEST_LONG_HEADER_SIZE] = '\0';

	test_check_unsigned_eq (cerver_http_response_add_header_with_name (context, "x-long", value), 0, NULL);

	free (value);

	(void) cerver_http_response_send (context, "long", strlen ("long"));

}

static void server_test_routes (CerverHttp *http_cerver) {

	server_order_routes (http_cerver);
	server_turns_routes (http_cerver);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "http2");
	test_check_ptr (group);

	server_test_limits_routes (http_cerver, group);

	test_check_ptr (cerver_http_group_get (group, "ok", server_test_ok_handler));
	test_check_ptr (cerver_http_group_get (group, "headers/long", server_test_long_header_handler));

	CerverHttpEndpoint *own = cerver_http_group_get (group, "headers/own", server_test_own_handler);
	test_check_ptr (own);
	cerver_http_endpoint_set_compression (own, true);
	cerver_http_endpoint_set_etag (own, true);

	// it takes the forms of the test of their limit
	CerverHttpEndpoint *ok = cerver_http_group_post (group, "ok", server_test_ok_handler);
	test_check_ptr (ok);
	cerver_http_endpoint_set_modifier (ok, HTTP_ROUTE_MODIFIER_MULTI_PART);

	// the same handler in a thread of the pool of the cerver: its response goes to its loop through its queue
	CerverHttpEndpoint *pool = cerver_http_group_get (group, "pool", server_test_ok_handler);
	test_check_ptr (pool);
	cerver_http_endpoint_set_pool (pool, HTTP_POOL_DEFAULT_NAME);


	CerverHttpEndpoint *bodies = cerver_http_group_get (group, "bodies/:status/:kind", server_test_body_handler);
	test_check_ptr (bodies);
	cerver_http_endpoint_set_compression (bodies, true);
	test_check_ptr (cerver_http_group_get (group, "large", server_test_large_handler));
	test_check_ptr (cerver_http_group_get (group, "empty", server_test_empty_handler));
	test_check_ptr (cerver_http_group_get (group, "pieces", server_test_pieces_handler));

	// a large response that a thread writes waits for its client, the one of the loop is all in its output
	CerverHttpEndpoint *large = cerver_http_group_get (group, "large/pool", server_test_large_handler);
	test_check_ptr (large);
	cerver_http_endpoint_set_pool (large, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *huge = cerver_http_group_get (group, "huge", server_test_huge_handler);
	test_check_ptr (huge);
	cerver_http_endpoint_set_pool (huge, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *file = cerver_http_group_get (group, "file", server_test_file_handler);
	test_check_ptr (file);
	cerver_http_endpoint_set_pool (file, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *video = cerver_http_group_get (group, "video", server_test_video_handler);
	test_check_ptr (video);
	cerver_http_endpoint_set_pool (video, HTTP_POOL_DEFAULT_NAME);

	test_check_ptr (cerver_http_group_get (group, "file/short", server_test_file_short_handler));

	test_check_ptr (cerver_http_group_post (group, "echo", server_test_echo_handler));

	CerverHttpEndpoint *echo = cerver_http_group_post (group, "echo/pool", server_test_echo_handler);
	test_check_ptr (echo);
	cerver_http_endpoint_set_pool (echo, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *held = cerver_http_group_get (group, "held", server_test_held_handler);
	test_check_ptr (held);
	cerver_http_endpoint_set_pool (held, HTTP_POOL_DEFAULT_NAME);

	// a pool with one thread and one place in its queue: the third request that it gets waits parked in its loop
	HttpPool *narrow = cerver_http_pool_create (http_cerver, server_test_narrow_name, 1);
	test_check_ptr (narrow);
	cerver_http_pool_set_queue_size (narrow, 1);

	// a request that is parked for it waits longer than any test: only what a test does takes it out
	cerver_http_pool_set_wait_timeout (narrow, SERVER_TEST_NARROW_WAIT);

	// the same pool with a short wait: the requests that are parked for it are answered with 503 when it ends
	HttpPool *brief = cerver_http_pool_create (http_cerver, server_test_brief_name, 1);
	test_check_ptr (brief);
	cerver_http_pool_set_queue_size (brief, 1);
	cerver_http_pool_set_wait_timeout (brief, SERVER_TEST_BRIEF_WAIT);

	CerverHttpEndpoint *brief_held = cerver_http_group_get (group, "brief", server_test_held_handler);
	test_check_ptr (brief_held);
	cerver_http_endpoint_set_pool (brief_held, server_test_brief_name);

	CerverHttpEndpoint *narrow_held = cerver_http_group_get (group, "narrow", server_test_held_handler);
	test_check_ptr (narrow_held);
	cerver_http_endpoint_set_pool (narrow_held, server_test_narrow_name);

	// a response that its handler defers, in its loop and in a thread of the pool: a test completes it
	test_check_ptr (cerver_http_group_get (group, "deferred", server_test_deferred_handler));

	CerverHttpEndpoint *deferred = cerver_http_group_get (group, "deferred/pool", server_test_deferred_handler);
	test_check_ptr (deferred);
	cerver_http_endpoint_set_pool (deferred, HTTP_POOL_DEFAULT_NAME);

	// the same ones for a response that is deferred after its first piece
	test_check_ptr (cerver_http_group_get (group, "pieces/aborted", server_test_pieces_aborted_handler));
	test_check_ptr (cerver_http_group_get (group, "deferred/pieces", server_test_deferred_pieces_handler));

	CerverHttpEndpoint *deferred_pieces = cerver_http_group_get (
		group, "deferred/pieces/pool", server_test_deferred_pieces_handler
	);
	test_check_ptr (deferred_pieces);
	cerver_http_endpoint_set_pool (deferred_pieces, HTTP_POOL_DEFAULT_NAME);

	// a request whose authentication defers its verdict, in its loop and in a thread of the pool: a test gives it
	CerverHttpEndpoint *verdict = cerver_http_group_get (group, "verdict", server_test_ok_handler);
	test_check_ptr (verdict);
	cerver_http_endpoint_set_auth (verdict, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (verdict, server_test_verdict_handler);

	// the same one for a request with a body, that arrives while its verdict is not given
	CerverHttpEndpoint *verdict_echo = cerver_http_group_post (group, "verdict/echo", server_test_echo_handler);
	test_check_ptr (verdict_echo);
	cerver_http_endpoint_set_auth (verdict_echo, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (verdict_echo, server_test_verdict_handler);

	// its authentication is held in a thread of the pool, before its body arrives
	CerverHttpEndpoint *held_echo = cerver_http_group_post (group, "held/echo", server_test_echo_handler);
	test_check_ptr (held_echo);
	cerver_http_endpoint_set_auth (held_echo, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (held_echo, server_test_held_auth_handler);
	cerver_http_endpoint_set_pool (held_echo, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *verdict_pool = cerver_http_group_get (group, "verdict/pool", server_test_ok_handler);
	test_check_ptr (verdict_pool);
	cerver_http_endpoint_set_auth (verdict_pool, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (verdict_pool, server_test_verdict_handler);
	cerver_http_endpoint_set_pool (verdict_pool, HTTP_POOL_DEFAULT_NAME);

	// its verdict is deferred in its loop, and its handler goes to the narrow pool once a test gives it
	CerverHttpEndpoint *verdict_narrow = cerver_http_group_get (group, "verdict/narrow", server_test_ok_handler);
	test_check_ptr (verdict_narrow);
	cerver_http_endpoint_set_auth (verdict_narrow, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (verdict_narrow, server_test_verdict_handler);
	cerver_http_endpoint_set_pool (verdict_narrow, server_test_narrow_name);

	CerverHttpEndpoint *endless = cerver_http_group_get (group, "endless", server_test_endless_handler);
	test_check_ptr (endless);
	cerver_http_endpoint_set_pool (endless, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *endless_slow = cerver_http_group_get (group, "endless/slow", server_test_endless_slow_handler);
	test_check_ptr (endless_slow);
	cerver_http_endpoint_set_pool (endless_slow, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *file_held = cerver_http_group_get (group, "file/held", server_test_held_file_handler);
	test_check_ptr (file_held);
	cerver_http_endpoint_set_pool (file_held, HTTP_POOL_DEFAULT_NAME);

	CerverHttpEndpoint *pieces_held = cerver_http_group_get (group, "pieces/held", server_test_pieces_held_handler);
	test_check_ptr (pieces_held);
	cerver_http_endpoint_set_pool (pieces_held, HTTP_POOL_DEFAULT_NAME);

}

static void *server_test_thread (void *server_ptr) {

	ServerTest *server = (ServerTest *) server_ptr;

	test_check_start (cerver_start (server->cerver));

	return NULL;

}

// a request of HTTP/1.1 to the ok route, in a connection that the cerver closes
static void server_test_request_ok (const ServerTest *server) {

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	const int fd = raw_connect (server->port);

	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (
		raw_request (fd, server_test_ok_request, strlen (server_test_ok_request), response), SERVER_TEST_STATUS_OK, NULL
	);

	(void) close (fd);

	test_check_unsigned_gt (test_wait_counter (&server_test_handled, handled + 1, TEST_WAIT_SECONDS), handled);

}

// the I/O threads of the next cerver, 0 for the default ones
static unsigned int server_test_io_threads = 0;

static ServerTest *server_test_start_with (const Http2Settings *settings, const unsigned int keep_alive);

static ServerTest *server_test_start (const Http2Settings *settings) {

	return server_test_start_with (settings, 0);

}

// the settings are set before the cerver runs: its threads read them without a lock
static ServerTest *server_test_start_with (const Http2Settings *settings, const unsigned int keep_alive) {

	ServerTest *server = (ServerTest *) calloc (1, sizeof (ServerTest));
	test_check_ptr (server);

	server->port = (u16) server_test_port++;

	Cerver *cerver = cerver_create_web ("http2-test", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (cerver, test_address ()), 0, NULL);

	if (server_test_io_threads) cerver_set_io_threads (cerver, server_test_io_threads);
	server_test_io_threads = 0;

	cerver_set_thpool_n_threads (cerver, SERVER_TEST_THREADS);
	cerver_set_thpool_queue_size (cerver, SERVER_TEST_QUEUE_SIZE);
	cerver_set_drain_timeout (cerver, server_test_drain_timeout ? server_test_drain_timeout : SERVER_TEST_DRAIN_TIMEOUT);
	server_test_drain_timeout = 0;

	if (server_test_max_connections) cerver_set_max_connections (cerver, server_test_max_connections);
	server_test_max_connections = 0;

	CerverHttp *http_cerver = cerver_http_get (cerver);

	cerver_http_set_not_found_handler (http_cerver);
	cerver_http_set_max_response_headers_size (http_cerver, SERVER_TEST_HEADERS_MAX);

	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);
	test_check_true (cerver_http_get_http2 (http_cerver));

	if (settings) test_check_unsigned_eq (cerver_http_set_http2_settings (http_cerver, settings), 0, NULL);

	if (server_test_send_timeout) cerver_http_set_send_timeout_milliseconds (http_cerver, server_test_send_timeout);
	server_test_send_timeout = 0;

	// without its setter: nobody chose it
	if (server_test_default_send_timeout) cerver->send_timeout = server_test_default_send_timeout;
	server_test_default_send_timeout = 0;

	if (server_test_headers_timeout) {
		cerver_http_set_headers_timeout_milliseconds (http_cerver, server_test_headers_timeout);

		// the body of a request that waits meanwhile does not end before
		cerver_http_set_idle_timeout_milliseconds (
			http_cerver, server_test_idle_timeout ? server_test_idle_timeout : test_milliseconds (SERVER_TEST_BLOCK_IDLE_TIMEOUT)
		);
	}
	server_test_headers_timeout = 0;
	server_test_idle_timeout = 0;

	if (server_test_request_timeout) {
		cerver_http_set_request_timeout_milliseconds (http_cerver, server_test_request_timeout);
	}
	server_test_request_timeout = 0;

	// the milliseconds that a connection without requests is kept
	if (keep_alive) cerver_http_set_keep_alive_timeout_milliseconds (http_cerver, keep_alive);

	server_test_routes (http_cerver);

	server->cerver = cerver;
	server->http_cerver = http_cerver;

	test_check_int_eq (pthread_create (&server->thread, NULL, server_test_thread, server), 0, NULL);

	// the cerver listens once it answered a request: a cerver that serves HTTP/2 still serves HTTP/1.1
	server_test_request_ok (server);

	return server;

}

static void server_test_stop (ServerTest *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SERVER_TEST_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

static Http2Stats server_test_stats (const ServerTest *server) {

	Http2Stats stats;
	(void) memset (&stats, 0, sizeof (Http2Stats));

	test_check_unsigned_eq (cerver_http_get_http2_stats (server->http_cerver, &stats), 0, NULL);

	return stats;

}

#pragma endregion

#pragma region client

// a client that only sent its preface and its settings, and read the ones of the cerver without acknowledging them
static void server_test_client_begin (Http2TestClient *client, const ServerTest *server) {

	http2_client_open (client, server->port);

	http2_client_send_raw (client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (client, NULL, NULL, 0);

	http2_client_skip_settings (client);

}

// the cerver answers a PING with its payload: the frames that are not its answer are skipped
// returns the streams whose response ended before it
static unsigned int server_test_ping_ended (Http2TestClient *client) {

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_PING_SIZE);

	unsigned int ended = 0;
	bool answered = false;

	Http2TestFrame frame;
	while (!answered && http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if (frame.header.type == HTTP2_FRAME_TYPE_PING) {
			test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
			test_check_unsigned_eq (frame.header.length, HTTP2_FRAME_PING_SIZE, NULL);
			test_check_true (!memcmp (frame.payload, server_test_ping, HTTP2_FRAME_PING_SIZE));

			answered = true;
		}

		else if ((frame.header.type == HTTP2_FRAME_TYPE_DATA) && (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM)) {
			ended += 1;
		}

		http2_client_frame_delete (&frame);
	}

	test_check_true (answered);

	return ended;

}

static void server_test_check_ping (Http2TestClient *client) {

	(void) server_test_ping_ended (client);

}

// the next frame of the cerver is the answer to a PING: it sent nothing else for what came before the PING
static void server_test_expect_ping (Http2TestClient *client) {

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_PING_SIZE);

	Http2TestFrame frame;
	http2_client_expect (client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_PING, NULL);
	test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
	http2_client_frame_delete (&frame);

}

// the cerver ends the connection with a GOAWAY frame that has the error, and then closes it: the frames before
// its GOAWAY are skipped
static void server_test_check_goaway (Http2TestClient *client, const u32 error) {

	bool found = false;

	Http2TestFrame frame;
	while (!found && http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY) {
			test_check_true (frame.header.length >= HTTP2_FRAME_GOAWAY_MIN_SIZE);
			test_check_unsigned_eq (http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE), error, NULL);

			found = true;
		}

		http2_client_frame_delete (&frame);
	}

	test_check_true (found);

	test_check_true (http2_client_wait_end (client, HTTP2_TEST_CLIENT_TIMEOUT));

}

#pragma endregion

#pragma region connection

// the preface and the settings of a client: the cerver tells its settings, opens the window of the connection
// and acknowledges the ones of its client
static void test_server_connect (void) {

	ServerTest *server = server_test_start (NULL);

	const Http2Settings *settings = cerver_http_get_http2_settings (server->http_cerver);
	test_check_ptr (settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	test_check_unsigned_eq (client.n_settings, SERVER_TEST_SETTINGS, NULL);
	test_check_unsigned_eq (client.server_max_frame_size, settings->max_frame_size, NULL);
	test_check_unsigned_eq (client.server_initial_window, settings->initial_window_size, NULL);

	server_test_check_ping (&client);

	test_check_unsigned_eq (client.n_connection_updates, 1, NULL);
	test_check_true (client.send_window == SERVER_TEST_CONNECTION_WINDOW);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connections == 1);
	test_check_true (stats.n_active_connections == 1);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// the preface arrives one byte at a time
static void test_server_preface_split (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_open (&client, server->port);

	for (size_t index = 0; index < HTTP2_CLIENT_PREFACE_SIZE; index++) {
		http2_client_send_raw (&client, &server_test_preface[index], 1);
	}

	http2_client_send_settings (&client, NULL, NULL, 0);
	http2_client_skip_settings (&client);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// a pause can take more than a second with the scale of the run, and one that is not valid would not wait at all
static void server_test_wait_milliseconds (const unsigned int milliseconds) {

	const struct timespec pause = {
		(time_t) (milliseconds / SERVER_TEST_MILLISECONDS),
		(long) (milliseconds % SERVER_TEST_MILLISECONDS) * SERVER_TEST_NANOSECONDS_PER_MILLISECOND
	};

	test_check_int_eq (nanosleep (&pause, NULL), 0, NULL);

}

// a cerver that serves HTTP/2 serves the requests of HTTP/1.1 as before, also one whose first byte is the one
// of the preface and arrives alone: its parser gets the byte that matched with the ones that follow
static void test_server_text (void) {

	ServerTest *server = server_test_start (NULL);

	server_test_request_ok (server);

	const int fd = raw_connect (server->port);

	raw_send (fd, server_test_post_first, strlen (server_test_post_first));

	server_test_wait_milliseconds (test_milliseconds (1 << 6));

	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (
		raw_request (fd, server_test_post_rest, strlen (server_test_post_rest), response), SERVER_TEST_STATUS_OK, NULL
	);

	(void) close (fd);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connections == 0);

	server_test_stop (server);

}

#pragma endregion

#pragma region errors

// the first frame of a client is its settings (RFC 9113 section 3.4)
static void test_server_first_frame (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_open (&client, server->port);

	http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_PING_SIZE);

	server_test_check_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);

	http2_client_close (&client);

	// and not the acknowledgement of the ones of the cerver
	http2_client_open (&client, server->port);

	http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, NULL, 0);

	server_test_check_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);

	http2_client_close (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 2);

	server_test_stop (server);

}

static void server_test_setting_rejected (const ServerTest *server, const u16 setting, const u32 value, const u32 error) {

	Http2TestClient client;
	server_test_client_begin (&client, server);

	http2_client_send_settings (&client, &setting, &value, 1);

	server_test_check_goaway (&client, error);

	http2_client_close (&client);

}

// the values of the settings that RFC 9113 section 6.5.2 limits
static void test_server_settings_values (void) {

	ServerTest *server = server_test_start (NULL);

	server_test_setting_rejected (server, HTTP2_SETTING_ENABLE_PUSH, 2, HTTP2_ERROR_PROTOCOL_ERROR);
	server_test_setting_rejected (
		server, HTTP2_SETTING_INITIAL_WINDOW_SIZE, (u32) HTTP2_WINDOW_MAX_SIZE + 1, HTTP2_ERROR_FLOW_CONTROL_ERROR
	);
	server_test_setting_rejected (
		server, HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_FRAME_DEFAULT_MAX_SIZE - 1, HTTP2_ERROR_PROTOCOL_ERROR
	);
	server_test_setting_rejected (
		server, HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_FRAME_MAX_SIZE + 1, HTTP2_ERROR_PROTOCOL_ERROR
	);

	// the largest values, and a setting that the cerver does not know, are taken
	Http2TestClient client;
	server_test_client_begin (&client, server);

	const u16 settings[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE, HTTP2_SETTING_MAX_FRAME_SIZE, 0xFF };
	const u32 values[] = { HTTP2_WINDOW_MAX_SIZE, HTTP2_FRAME_MAX_SIZE, 1 };
	http2_client_send_settings (&client, settings, values, 3);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// the window of the connection: an increment of nothing, and one that takes it over its largest size
static void test_server_window_update (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	server_test_client_begin (&client, server);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 0);

	server_test_check_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);

	http2_client_close (&client);

	server_test_client_begin (&client, server);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_MAX_SIZE);

	server_test_check_goaway (&client, HTTP2_ERROR_FLOW_CONTROL_ERROR);

	http2_client_close (&client);

	// a valid one is taken
	server_test_client_begin (&client, server);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 1);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// a frame of a stream that its client never opened is an error of the connection (RFC 9113 section 5.1)
static void server_test_idle_frame (const u8 type, const u32 value) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_send_word (&client, type, SERVER_TEST_IDLE_STREAM, value);
	http2_client_expect_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);

	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_idle_update (void) {

	server_test_idle_frame (HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1);

}

static void test_server_idle_reset (void) {

	server_test_idle_frame (HTTP2_FRAME_TYPE_RST_STREAM, HTTP2_ERROR_CANCEL);

}

// a header block that did not end, followed by a frame that is not its next piece
static void server_test_block_interrupted (const ServerTest *server, const u8 type, const u8 flags, const u32 stream_id) {

	const Http2TestField fields[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/http2/ok" }, { ":authority", "localhost" }
	};

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	size_t size = 0;
	const u8 *block = http2_client_block (&client, fields, sizeof (fields) / sizeof (fields[0]), &size);
	const size_t piece = size / SERVER_TEST_BLOCK_PIECES;

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1, block, piece);
	http2_client_send_frame (&client, type, flags, stream_id, block + piece, size - piece);

	http2_client_expect_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);

	http2_client_close (&client);

}

// nothing comes between the frames of a header block, not the piece of another stream nor another frame of its
// own (RFC 9113 section 6.10)
static void test_server_continuation (void) {

	ServerTest *server = server_test_start (NULL);

	server_test_block_interrupted (server, HTTP2_FRAME_TYPE_CONTINUATION, HTTP2_FRAME_FLAG_END_HEADERS, 3);
	server_test_block_interrupted (server, HTTP2_FRAME_TYPE_DATA, 0, 1);

	server_test_stop (server);

}

// a client never pushes, and a frame of a type that is not known is ignored (RFC 9113 section 4.1)
static void test_server_frame_types (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	server_test_client_begin (&client, server);

	http2_client_send_frame (&client, SERVER_TEST_UNKNOWN_TYPE, 0, 0, server_test_ping, HTTP2_FRAME_PING_SIZE);
	http2_client_send_frame (&client, SERVER_TEST_UNKNOWN_TYPE, 0, 1, NULL, 0);

	server_test_check_ping (&client);

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PUSH_PROMISE, HTTP2_FRAME_FLAG_END_HEADERS, 1, server_test_ping, HTTP2_FRAME_WORD_SIZE);

	server_test_check_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);

	http2_client_close (&client);

	server_test_stop (server);

}

#pragma endregion

#pragma region defenses

// a client that does not acknowledge the settings of the cerver in time
static void test_server_settings_timeout (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.settings_timeout = SERVER_TEST_SETTINGS_TIMEOUT;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	server_test_client_begin (&client, server);

	server_test_check_goaway (&client, HTTP2_ERROR_SETTINGS_TIMEOUT);

	http2_client_close (&client);

	server_test_stop (server);

}

// the frames that ask for work and carry nothing have a limit in each window of time
static void test_server_ping_flood (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_CONTROL_FRAMES;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (unsigned int index = 0; index < (SERVER_TEST_CONTROL_FRAMES * 2); index++) {
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_PING_SIZE);
	}

	server_test_check_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);

	http2_client_close (&client);

	server_test_stop (server);

}

// a request that breaks the rules of the fields of HTTP/2 is malformed: only its stream ends, with a
// PROTOCOL_ERROR (RFC 9113 section 8.1.1), and its connection goes on
static void test_server_request_malformed (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// a name with upper case
	const Http2TestField upper[] = { { "X-Upper", "value" } };
	http2_client_request (&client, 1, "GET", "/http2/ok", upper, 1, true);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_PROTOCOL_ERROR);

	// a field of a connection
	const Http2TestField connection[] = { { "connection", "close" } };
	http2_client_request (&client, 3, "GET", "/http2/ok", connection, 1, true);
	http2_client_expect_reset (&client, 3, HTTP2_ERROR_PROTOCOL_ERROR);

	// without its path
	const Http2TestField pathless[] = { { ":method", "GET" }, { ":scheme", "http" }, { ":authority", "localhost" } };
	http2_client_send_headers (&client, 5, pathless, 3, true);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_PROTOCOL_ERROR);

	// a pseudo-header after a regular field
	const Http2TestField late[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { "accept", "*/*" }, { ":path", "/http2/ok" }
	};
	http2_client_send_headers (&client, 7, late, 4, true);
	http2_client_expect_reset (&client, 7, HTTP2_ERROR_PROTOCOL_ERROR);

	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 4);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// the streams that the cerver resets because of its client count as the ones that its client resets: a client
// can not make the cerver work without a limit with requests that are malformed
static void test_server_malformed_flood (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_resets = SERVER_TEST_RESETS;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const Http2TestField upper[] = { { "X-Upper", "value" } };
	for (u32 index = 0; index < (SERVER_TEST_RESETS * 2); index++) {
		http2_client_request (&client, (index * 2) + 1, "GET", "/http2/ok", upper, 1, true);
	}

	server_test_check_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client that opens streams and resets each one at once makes the cerver start requests that nobody waits for:
// its resets have a limit in each window of time
static void test_server_reset_flood (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_resets = SERVER_TEST_RESETS;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (u32 index = 0; index < (SERVER_TEST_RESETS * 2); index++) {
		const u32 stream_id = (index * 2) + 1;

		http2_client_request (&client, stream_id, "POST", "/http2/echo", NULL, 0, false);
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, HTTP2_ERROR_CANCEL);
	}

	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);

	http2_client_close (&client);

	server_test_stop (server);

}

// the DATA frames without bytes that do not end their stream count as control frames
static void test_server_empty_flood (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_CONTROL_FRAMES;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_request (&client, 1, "POST", "/http2/echo", NULL, 0, false);

	for (unsigned int index = 0; index < (SERVER_TEST_CONTROL_FRAMES * 2); index++) {
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 1, NULL, 0);
	}

	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client whose stream the cerver reset, with the limit of the frames that only ask for work
static ServerTest *server_test_dropped_start (Http2TestClient *client) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_CONTROL_FRAMES;

	ServerTest *server = server_test_start (&settings);

	http2_client_connect (client, server->port);

	// a body with more bytes than its request said
	const Http2TestField more[] = { { "content-length", "4" } };
	http2_client_request (client, 1, "POST", "/http2/echo", more, 1, false);
	http2_client_send_frame (client, HTTP2_FRAME_TYPE_DATA, 0, 1, server_test_piece, sizeof (server_test_piece) - 1);
	http2_client_expect_reset (client, 1, HTTP2_ERROR_PROTOCOL_ERROR);

	return server;

}

// the connection ended because of the frames of an attack, and it is counted as one of them
static void server_test_dropped_stop (ServerTest *server, Http2TestClient *client) {

	http2_client_expect_goaway (client, HTTP2_ERROR_ENHANCE_YOUR_CALM);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_abuse_connections == 1);

	http2_client_close (client);

	server_test_stop (server);

}

// the frames of a stream that the cerver reset are dropped without an answer, its client could have sent them
// before it knew: the ones that have no bytes ask for work and carry nothing, and they have a limit
static void test_server_dropped_flood (void) {

	Http2TestClient client;
	ServerTest *server = server_test_dropped_start (&client);

	// the ones with bytes are the body that was on its way, and they are not counted
	for (unsigned int index = 0; index < (SERVER_TEST_CONTROL_FRAMES * 2); index++) {
		http2_client_send_frame (
			&client, HTTP2_FRAME_TYPE_DATA, 0, 1, server_test_piece, sizeof (server_test_piece) - 1
		);
	}

	server_test_expect_ping (&client);

	for (unsigned int index = 0; index < (SERVER_TEST_CONTROL_FRAMES * 2); index++) {
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 1, NULL, 0);
	}

	server_test_dropped_stop (server, &client);

}

// the header blocks of a stream that the cerver reset are decoded and dropped: they have the same limit
static void test_server_dropped_blocks (void) {

	Http2TestClient client;
	ServerTest *server = server_test_dropped_start (&client);

	const Http2TestField trailers[] = { { "x-checksum", "abc" } };

	for (unsigned int index = 0; index < (SERVER_TEST_CONTROL_FRAMES * 2); index++) {
		http2_client_send_headers (&client, 1, trailers, 1, true);
	}

	server_test_dropped_stop (server, &client);

}

// a frame of settings with the window of the streams some times, the last one with a value
static void server_test_settings_windows (Http2TestClient *client, const unsigned int count, const u32 first, const u32 last) {

	u16 settings[SERVER_TEST_CONTROL_FRAMES * 2];
	u32 values[SERVER_TEST_CONTROL_FRAMES * 2];

	for (unsigned int index = 0; index < count; index++) {
		settings[index] = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
		values[index] = first;
	}

	values[count - 1] = last;

	http2_client_send_settings (client, settings, values, count);

}

// the settings of a frame are taken in their order (RFC 9113 section 6.5.3): a client can say the window of its
// streams more than once in a frame, but each one changes all its streams, so the ones after the first count as
// the frames that only ask for work
static void test_server_settings_repeated (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_CONTROL_FRAMES;

	ServerTest *server = server_test_start (&settings);

	// twice in a frame: the last one is the window of its streams
	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	server_test_settings_windows (&client, SERVER_TEST_SETTINGS_TWICE, 0, HTTP2_WINDOW_DEFAULT_SIZE);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/large", &response);
	test_check_false (response.reset);
	test_check_true (response.body_size == SERVER_TEST_LARGE_SIZE);
	http2_client_response_end (&response);

	// more times than the frames of that kind that a client can send
	server_test_settings_windows (&client, SERVER_TEST_CONTROL_FRAMES * 2, 0, HTTP2_WINDOW_DEFAULT_SIZE);
	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);

	http2_client_close (&client);

	// one that is not valid ends the connection, whatever the ones after it say
	http2_client_connect (&client, server->port);

	server_test_settings_windows (
		&client, SERVER_TEST_SETTINGS_TWICE, (u32) HTTP2_WINDOW_MAX_SIZE + 1, HTTP2_WINDOW_DEFAULT_SIZE
	);
	http2_client_expect_goaway (&client, HTTP2_ERROR_FLOW_CONTROL_ERROR);

	http2_client_close (&client);

	server_test_stop (server);

}

static void server_test_pings_send (Http2TestClient *client, const unsigned int count) {

	for (unsigned int index = 0; index < count; index++) {
		http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_PING_SIZE);
	}

}

// a client that reads the answers to its frames can ask for as many as the limit of its frames lets it:
// the ones that it took do not count, however many it asks for at once
static void test_server_answers_read (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_ANSWERS_BATCH * SERVER_TEST_ANSWERS_ROUNDS * 2;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (unsigned int round = 0; round < SERVER_TEST_ANSWERS_ROUNDS; round++) {
		server_test_pings_send (&client, SERVER_TEST_ANSWERS_BATCH);

		for (unsigned int index = 0; index < SERVER_TEST_ANSWERS_BATCH; index++) {
			Http2TestFrame frame;
			http2_client_expect (&client, &frame);
			test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_PING, NULL);
			test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
			http2_client_frame_delete (&frame);
		}
	}

	// nothing else follows them, and the connection goes on
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	server_test_expect_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_abuse_connections == 0);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// the bytes that wait in the socket of a client that does not read stopped growing: it is full, and the cerver
// has no more room to send to it
static void server_test_unread_full (const Http2TestClient *client) {

	const struct timespec pause = { 0, (long) SERVER_TEST_UNREAD_CHECK * 1000000L };

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());

	int before = -1;
	unsigned int same = 0;

	while ((same < SERVER_TEST_UNREAD_CHECKS) && (test_wait_now () < deadline)) {
		(void) nanosleep (&pause, NULL);

		int waiting = 0;
		test_check_int_eq (ioctl (client->fd, FIONREAD, &waiting), 0, NULL);

		same = (waiting == before) ? (same + 1) : 0;
		before = waiting;
	}

	test_check_unsigned_eq (same, SERVER_TEST_UNREAD_CHECKS, NULL);

}

// a client that takes all that the cerver can send it, and that reads nothing: its socket fills
// returns the streams that ended while the last requests arrived: a cerver can have the time for some
static unsigned int server_test_unread_start (Http2TestClient *client, const u16 port) {

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 whole = HTTP2_WINDOW_MAX_SIZE;

	http2_client_open (client, port);
	http2_client_start (client, &setting, &whole, 1);
	client->auto_window = false;

	http2_client_send_word (
		client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_MAX_SIZE - HTTP2_WINDOW_DEFAULT_SIZE
	);

	for (unsigned int index = 0; index < SERVER_TEST_UNREAD_STREAMS; index++) {
		http2_client_request (client, (index * 2) + 1, "GET", "/http2/large", NULL, 0, true);
	}

	// the cerver handled them all: the answer to a PING comes after them, and it is the last thing that is read
	return server_test_ping_ended (client);

}

// reads what the cerver sent until its GOAWAY frame; returns its error, or the one of no error without it
static u32 server_test_unread_goaway (Http2TestClient *client) {

	u32 error = HTTP2_ERROR_NO_ERROR;
	bool found = false;

	unsigned int frames = 0;

	Http2TestFrame frame;
	while (!found && http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if ((frame.header.type == HTTP2_FRAME_TYPE_GOAWAY) && (frame.header.length >= HTTP2_FRAME_GOAWAY_MIN_SIZE)) {
			error = http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE);

			found = true;
		}

		frames += 1;

		http2_client_frame_delete (&frame);
	}

	if (!found) {
		(void) fprintf (
			stderr, "\t\tno GOAWAY after %u frames, the connection %s\n", frames, client->closed ? "ended" : "is open"
		);
	}

	test_check_true (found);

	return error;

}

// a client that asks and does not read: the answers to its frames that it was given and did not take wait up
// to a limit, and the connection ends as the one of an attack
static void test_server_answers_unread (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_ANSWERS_BATCH * SERVER_TEST_ANSWERS_ROUNDS * 2;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	(void) server_test_unread_start (&client, server->port);

	// only a socket that takes no more tells that its client does not read
	server_test_unread_full (&client);

	for (unsigned int round = 0; round < SERVER_TEST_ANSWERS_ROUNDS; round++) {
		server_test_wait_milliseconds (test_milliseconds (SERVER_TEST_UNREAD_PAUSE));

		server_test_pings_send (&client, SERVER_TEST_ANSWERS_BATCH);
	}

	server_test_wait_milliseconds (test_milliseconds (SERVER_TEST_UNREAD_PAUSE));

	test_check_unsigned_eq (server_test_unread_goaway (&client), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL);

	test_check (
		http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT), "the server did not end the connection after its GOAWAY"
	);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_abuse_connections == 1);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client that reads slowly what the cerver has for it, and that asks while it does: the answers to its frames
// wait behind its responses and leave as it reads them, so they are never the ones of a client that does not
// read, however many it asks for
static void test_server_answers_slow (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_ANSWERS_BATCH * SERVER_TEST_ANSWERS_ROUNDS * 2;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	unsigned int ended = server_test_unread_start (&client, server->port);

	server_test_unread_full (&client);

	const struct timespec pause = { 0, (long) SERVER_TEST_SLOW_READ_PAUSE * 1000000L };

	unsigned int frames = 0;
	unsigned int asked = 0;
	unsigned int answers = 0;

	bool goaway = false;

	Http2TestFrame frame;
	while ((ended < SERVER_TEST_UNREAD_STREAMS) && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY) goaway = true;

		else if (frame.header.type == HTTP2_FRAME_TYPE_PING) answers += 1;

		else if ((frame.header.type == HTTP2_FRAME_TYPE_DATA) && (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM)) {
			ended += 1;
		}

		http2_client_frame_delete (&frame);

		frames += 1;

		if (!(frames % SERVER_TEST_SLOW_READ_FRAMES)) {
			http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_PING_SIZE);

			asked += 1;

			(void) nanosleep (&pause, NULL);
		}
	}

	test_check_true (!goaway);
	test_check_unsigned_eq (ended, SERVER_TEST_UNREAD_STREAMS, NULL);

	// in total, more than the ones that can wait at once for a client that does not read
	test_check_true (asked > SERVER_TEST_SLOW_READ_ANSWERS);

	// the ones that are left come, and nothing else: the connection goes on
	while ((answers < asked) && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_PING, NULL);

		answers += 1;

		http2_client_frame_delete (&frame);
	}

	test_check_unsigned_eq (answers, asked, NULL);

	server_test_expect_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_abuse_connections == 0);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a header block has the time of the headers of a request to end, counted from its first frame: a client that
// sends it little by little is not given more with each frame, and its connection ends
static void test_server_block_slow (void) {

	server_test_headers_timeout = test_milliseconds (SERVER_TEST_BLOCK_TIMEOUT);

	ServerTest *server = server_test_start (NULL);

	const u8 fragment[SERVER_TEST_BLOCK_FRAGMENT] = { 0 };

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_send_frame (
		&client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1, fragment, SERVER_TEST_BLOCK_FRAGMENT
	);

	for (unsigned int index = 0; index < SERVER_TEST_BLOCK_CONTINUATIONS; index++) {
		server_test_wait_milliseconds (test_milliseconds (SERVER_TEST_BLOCK_PAUSE));

		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_CONTINUATION, 0, 1, fragment, SERVER_TEST_BLOCK_FRAGMENT);
	}

	http2_client_expect_goaway (&client, HTTP2_ERROR_CANCEL);

	// a slow client is not an attack
	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 1);
	test_check_true (stats.n_abuse_connections == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a frame that comes little by little, a part of its header or a part of its payload, has a time to end, also while
// a stream of its connection is open
static void server_test_frame_slow (const u8 type, const u32 length, const size_t first) {

	server_test_headers_timeout = test_milliseconds (SERVER_TEST_BLOCK_TIMEOUT);

	ServerTest *server = server_test_start (NULL);

	u8 bytes[HTTP2_FRAME_HEADER_SIZE + SERVER_TEST_BLOCK_FRAGMENT] = { 0 };
	const Http2Frame frame = {
		length, type, 0, (u32) ((type == HTTP2_FRAME_TYPE_HEADERS) ? SERVER_TEST_FRAME_STREAM : 0)
	};
	http2_frame_header_write (bytes, &frame);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// its request waits for its body
	http2_client_request (&client, 1, "POST", "/http2/echo", NULL, 0, false);
	server_test_expect_ping (&client);

	http2_client_send_raw (&client, bytes, first);

	for (size_t index = 0; index < SERVER_TEST_BLOCK_CONTINUATIONS; index++) {
		server_test_wait_milliseconds (test_milliseconds (SERVER_TEST_BLOCK_PAUSE));

		http2_client_send_raw (&client, bytes + first + index, 1);
	}

	http2_client_expect_goaway (&client, HTTP2_ERROR_CANCEL);

	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_frame_slow (void) {

	server_test_frame_slow (HTTP2_FRAME_TYPE_HEADERS, SERVER_TEST_BLOCK_FRAGMENT, 1);
	server_test_frame_slow (HTTP2_FRAME_TYPE_HEADERS, SERVER_TEST_BLOCK_FRAGMENT, HTTP2_FRAME_HEADER_SIZE + 1);
	server_test_frame_slow (HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_HEADER_SIZE + 1);

}

// the connection ends because a frame did not arrive in time, after what its streams are answered
static void server_test_expect_late (Http2TestClient *client) {

	bool ended = false;
	while (!ended) {
		Http2TestFrame answer;
		http2_client_expect (client, &answer);

		ended = answer.header.type == HTTP2_FRAME_TYPE_GOAWAY;
		if (ended) {
			test_check_unsigned_eq (
				http2_frame_word_read (answer.payload + HTTP2_FRAME_WORD_SIZE), HTTP2_ERROR_CANCEL, NULL
			);
		}

		http2_client_frame_delete (&answer);
	}

}

// a DATA frame that did not arrive whole and that is not of a body that is being received has that time too: without
// its stream, or with one that ended while it came, also when its request still waits for its application
static void server_test_data_slow (
	const char *path, const u32 stream_id, const size_t first, const bool receives
) {

	server_test_headers_timeout = test_milliseconds (SERVER_TEST_BLOCK_TIMEOUT);
	server_test_request_timeout = receives ?
		test_milliseconds (SERVER_TEST_BLOCK_TIMEOUT) : test_milliseconds (SERVER_TEST_FRAME_REQUEST_TIMEOUT);

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const unsigned int deferred = __atomic_load_n (&server_test_deferred_count, __ATOMIC_SEQ_CST);

	http2_client_request (&client, 1, "POST", path, NULL, 0, false);
	http2_client_request (&client, SERVER_TEST_FRAME_STREAM, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_word (
		&client, HTTP2_FRAME_TYPE_RST_STREAM, receives ? SERVER_TEST_FRAME_STREAM : stream_id, HTTP2_ERROR_CANCEL
	);
	server_test_expect_ping (&client);

	u8 bytes[HTTP2_FRAME_HEADER_SIZE + SERVER_TEST_BLOCK_FRAGMENT] = { 0 };
	const Http2Frame frame = { SERVER_TEST_BLOCK_FRAGMENT, HTTP2_FRAME_TYPE_DATA, 0, stream_id };
	http2_frame_header_write (bytes, &frame);
	http2_client_send_raw (&client, bytes, first);

	server_test_expect_late (&client);

	if (__atomic_load_n (&server_test_deferred_count, __ATOMIC_SEQ_CST) != deferred) {
		(void) cerver_http_context_authentication_complete (
			__atomic_load_n (&server_test_deferred_context, __ATOMIC_SEQ_CST), true
		);
	}

	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_data_slow (void) {

	server_test_data_slow ("/http2/echo", SERVER_TEST_FRAME_STREAM, HTTP2_FRAME_HEADER_SIZE + 1, false);
	server_test_data_slow ("/http2/echo", 1, HTTP2_FRAME_HEADER_SIZE + 1, true);
	server_test_data_slow ("/http2/echo", 1, HTTP2_FRAME_HEADER_SIZE - 1, true);
	server_test_data_slow ("/http2/verdict/echo", 1, HTTP2_FRAME_HEADER_SIZE + 1, true);

}

// a frame that comes little by little and ends in time is taken, and the ones of a body only have the times of
// their request
static void test_server_frame_pieces (void) {

	server_test_headers_timeout = test_milliseconds (SERVER_TEST_BLOCK_TIMEOUT);

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_request (&client, 1, "POST", "/http2/echo", NULL, 0, false);

	// all of them take longer than the time of one
	u8 bytes[HTTP2_FRAME_HEADER_SIZE + SERVER_TEST_BLOCK_FRAGMENT] = { 0 };
	Http2Frame frame = { HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, 0, 0 };
	http2_frame_header_write (bytes, &frame);

	for (unsigned int index = 0; index < SERVER_TEST_FRAME_PINGS; index++) {
		http2_client_send_raw (&client, bytes, HTTP2_FRAME_HEADER_SIZE + 1);
		server_test_wait_milliseconds (test_milliseconds (SERVER_TEST_BLOCK_TIMEOUT / 3));
		http2_client_send_raw (&client, bytes + HTTP2_FRAME_HEADER_SIZE + 1, HTTP2_FRAME_PING_SIZE - 1);

		Http2TestFrame answer;
		http2_client_expect (&client, &answer);
		test_check_unsigned_eq (answer.header.type, HTTP2_FRAME_TYPE_PING, NULL);
		test_check_unsigned_eq (answer.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
		http2_client_frame_delete (&answer);
	}

	frame.length = SERVER_TEST_BLOCK_FRAGMENT;
	frame.type = HTTP2_FRAME_TYPE_DATA;
	frame.flags = HTTP2_FRAME_FLAG_END_STREAM;
	frame.stream_id = 1;
	http2_frame_header_write (bytes, &frame);
	(void) memset (bytes + HTTP2_FRAME_HEADER_SIZE, 'a', SERVER_TEST_BLOCK_FRAGMENT);

	http2_client_send_raw (&client, bytes, HTTP2_FRAME_HEADER_SIZE + 1);
	server_test_wait_milliseconds (test_milliseconds (SERVER_TEST_BLOCK_TIMEOUT * 2));
	http2_client_send_raw (&client, bytes + HTTP2_FRAME_HEADER_SIZE + 1, SERVER_TEST_BLOCK_FRAGMENT - 1);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_true (response.body_size == SERVER_TEST_BLOCK_FRAGMENT);
	http2_client_response_end (&response);

	http2_client_close (&client);

	server_test_stop (server);

}

// a header block that never ends is kept up to a limit of bytes: the frame that passes it ends the connection
static void test_server_block_flood (void) {

	ServerTest *server = server_test_start (NULL);

	u8 *fragment = (u8 *) calloc (1, HTTP2_FRAME_DEFAULT_MAX_SIZE);
	test_check_ptr (fragment);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_send_frame (
		&client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1, fragment, HTTP2_FRAME_DEFAULT_MAX_SIZE
	);

	for (unsigned int index = 1; index < SERVER_TEST_BLOCK_FRAMES; index++) {
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_CONTINUATION, 0, 1, fragment, HTTP2_FRAME_DEFAULT_MAX_SIZE);
	}

	// the block has all the bytes that it can have
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_CONTINUATION, 0, 1, fragment, HTTP2_FRAME_DEFAULT_MAX_SIZE);
	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);

	http2_client_close (&client);

	free (fragment);

	server_test_stop (server);

}

// the DATA that a client was sent pays for its WINDOW_UPDATE frames: one that answers each frame with two of them,
// of the stream and of the connection, gets a large response whole without sending any control frame. Also with
// frames that have less bytes than the ones that pay for an update
static void server_test_small_updates (const u32 window) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_UPDATE_CONTROL_FRAMES;

	ServerTest *server = server_test_start (&settings);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, &setting, &window, 1);
	client.auto_window = true;

	http2_client_request (&client, 1, "GET", "/http2/large", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));

	test_check_false (response.reset);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	test_check_true (response.max_data_frame <= window);
	test_check_true (response.body_size == SERVER_TEST_LARGE_SIZE);
	test_check_true (server_test_body_check (response.body, response.body_size));

	http2_client_response_end (&response);

	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));
	test_check_false (client.closed);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_small_updates (void) {

	server_test_small_updates (SERVER_TEST_UPDATE_WINDOW);

	server_test_small_updates (SERVER_TEST_UPDATE_WINDOW_SHORT);

}

// the ones that nothing paid for are control frames once the grace of the connection ended
static void test_server_updates_flood (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_CONTROL_FRAMES;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (unsigned int index = 0; index < HTTP2_ABUSE_UPDATE_GRACE; index++) {
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 1);
	}

	server_test_check_ping (&client);

	for (unsigned int index = 0; index < (SERVER_TEST_CONTROL_FRAMES * 2); index++) {
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 1);
	}

	server_test_check_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);

	http2_client_close (&client);

	server_test_stop (server);

}

// the response of a request without a body: its head with its status and the length of its body, and its body
// in DATA frames, the last one with END_STREAM
static void server_test_check_ok (const Http2TestResponse *response) {

	test_check_false (response->reset);
	test_check_true (response->ended);

	test_check_unsigned_eq (response->status, SERVER_TEST_STATUS_OK, NULL);

	test_check_ptr (http2_client_response_field (response, "server"));

	const char *length = http2_client_response_field (response, "content-length");
	test_check_ptr (length);
	test_check_true (response->body_size > 0);
	test_check_true ((size_t) strtoul (length, NULL, SERVER_TEST_DECIMAL_BASE) == response->body_size);

	// the fields of a connection of HTTP/1.1 never leave in a stream (RFC 9113 section 8.2.2)
	test_check_null_ptr (http2_client_response_field (response, "connection"));
	test_check_null_ptr (http2_client_response_field (response, "transfer-encoding"));

}

// a request of a stream reaches its handler and its response comes back in the stream, with the handler in the
// loop of the connection and in a thread of a pool; the connection goes on with more streams
static void server_test_get_path (const char *path) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (u32 index = 0; index < SERVER_TEST_REQUESTS; index++) {
		Http2TestResponse response;
		http2_client_get (&client, (index * 2) + 1, path, &response);

		server_test_check_ok (&response);

		test_check_unsigned_eq (response.n_data_frames, 1, NULL);

		http2_client_response_end (&response);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_test_handled, handled + SERVER_TEST_REQUESTS, TEST_WAIT_SECONDS),
		handled + SERVER_TEST_REQUESTS, NULL
	);

	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_streams == SERVER_TEST_REQUESTS);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_get (void) {

	server_test_get_path ("/http2/ok");

}

static void test_server_get_pool (void) {

	server_test_get_path ("/http2/pool");

}

// the response to a HEAD ends its stream with its head: the length of the body that it does not send is there
static void test_server_head (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_request (&client, 1, "HEAD", "/http2/ok", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));

	test_check_false (response.reset);
	test_check_true (response.ended);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	test_check_ptr (http2_client_response_field (&response, "content-length"));

	test_check_unsigned_eq (response.n_data_frames, 0, NULL);
	test_check_unsigned_eq (response.n_recorded, 1, NULL);
	test_check_true (response.types[0] == HTTP2_FRAME_TYPE_HEADERS);
	test_check_true ((response.flags[0] & HTTP2_FRAME_FLAG_END_STREAM) != 0);

	http2_client_response_end (&response);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// a body larger than the windows leaves as its client opens them, in frames that are never larger than the ones
// that it takes, and the one that completes its length ends the stream
static void server_test_large_path (const char *path) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	for (u32 index = 0; index < SERVER_TEST_REQUESTS; index++) {
		Http2TestResponse response;
		http2_client_get (&client, (index * 2) + 1, path, &response);

		test_check_false (response.reset);
		test_check_true (response.ended);
		test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);

		test_check_true (response.body_size == SERVER_TEST_LARGE_SIZE);
		test_check_true (server_test_body_check (response.body, response.body_size));

		test_check_true (response.max_data_frame <= HTTP2_FRAME_DEFAULT_MAX_SIZE);
		test_check_true (response.n_data_frames >= (SERVER_TEST_LARGE_SIZE / HTTP2_FRAME_DEFAULT_MAX_SIZE));

		// its last frame has bytes: no empty frame was needed to end the stream
		test_check_true (response.types[response.n_recorded - 1] == HTTP2_FRAME_TYPE_DATA);
		test_check_true ((response.flags[response.n_recorded - 1] & HTTP2_FRAME_FLAG_END_STREAM) != 0);

		http2_client_response_end (&response);
	}

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_large (void) {

	server_test_large_path ("/http2/large");

}

static void test_server_large_pool (void) {

	server_test_large_path ("/http2/large/pool");

}

static u64 server_test_completed (const ServerTest *server) {

	ThpoolStats stats;
	thpool_get_stats (server->cerver->thpool, &stats);

	return (u64) stats.completed_jobs;

}

static void server_test_completed_wait (const ServerTest *server, const u64 completed) {

	const struct timespec pause = { 0, 1000000L };

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while ((server_test_completed (server) < completed) && (test_wait_now () < deadline)) (void) nanosleep (&pause, NULL);

	test_check_unsigned_eq (server_test_completed (server), completed, NULL);

}

static void server_test_working_wait (const ServerTest *server, const unsigned int working) {

	const struct timespec pause = { 0, 1000000L };

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while ((thpool_get_num_threads_working (server->cerver->thpool) != working) && (test_wait_now () < deadline)) {
		(void) nanosleep (&pause, NULL);
	}

	test_check_unsigned_eq (thpool_get_num_threads_working (server->cerver->thpool), working, NULL);

}

// more clients than threads do not open their windows for a response that is whole: their threads are free for the other
// requests. The responses of one connection keep a part of the memory: over it, the thread of the next one waits
static void test_server_readers (void) {

	// far more than the waits of the test: only a thread that does not wait for its client ends before that
	server_test_send_timeout = SERVER_TEST_UNREAD_SEND_TIMEOUT * SERVER_TEST_MILLISECONDS;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient clients[SERVER_TEST_READERS];
	for (unsigned int index = 0; index < SERVER_TEST_READERS; index++) {
		http2_client_connect (&clients[index], server->port);
		http2_client_request (&clients[index], 1, "GET", "/http2/huge", NULL, 0, true);

		server_test_completed_wait (server, index + 1);
	}

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	other.auto_window = true;

	Http2TestResponse response;
	http2_client_get (&other, 1, "/http2/pool", &response);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	http2_client_response_end (&response);
	http2_client_close (&other);
	server_test_completed_wait (server, SERVER_TEST_READERS + 1);

	// a thread takes it, and it does not end
	http2_client_request (&clients[0], 3, "GET", "/http2/huge", NULL, 0, true);
	server_test_working_wait (server, 1);
	const struct timespec pause = { 0, (long) SERVER_TEST_UNREAD_PAUSE * 1000000L };
	(void) nanosleep (&pause, NULL);
	server_test_completed_wait (server, SERVER_TEST_READERS + 1);
	test_check_unsigned_eq (thpool_get_num_threads_working (server->cerver->thpool), 1, NULL);

	// each response is whole once its client opens its windows
	size_t received = 0;
	for (unsigned int index = 0; index < SERVER_TEST_READERS; index++) {
		const unsigned int streams = index ? 1 : 2;

		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_HUGE_SIZE * 2);
		for (unsigned int stream = 0; stream < streams; stream++) {
			http2_client_send_word (
				&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, (stream * 2) + 1, SERVER_TEST_HUGE_SIZE
			);
		}

		unsigned int ended = 0;
		while (ended < streams) {
			Http2TestFrame frame;
			http2_client_expect (&clients[index], &frame);

			test_check_true (frame.header.type != HTTP2_FRAME_TYPE_RST_STREAM);
			if (frame.header.type == HTTP2_FRAME_TYPE_DATA) received += frame.header.length;
			if (frame.header.stream_id && (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM)) ended += 1;

			http2_client_frame_delete (&frame);
		}

		http2_client_close (&clients[index]);
	}

	test_check_unsigned_eq (received, (size_t) SERVER_TEST_HUGE_SIZE * (SERVER_TEST_READERS + 1), NULL);

	server_test_stop (server);

}

// many streams of a connection that threads of a pool handle at the same time: each one gets its own response
// whole, and what they count of their connection (the bytes that it sent) is counted by all of them
static void test_server_concurrent_pool (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Http2TestResponse responses[SERVER_TEST_CONCURRENT];
	for (u32 index = 0; index < SERVER_TEST_CONCURRENT; index++) {
		http2_client_response_init (&responses[index], (index * 2) + 1);

		http2_client_request (
			&client, (index * 2) + 1, "GET", (index & 1) ? "/http2/large/pool" : "/http2/pool", NULL, 0, true
		);
	}

	test_check_true (http2_client_collect (
		&client, responses, SERVER_TEST_CONCURRENT, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS
	));

	for (u32 index = 0; index < SERVER_TEST_CONCURRENT; index++) {
		test_check_false (responses[index].reset);
		test_check_true (responses[index].ended);
		test_check_unsigned_eq (responses[index].status, SERVER_TEST_STATUS_OK, NULL);

		if (index & 1) {
			test_check_true (responses[index].body_size == SERVER_TEST_LARGE_SIZE);
			test_check_true (server_test_body_check (responses[index].body, responses[index].body_size));
		}

		http2_client_response_end (&responses[index]);
	}

	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_streams == SERVER_TEST_CONCURRENT);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a response whose head says that it has no body ends its stream with it
static void test_server_empty (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/empty", &response);

	test_check_false (response.reset);
	test_check_true (response.ended);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	test_check_str_eq (http2_client_response_field (&response, "content-length"), "0", NULL);

	test_check_unsigned_eq (response.n_data_frames, 0, NULL);
	test_check_unsigned_eq (response.n_recorded, 1, NULL);
	test_check_true ((response.flags[0] & HTTP2_FRAME_FLAG_END_STREAM) != 0);

	http2_client_response_end (&response);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// what was written of an aborted response arrives, and then the reset of its stream: its connection goes on
static void test_server_pieces_aborted (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/pieces/aborted", &response);

	test_check_true (response.reset);
	test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_INTERNAL_ERROR, NULL);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	test_check_unsigned_eq (response.body_size, sizeof (server_test_piece) - 1, NULL);
	http2_client_response_end (&response);

	http2_client_get (&client, 3, "/http2/ok", &response);
	test_check_false (response.reset);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);

	server_test_stop (server);

}

// a response in pieces has no length and no chunks: each piece is DATA, and an empty frame ends its stream
static void test_server_pieces (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/pieces", &response);

	test_check_false (response.reset);
	test_check_true (response.ended);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);

	test_check_null_ptr (http2_client_response_field (&response, "content-length"));
	test_check_null_ptr (http2_client_response_field (&response, "transfer-encoding"));

	const size_t piece = sizeof (server_test_piece) - 1;
	test_check_true (response.body_size == (piece * SERVER_TEST_PIECES));
	for (unsigned int index = 0; index < SERVER_TEST_PIECES; index++) {
		test_check_true (!memcmp (response.body + (index * piece), server_test_piece, piece));
	}

	http2_client_response_end (&response);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// the file of the tests, with the bytes of the large body
static void server_test_file_create (const size_t size) {

	char *body = (char *) malloc (size);
	test_check_ptr (body);
	server_test_body_fill (body, size);

	FILE *file = fopen (server_test_file_name, "w");
	test_check_ptr (file);
	test_check_true (fwrite (body, 1, size, file) == size);
	(void) fclose (file);

	free (body);

}

// a 204 or a 304 ends its stream with its head, without the body that its handler gives it
static void test_server_no_body (void) {

	static const char *const kinds[] = { "text", "message", "file", "prepared", "length", "pieces" };
	static const unsigned int statuses[] = { HTTP_STATUS_NO_CONTENT, HTTP_STATUS_NOT_MODIFIED };

	ServerTest *server = server_test_start (NULL);

	server_test_file_create (SERVER_TEST_LARGE_SIZE);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u32 stream_id = 1;
	for (size_t i = 0; i < (2 * sizeof (kinds) / sizeof (kinds[0])); i++, stream_id += 2) {
		const unsigned int status = statuses[i % 2];

		char path[SERVER_TEST_BODY_PATH_SIZE] = { 0 };
		(void) snprintf (path, SERVER_TEST_BODY_PATH_SIZE, "/http2/bodies/%u/%s", status, kinds[i / 2]);

		Http2TestResponse response;
		http2_client_get (&client, stream_id, path, &response);

		test_check_false (response.reset);
		test_check_true (response.ended);
		test_check_unsigned_eq (response.status, status, NULL);
		test_check_unsigned_eq (response.n_data_frames, 0, NULL);
		if (status == HTTP_STATUS_NO_CONTENT) {
			test_check_null_ptr (http2_client_response_field (&response, "content-length"));
		}

		http2_client_response_end (&response);
	}

	http2_client_close (&client);
	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// the bytes of a file leave as DATA frames, the header of each one with its range of the file
static void test_server_file (void) {

	server_test_file_create (SERVER_TEST_LARGE_SIZE);

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/file", &response);

	test_check_false (response.reset);
	test_check_true (response.ended);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);

	test_check_true (response.body_size == SERVER_TEST_LARGE_SIZE);
	test_check_true (server_test_body_check (response.body, response.body_size));
	test_check_true (response.max_data_frame <= HTTP2_FRAME_DEFAULT_MAX_SIZE);

	http2_client_response_end (&response);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// the DATA frames of a range only have its bytes, and a file that ends before the end of the range resets its stream
static void test_server_file_range (void) {

	server_test_file_create (SERVER_TEST_LARGE_SIZE);

	char *body = (char *) malloc (SERVER_TEST_LARGE_SIZE);
	test_check_ptr (body);
	server_test_body_fill (body, SERVER_TEST_LARGE_SIZE);

	char range[SERVER_TEST_RANGE_SIZE] = { 0 };
	char content_range[SERVER_TEST_RANGE_SIZE] = { 0 };
	const size_t length = SERVER_TEST_LARGE_SIZE - (2 * SERVER_TEST_RANGE_START);
	const size_t last = SERVER_TEST_RANGE_START + length - 1;
	(void) snprintf (range, SERVER_TEST_RANGE_SIZE, "bytes=%d-%zu", SERVER_TEST_RANGE_START, last);
	(void) snprintf (
		content_range, SERVER_TEST_RANGE_SIZE,
		"bytes %d-%zu/%zu", SERVER_TEST_RANGE_START, last, (size_t) SERVER_TEST_LARGE_SIZE
	);

	const Http2TestField field = { "range", range };

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Http2TestResponse response;
	http2_client_request (&client, 1, "GET", "/http2/file", &field, 1, true);
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));

	test_check_false (response.reset);
	test_check_unsigned_eq (response.status, HTTP_STATUS_PARTIAL_CONTENT, NULL);
	test_check_str_eq (http2_client_response_field (&response, "content-range"), content_range, NULL);
	test_check_true (response.body_size == length);
	test_check_true (!memcmp (response.body, body + SERVER_TEST_RANGE_START, length));
	http2_client_response_end (&response);

	http2_client_request (&client, 3, "GET", "/http2/file/short", &field, 1, true);
	http2_client_response_init (&response, 3);
	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));

	test_check_true (response.reset);
	test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_INTERNAL_ERROR, NULL);
	test_check_true (response.body_size < length);
	http2_client_response_end (&response);

	server_test_expect_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

	free (body);

	(void) remove (server_test_file_name);

}

// a response takes the whole window of its stream, and of its connection, and waits for the one of its stream, that its
// client never gives back
static void server_test_window_take (Http2TestClient *client, const u32 stream_id, const char *path) {

	client->auto_window = false;

	http2_client_request (client, stream_id, "GET", path, NULL, 0, true);

	size_t received = 0;

	Http2TestFrame frame;
	while (received < HTTP2_WINDOW_DEFAULT_SIZE) {
		http2_client_expect (client, &frame);

		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) received += frame.header.length;

		// the table of its decoder follows every header block, for the responses that come next
		if (frame.header.type == HTTP2_FRAME_TYPE_HEADERS) {
			test_check_unsigned_eq (
				http2_hpack_decode (client->decoder, frame.payload, frame.header.length, 0, NULL, NULL),
				HTTP2_HPACK_ERROR_NONE, NULL
			);
		}

		http2_client_frame_delete (&frame);
	}

	// its connection takes the other responses, only its stream stays closed
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, (u32) received);

	client->auto_window = true;

}

// a file that ends before the length that its head said: its stream is reset after the frame that took its bytes,
// and the other ones of its connection go on
static void server_test_file_short (const u32 window, const size_t size) {

	server_test_file_create (size);

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_open (&client, server->port);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	http2_client_start (&client, &setting, &window, 1);

	const bool whole = window > size;
	if (whole) http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, window);

	client.auto_window = true;

	http2_client_request (&client, 1, "GET", "/http2/file/short", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/http2/ok", NULL, 0, true);

	Http2TestResponse responses[SERVER_TEST_FILE_SHORT_RESPONSES];
	http2_client_response_init (&responses[0], 1);
	http2_client_response_init (&responses[1], 3);
	test_check_true (http2_client_collect (
		&client, responses, SERVER_TEST_FILE_SHORT_RESPONSES, HTTP2_TEST_CLIENT_TIMEOUT
	));

	// its client never takes it as a whole response
	test_check_true (responses[0].reset);
	test_check_unsigned_eq (responses[0].reset_error, HTTP2_ERROR_INTERNAL_ERROR, NULL);
	test_check_true (responses[0].body_size < size);
	for (unsigned int index = 0; index < responses[0].n_recorded; index++) {
		test_check_false (responses[0].flags[index] & HTTP2_FRAME_FLAG_END_STREAM);
	}

	server_test_check_ok (&responses[1]);

	http2_client_response_end (&responses[0]);
	http2_client_response_end (&responses[1]);

	// nothing else of the file comes, and the bytes that were not sent took nothing from the connection
	server_test_expect_ping (&client);

	// its stream was reset, whatever it was before: the error of a late frame of it is only counted
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, 0);
	server_test_expect_ping (&client);

	Http2TestResponse response;
	http2_client_get (&client, 5, "/http2/large", &response);
	test_check_true (server_test_body_check (response.body, response.body_size));
	test_check_true (response.body_size == SERVER_TEST_LARGE_SIZE);
	http2_client_response_end (&response);

	if (!whole) server_test_window_take (&client, 7, "/http2/large");

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 1);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// while its frames wait for the window of its client, or for a place in the output, and with all of them there: its
// stream already ended for the cerver
static void test_server_file_short (void) {

	server_test_file_short (HTTP2_WINDOW_DEFAULT_SIZE, SERVER_TEST_LARGE_SIZE);
	server_test_file_short (SERVER_TEST_FILE_SHORT_WINDOW, SERVER_TEST_LARGE_SIZE);
	server_test_file_short (SERVER_TEST_FILE_SHORT_WINDOW, SERVER_TEST_FILE_SHORT_WHOLE);

}

// more videos than threads, over the files that can stay open: the thread of each one ends before its client reads any
// of it, and all of them are whole when it does
static void test_server_videos (void) {

	// more than what a stream takes without a wait
	server_test_file_create (SERVER_TEST_HUGE_SIZE);

	// far more than the waits of the test: only a thread that does not wait for its client ends before that
	server_test_send_timeout = SERVER_TEST_UNREAD_SEND_TIMEOUT * SERVER_TEST_MILLISECONDS;

	ServerTest *server = server_test_start (NULL);
	__atomic_store_n (&server->http_cerver->output.max_files, 1, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse responses[SERVER_TEST_READERS];
	for (u32 index = 0; index < SERVER_TEST_READERS; index++) {
		const u32 id = (index * 2) + 1;
		http2_client_request (&client, id, "GET", "/http2/video", NULL, 0, true);
		http2_client_response_init (&responses[index], id);

		server_test_completed_wait (server, index + 1);
	}

	test_check_unsigned_eq (__atomic_load_n (&server->http_cerver->output.files, __ATOMIC_SEQ_CST), 1, NULL);

	client.auto_window = true;
	test_check_true (http2_client_collect (&client, responses, SERVER_TEST_READERS, HTTP2_TEST_CLIENT_TIMEOUT));
	for (unsigned int index = 0; index < SERVER_TEST_READERS; index++) {
		test_check_unsigned_eq (responses[index].status, SERVER_TEST_STATUS_OK, NULL);
		test_check_true (responses[index].ended && !responses[index].reset);
		test_check_true (responses[index].body_size == SERVER_TEST_HUGE_SIZE);
		test_check_true (server_test_body_check (responses[index].body, responses[index].body_size));
		http2_client_response_end (&responses[index]);
	}

	http2_client_close (&client);
	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// a file that does not stay open is whole while it is the same one; when another one takes its name its stream is reset,
// also with the same bytes, and the other ones go on
static void test_server_file_closed (void) {

	server_test_file_create (SERVER_TEST_LARGE_SIZE);

	ServerTest *server = server_test_start (NULL);
	__atomic_store_n (&server->http_cerver->output.max_files, 0, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_open (&client, server->port);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 window = SERVER_TEST_FILE_SHORT_WINDOW;
	http2_client_start (&client, &setting, &window, 1);
	client.auto_window = true;

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/file", &response);
	test_check_true (response.ended && !response.reset);
	test_check_true (response.body_size == SERVER_TEST_LARGE_SIZE);
	test_check_true (server_test_body_check (response.body, response.body_size));
	http2_client_response_end (&response);

	// the window of the stream is less than the file: some of it is sent after the other one is there
	client.auto_window = false;
	http2_client_request (&client, 3, "GET", "/http2/file", NULL, 0, true);
	server_test_completed_wait (server, 2);
	test_check_unsigned_eq (__atomic_load_n (&server->http_cerver->output.files, __ATOMIC_SEQ_CST), 0, NULL);

	test_check_int_eq (rename (server_test_file_name, server_test_file_kept), 0, NULL);
	server_test_file_create (SERVER_TEST_LARGE_SIZE);

	client.auto_window = true;
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, SERVER_TEST_LARGE_SIZE);

	http2_client_response_init (&response, 3);
	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	test_check_true (response.reset);
	test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_INTERNAL_ERROR, NULL);
	test_check_true (response.body_size < SERVER_TEST_LARGE_SIZE);
	http2_client_response_end (&response);

	http2_client_get (&client, 5, "/http2/file", &response);
	test_check_true (response.ended && (response.body_size == SERVER_TEST_LARGE_SIZE));
	http2_client_response_end (&response);

	// many at once: the frames of each one do not go into the parts of the other ones
	u32 streams[SERVER_TEST_CLOSED_FILES];
	Http2TestResponse responses[SERVER_TEST_CLOSED_FILES];
	for (u32 i = 0; i < SERVER_TEST_CLOSED_FILES; i++) {
		streams[i] = 7 + (i * 2);
		http2_client_request (&client, streams[i], "GET", "/http2/file", NULL, 0, true);
		http2_client_response_init (&responses[i], streams[i]);
	}

	test_check_true (http2_client_collect (&client, responses, SERVER_TEST_CLOSED_FILES, HTTP2_TEST_CLIENT_TIMEOUT));
	for (u32 i = 0; i < SERVER_TEST_CLOSED_FILES; i++) {
		test_check_true (responses[i].ended && !responses[i].reset && (responses[i].body_size == SERVER_TEST_LARGE_SIZE));
		test_check_true (server_test_body_check (responses[i].body, responses[i].body_size));
		http2_client_response_end (&responses[i]);
	}

	http2_client_close (&client);

	server_test_stop (server);

	(void) remove (server_test_file_name);
	(void) remove (server_test_file_kept);

}

// a request whose handler a test holds in a thread of the pool: returns when the handler is running
static void server_test_held_request (Http2TestClient *client, const u32 stream_id, const char *path) {

	const unsigned int entered = __atomic_load_n (&server_test_entered, __ATOMIC_SEQ_CST);

	__atomic_store_n (&server_test_released, 0, __ATOMIC_SEQ_CST);

	http2_client_request (client, stream_id, "GET", path, NULL, 0, true);

	test_check_unsigned_eq (
		test_wait_counter (&server_test_entered, entered + 1, TEST_WAIT_SECONDS), entered + 1, NULL
	);

}

// the handlers that were held go on, and end
static void server_test_held_release (const unsigned int handled) {

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (
		test_wait_counter (&server_test_handled, handled + 1, TEST_WAIT_SECONDS), handled + 1, NULL
	);

}

// a PRIORITY frame with an error of its stream, on one whose handler runs: the stream ends as with any other
// error of its own, so nothing of its response follows the reset, and its connection goes on
static void test_server_priority_open (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");

	// without one of its bytes
	const u8 priority[HTTP2_FRAME_PRIORITY_SIZE] = { 0 };
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PRIORITY, 0, 1, priority, HTTP2_FRAME_PRIORITY_SIZE - 1);

	http2_client_expect_reset (&client, 1, HTTP2_ERROR_FRAME_SIZE_ERROR);

	server_test_held_release (handled);

	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	Http2TestResponse response;
	http2_client_get (&client, 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 1);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a cerver without a timeout for the settings waits for the ones of its client without a deadline
static void test_server_settings_wait (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.settings_timeout = 0;

	ServerTest *server = server_test_start (&settings);

	// its settings are never acknowledged
	Http2TestClient client;
	server_test_client_begin (&client, server);

	// the cerver acknowledges the ones of its client, and it does not end the connection
	Http2TestFrame frame;
	while (http2_client_next (&client, &frame, SERVER_TEST_SETTINGS_TIMEOUT * SERVER_TEST_MILLISECONDS)) {
		test_check_true (frame.header.type != HTTP2_FRAME_TYPE_GOAWAY);

		http2_client_frame_delete (&frame);
	}

	server_test_expect_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client that takes frames bigger than the ones of the protocol is sent the ones that every client takes: a
// response is not copied whole to the output of its connection
static void test_server_frame_limit (void) {

	ServerTest *server = server_test_start (NULL);

	const u16 names[] = { HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { SERVER_TEST_FRAME_BIG, HTTP2_WINDOW_MAX_SIZE };

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, names, values, sizeof (names) / sizeof (names[0]));

	http2_client_send_word (
		&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_MAX_SIZE - HTTP2_WINDOW_DEFAULT_SIZE
	);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/large", &response);

	test_check_true (response.body_size == SERVER_TEST_LARGE_SIZE);
	test_check_true (response.n_data_frames >= (SERVER_TEST_LARGE_SIZE / HTTP2_FRAME_DEFAULT_MAX_SIZE));

	http2_client_response_end (&response);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client that resets a stream while a thread handles its request: what the handler writes fails, nothing of
// the stream is sent after it, its place is free again and its connection goes on
static void test_server_reset_pool (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	// the reset was handled before the handler goes on
	server_test_check_ping (&client);

	server_test_held_release (handled);

	// the next frames are the ones of the next stream: the one that was reset sent nothing
	Http2TestResponse response;
	http2_client_get (&client, 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_reset_streams == 1);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

static void server_test_check_limited (Http2TestClient *client, const u32 stream_id, const char *path, const unsigned int status) {

	Http2TestResponse response;
	http2_client_get (client, stream_id, path, &response);
	test_check_unsigned_eq (response.status, status, NULL);
	test_check_ptr (http2_client_response_field (&response, "retry-after"));
	test_check_false (response.reset);
	http2_client_response_end (&response);

}

// each stream is a request for the limiters: one that is rejected ends alone, its connection goes on, and one
// that its client resets gives its place back
static void test_server_limits (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/limited", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	server_test_check_limited (&client, 3, "/http2/limited", SERVER_TEST_STATUS_LIMITED);

	server_test_held_request (&client, 5, "/http2/placed");
	server_test_check_limited (&client, 7, "/http2/placed", SERVER_TEST_STATUS_SATURATED);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 5, HTTP2_ERROR_CANCEL);
	server_test_check_ping (&client);
	server_test_held_release (handled + 1);

	// the place was given back when the handler ended
	http2_client_get (&client, 9, "/http2/placed", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check_true (server_test_stats (server).n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client that leaves while a thread handles the request of one of its streams: the connection is not
// released until the thread gave the stream back, and the cerver goes on with its other clients
static void test_server_close_pool (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");

	http2_client_close (&client);

	// the cerver saw the end of its client before the handler goes on
	server_test_request_ok (server);

	server_test_held_release (handled + 1);

	Http2TestClient other;
	http2_client_connect (&other, server->port);

	Http2TestResponse response;
	http2_client_get (&other, 1, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	http2_client_close (&other);

	server_test_stop (server);

}

// three requests for the pool of one thread and one place: the handler of the first one is held, the second
// one waits in the queue of the pool, and the third one is parked in its loop
static void server_test_narrow_fill (Http2TestClient *client) {

	server_test_held_request (client, 1, "/http2/narrow");

	http2_client_request (client, 3, "GET", "/http2/narrow", NULL, 0, true);
	http2_client_request (client, 5, "GET", "/http2/narrow", NULL, 0, true);

	// the cerver handled the three: the answer to a PING comes after them, and nothing of the two that wait
	// came before it
	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_PING_SIZE);

	bool answered = false;

	Http2TestFrame frame;
	while (!answered && http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		test_check_true (frame.header.stream_id == 0);

		answered = (frame.header.type == HTTP2_FRAME_TYPE_PING);

		http2_client_frame_delete (&frame);
	}

	test_check_true (answered);

}

// a client that leaves with a stream parked for a pool, one in its queue and one in its thread: the parked one
// leaves the list of its lane before its memory goes back, and the other two end when their thread returns
static void test_server_close_parked (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_narrow_fill (&client);

	http2_client_close (&client);

	// the cerver saw the end of its client before the handlers go on
	server_test_request_ok (server);

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	// the one of the thread and the one of the queue ran; the parked one never did
	test_check_unsigned_eq (
		test_wait_counter (&server_test_handled, handled + 3, TEST_WAIT_SECONDS), handled + 3, NULL
	);

	// the pool takes requests again
	Http2TestClient other;
	http2_client_connect (&other, server->port);

	Http2TestResponse response;
	http2_client_get (&other, 1, "/http2/narrow", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	// its handler counts it after it answers
	test_check_unsigned_eq (
		test_wait_counter (&server_test_handled, handled + 4, TEST_WAIT_SECONDS), handled + 4, NULL
	);

	http2_client_close (&other);

	server_test_stop (server);

}

static void server_test_pause (void) {

	struct timespec interval = { 0, SERVER_TEST_PAUSE_INTERVAL };
	(void) nanosleep (&interval, NULL);

}

static void server_test_pause_for (const long nanoseconds) {

	struct timespec interval = { 0, nanoseconds };
	(void) nanosleep (&interval, NULL);

}

// true for a thread of the process whose name is the one of the thread of an event loop
static bool server_test_task_is_event_loop (const char *task) {

	char path[SERVER_TEST_TASK_PATH_SIZE] = { 0 };
	(void) snprintf (path, SERVER_TEST_TASK_PATH_SIZE, SERVER_TEST_TASK_DIRECTORY "/%s/comm", task);

	char name[SERVER_TEST_THREAD_NAME_SIZE] = { 0 };

	FILE *file = fopen (path, "r");
	if (file) {
		if (!fgets (name, SERVER_TEST_THREAD_NAME_SIZE, file)) name[0] = '\0';

		(void) fclose (file);
	}

	return !strncmp (name, server_test_events_thread, strlen (server_test_events_thread));

}

// the threads of the event loops that are alive in the process: the loops of a cerver that was not drained are
// not joined, so they are still counted after its teardown
static size_t server_test_event_threads_alive (void) {

	size_t count = 0;

	DIR *directory = opendir (SERVER_TEST_TASK_DIRECTORY);
	if (directory) {
		const struct dirent *entry = readdir (directory);
		while (entry) {
			if ((entry->d_name[0] != '.') && server_test_task_is_event_loop (entry->d_name)) count += 1;

			entry = readdir (directory);
		}

		(void) closedir (directory);
	}

	return count;

}

// the teardown of a cerver that was drained joined the threads of its loops: the ones that were alive before
// it started are the ones that are left
static void server_test_event_threads_expect (const size_t threads) {

	const double deadline = test_wait_now () + (SERVER_TEST_THREAD_EXIT_WAIT * (double) test_time_scale ());
	while ((server_test_event_threads_alive () != threads) && (test_wait_now () < deadline)) server_test_pause ();

	const size_t alive = server_test_event_threads_alive ();
	if (alive != threads) {
		(void) fprintf (stderr, "\t\tevent threads %zu before, %zu after the drain\n", threads, alive);
	}

	test_check (alive == threads, "the cerver was not drained");

}

// waits until the deferred response of a request is not in a state anymore, returns the one that it has
static unsigned int server_test_deferred_leaves (
	const CerverHttpContext *context, const HttpConnectionDeferred state
) {

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());

	unsigned int current = __atomic_load_n (&context->connection->deferred, __ATOMIC_SEQ_CST);
	while ((current == (unsigned int) state) && (test_wait_now () < deadline)) {
		server_test_pause ();

		current = __atomic_load_n (&context->connection->deferred, __ATOMIC_SEQ_CST);
	}

	return current;

}

// a request whose handler defers its response and returns: returns its context once the request waits for
// who completes it
static CerverHttpContext *server_test_deferred_request (
	Http2TestClient *client, const u32 stream_id, const char *path
) {

	const unsigned int deferred = __atomic_load_n (&server_test_deferred_count, __ATOMIC_SEQ_CST);

	http2_client_request (client, stream_id, "GET", path, NULL, 0, true);

	test_check_unsigned_eq (
		test_wait_counter (&server_test_deferred_count, deferred + 1, TEST_WAIT_SECONDS), deferred + 1, NULL
	);

	CerverHttpContext *context = __atomic_load_n (&server_test_deferred_context, __ATOMIC_SEQ_CST);

	// the handler counted itself before it returned: until then its request is not given up
	test_check_true (
		server_test_deferred_leaves (context, HTTP_CONNECTION_DEFERRED_ASKED) != HTTP_CONNECTION_DEFERRED_ASKED
	);

	return context;

}

// waits until the cerver tells the owner of a deferred request that its client is gone, and until its loop gave the
// request up: it tells the first one before the second one, and who completes the request between them is not late
static bool server_test_client_gone (CerverHttpContext *context) {

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());
	while (!cerver_http_context_client_is_gone (context) && (test_wait_now () < deadline)) server_test_pause ();

	return cerver_http_context_client_is_gone (context)
		&& (server_test_deferred_leaves (context, HTTP_CONNECTION_DEFERRED_WAITING) == HTTP_CONNECTION_DEFERRED_ABANDONED);

}

// a client that leaves with a stream whose response is deferred, in its loop and in a thread of the pool: the
// request is given up when its connection ends, because nothing of its loop visits the streams of a connection
// that ended. Who completes it later is told that it is late, and the cerver is drained
static void server_test_close_deferred_path (const char *path) {

	const size_t threads = server_test_event_threads_alive ();

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	CerverHttpContext *context = server_test_deferred_request (&client, 1, path);

	http2_client_close (&client);

	test_check_true (server_test_client_gone (context));

	// the cerver handled the end of its client: the connection of the next request is another one
	server_test_request_ok (server);

	test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);

	server_test_stop (server);

	server_test_event_threads_expect (threads);

}

// what a stream is doing when it is cut
typedef enum ServerTestCutState {

	SERVER_TEST_CUT_HEAD,
	SERVER_TEST_CUT_BODY,
	SERVER_TEST_CUT_POOL,
	SERVER_TEST_CUT_PARKED,
	SERVER_TEST_CUT_DEFERRED,
	SERVER_TEST_CUT_DEFERRED_POOL,
	SERVER_TEST_CUT_WRITING,
	SERVER_TEST_CUT_WRITING_POOL,

	SERVER_TEST_CUT_STATES

} ServerTestCutState;

// how it is cut: its client ends its connection, resets it, or resets only the stream
typedef enum ServerTestCutForm {

	SERVER_TEST_CUT_END,
	SERVER_TEST_CUT_CONNECTION_RESET,
	SERVER_TEST_CUT_STREAM_RESET,

	SERVER_TEST_CUT_FORMS

} ServerTestCutForm;

// a request that is being read: its head without its last frame, or its body without its end
static void server_test_cut_reading (Http2TestClient *client, const bool head) {

	const Http2TestField length = { "content-length", server_test_read_length };

	if (head) {
		const Http2TestField fields[] = { { ":method", "GET" }, { ":scheme", "http" }, { ":path", "/http2/ok" } };

		size_t size = 0;
		const u8 *block = http2_client_block (client, fields, sizeof (fields) / sizeof (fields[0]), &size);

		http2_client_send_frame (
			client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1, block, size
		);
	}

	else {
		http2_client_request (client, 1, "POST", "/http2/echo", &length, 1, false);
		http2_client_send_data (client, 1, server_test_piece, sizeof (server_test_piece) - 1, false);
	}

}

// takes a stream to its state, returns its id; the handlers that a test holds are counted
static u32 server_test_cut_reach (
	Http2TestClient *client, const ServerTestCutState state, unsigned int *held, CerverHttpContext **context
) {

	u32 stream_id = 1;

	switch (state) {
		case SERVER_TEST_CUT_POOL:
			server_test_held_request (client, stream_id, "/http2/held");
			*held = 1;
			break;

		case SERVER_TEST_CUT_PARKED:
			server_test_narrow_fill (client);
			stream_id = SERVER_TEST_PARKED_STREAM;
			*held = 2;
			break;

		case SERVER_TEST_CUT_DEFERRED:
			*context = server_test_deferred_request (client, stream_id, "/http2/deferred");
			break;

		case SERVER_TEST_CUT_DEFERRED_POOL:
			*context = server_test_deferred_request (client, stream_id, "/http2/deferred/pool");
			break;

		case SERVER_TEST_CUT_WRITING: server_test_window_take (client, 1, "/http2/large"); break;
		case SERVER_TEST_CUT_WRITING_POOL: server_test_window_take (client, 1, "/http2/large/pool"); break;

		default: server_test_cut_reading (client, state == SERVER_TEST_CUT_HEAD); break;
	}

	return stream_id;

}

// the connection of a stream that was reset goes on; the one of any other cut is over for its client
static void server_test_cut_apply (Http2TestClient *client, const u32 stream_id, const ServerTestCutForm form) {

	if (form == SERVER_TEST_CUT_STREAM_RESET) {
		http2_client_send_word (client, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, HTTP2_ERROR_CANCEL);

		server_test_check_ping (client);
	}

	else {
		// a close that does not wait resets the connection
		const struct linger reset = { 1, 0 };
		if (form == SERVER_TEST_CUT_CONNECTION_RESET) {
			test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (struct linger)), 0, NULL);
		}

		http2_client_close (client);
	}

}

// the connection of a stream that was reset answers the next one, and the two that had the pool of a parked one
static void server_test_cut_next (Http2TestClient *client, const bool parked) {

	Http2TestResponse responses[SERVER_TEST_CUT_RESPONSES];
	http2_client_response_init (&responses[0], SERVER_TEST_CUT_NEXT_STREAM);
	http2_client_response_init (&responses[1], 1);
	http2_client_response_init (&responses[2], 3);

	const unsigned int count = parked ? SERVER_TEST_CUT_RESPONSES : 1;

	http2_client_request (client, SERVER_TEST_CUT_NEXT_STREAM, "GET", "/http2/ok", NULL, 0, true);
	test_check_true (http2_client_collect (client, responses, count, HTTP2_TEST_CLIENT_TIMEOUT));

	for (unsigned int index = 0; index < count; index++) server_test_check_ok (&responses[index]);

	for (unsigned int index = 0; index < SERVER_TEST_CUT_RESPONSES; index++) {
		http2_client_response_end (&responses[index]);
	}

}

static void server_test_cut (const ServerTest *server, const ServerTestCutState state, const ServerTestCutForm form) {

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	unsigned int held = 0;
	CerverHttpContext *context = NULL;
	const u32 stream_id = server_test_cut_reach (&client, state, &held, &context);

	server_test_cut_apply (&client, stream_id, form);

	// who completes a request whose stream was cut is told that it is late
	if (context) {
		test_check_true (server_test_client_gone (context));
		test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);
	}

	// the cerver answers others before the handlers that are held go on, and once they ended
	server_test_request_ok (server);

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (
		test_wait_counter (&server_test_handled, handled + held + 1, TEST_WAIT_SECONDS), handled + held + 1, NULL
	);

	if (form == SERVER_TEST_CUT_STREAM_RESET) {
		server_test_cut_next (&client, state == SERVER_TEST_CUT_PARKED);

		http2_client_close (&client);
	}

}

static unsigned int server_test_cut_rounds (void) {

	const char *level = getenv (SERVER_TEST_CUT_LEVEL_VARIABLE);

	return (level && !strcmp (level, SERVER_TEST_CUT_LEVEL_FULL)) ? SERVER_TEST_CUT_ROUNDS : 1;

}

// a stream that is cut in each of its states: its cerver goes on with the others, and nothing is left when it is
// drained. A head whose last frame did not arrive only takes the frames that end it, so its stream is not reset
static void test_server_cuts (void) {

	const size_t threads = server_test_event_threads_alive ();
	const unsigned int rounds = server_test_cut_rounds ();

	ServerTest *server = server_test_start (NULL);

	for (unsigned int round = 0; round < rounds; round++) {
		for (unsigned int state = 0; state < SERVER_TEST_CUT_STATES; state++) {
			for (unsigned int form = 0; form < SERVER_TEST_CUT_FORMS; form++) {
				if ((state != SERVER_TEST_CUT_HEAD) || (form != SERVER_TEST_CUT_STREAM_RESET)) {
					server_test_cut (server, (ServerTestCutState) state, (ServerTestCutForm) form);
				}
			}
		}
	}

	server_test_stop (server);

	server_test_event_threads_expect (threads);

}

static void test_server_close_deferred (void) {

	server_test_close_deferred_path ("/http2/deferred");
	server_test_close_deferred_path ("/http2/deferred/pool");

}

// the time of a frame whose stream ends while it comes counts from that end, also with another stream that stays
// open and that receives no body
static void test_server_data_orphan (void) {

	const unsigned int timeout = test_milliseconds (SERVER_TEST_BLOCK_TIMEOUT);
	server_test_headers_timeout = timeout;
	server_test_idle_timeout = timeout;
	server_test_request_timeout = test_milliseconds (SERVER_TEST_FRAME_REQUEST_TIMEOUT);

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	CerverHttpContext *context = server_test_deferred_request (&client, 1, "/http2/deferred");

	const double start = test_wait_now ();

	http2_client_request (&client, SERVER_TEST_FRAME_STREAM, "POST", "/http2/echo", NULL, 0, false);

	u8 bytes[HTTP2_FRAME_HEADER_SIZE + SERVER_TEST_BLOCK_FRAGMENT] = { 0 };
	const Http2Frame frame = { SERVER_TEST_BLOCK_FRAGMENT, HTTP2_FRAME_TYPE_DATA, 0, SERVER_TEST_FRAME_STREAM };
	http2_frame_header_write (bytes, &frame);
	http2_client_send_raw (&client, bytes, HTTP2_FRAME_HEADER_SIZE + 1);

	server_test_expect_late (&client);

	// the time of the body, and then the one of the frame
	test_check_true ((test_wait_now () - start) >= ((2.0 * timeout) / SERVER_TEST_MILLISECONDS));

	(void) cerver_http_context_complete (context);

	http2_client_close (&client);

	server_test_stop (server);

}

// a deferred response that nobody completes before the timeout of its request, with its head and a piece of its
// body already sent: it can not be answered with a status, so its stream is cancelled, and that is not an error
// of the cerver. Its connection goes on, and who completes it later is told that it is late
static void server_test_expired_deferred_path (const char *path) {

	server_test_request_timeout = test_milliseconds (SERVER_TEST_DEFERRED_TIMEOUT);

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	CerverHttpContext *context = server_test_deferred_request (&client, 1, path);

	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));

	// what was written arrived before the end of the stream
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	test_check_true (response.body_size == (sizeof (server_test_piece) - 1));
	test_check_true (!memcmp (response.body, server_test_piece, response.body_size));

	test_check_true (response.reset);
	test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_CANCEL, NULL);

	http2_client_response_end (&response);

	test_check_true (server_test_client_gone (context));
	test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);

	// no other frame follows the reset, also once its request ended
	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	http2_client_get (&client, 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_expired_deferred (void) {

	server_test_expired_deferred_path ("/http2/deferred/pieces");
	server_test_expired_deferred_path ("/http2/deferred/pieces/pool");

}

static void *server_test_teardown_thread (void *server_ptr) {

	ServerTest *server = (ServerTest *) server_ptr;

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	return NULL;

}

// reads frames until a stream is answered with a head and ends, the frames of its connection are discarded
static bool server_test_stream_answered (Http2TestClient *client, const u32 stream_id, const int timeout) {

	bool answered = false;
	bool ended = false;

	Http2TestFrame frame;
	while (!ended && http2_client_next (client, &frame, timeout)) {
		if (frame.header.stream_id == stream_id) {
			test_check_true (frame.header.type != HTTP2_FRAME_TYPE_RST_STREAM);

			if (frame.header.type == HTTP2_FRAME_TYPE_HEADERS) answered = true;

			ended = (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM) != 0;
		}

		http2_client_frame_delete (&frame);
	}

	return answered && ended;

}

// a cerver that stops with a request of the pool that does not end and a stream whose response is deferred and
// that nobody completes: the first pass of its drain gives the deferred request up, answers its stream and
// fails, because of the pool. The request is completed late, in the grace of the drain, also when its client
// already left: it goes back to its loop and ends there, so the loop ends, the second pass drains the cerver and
// its teardown joins every thread that it started
static void server_test_second_pass_path (const char *path, const bool verdict, const bool leaves) {

	const size_t threads = server_test_event_threads_alive ();

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient held;
	http2_client_connect (&held, server->port);
	server_test_held_request (&held, 1, "/http2/held");

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	CerverHttpContext *context = server_test_deferred_request (&client, 1, path);

	// cerver_start () returns when its cerver is asked to stop: the drain is of its teardown
	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SERVER_TEST_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_teardown_thread, server), 0, NULL);

	const int timeout = (int) ((SERVER_TEST_DRAIN_SHORT + TEST_WAIT_SECONDS) * SERVER_TEST_MILLISECONDS * test_time_scale ());

	test_check_true (server_test_stream_answered (&client, 1, timeout));

	if (leaves) http2_client_close (&client);

	const double when = test_wait_now () + SERVER_TEST_SECOND_PASS_DELAY;
	while (test_wait_now () < when) server_test_pause ();

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	// who completes it is told that it is late
	test_check_unsigned_eq (
		verdict ? cerver_http_context_authentication_complete (context, true) : cerver_http_context_complete (context),
		1, NULL
	);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	if (!leaves) http2_client_close (&client);
	http2_client_close (&held);

	free (server);

	server_test_event_threads_expect (threads);

}

static void test_server_drain_second_pass (void) {

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	server_test_second_pass_path ("/http2/deferred", false, false);
	server_test_second_pass_path ("/http2/deferred/pool", false, false);
	server_test_second_pass_path ("/http2/verdict", true, false);
	server_test_second_pass_path ("/http2/verdict/pool", true, false);

	// with the client of the request gone between the first pass and its completion
	server_test_second_pass_path ("/http2/deferred", false, true);
	server_test_second_pass_path ("/http2/deferred/pool", false, true);
	server_test_second_pass_path ("/http2/verdict", true, true);
	server_test_second_pass_path ("/http2/verdict/pool", true, true);

	// the handlers of the endpoints of the verdicts never ran: only the ones that were held, and the requests
	// that told that each cerver listened
	test_check_unsigned_eq (
		__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST), handled + (2 * SERVER_TEST_SECOND_PASSES), NULL
	);

}

// requests of HTTP/1.1, each one in its own connection, while a test does something else with their cerver
static void *server_test_plain_thread (void *server_ptr) {

	for (unsigned int idx = 0; idx < SERVER_TEST_PLAIN_REQUESTS; idx++) {
		server_test_request_ok ((const ServerTest *) server_ptr);
	}

	return NULL;

}

static void server_test_check_echo (
	Http2TestClient *client, const u32 stream_id, const char *body, const size_t size
);

// bodies larger than the window of their streams: their connection asks to be settled again and again while
// they arrive, to give their windows back. Its loop settles the connections that wait once in each of its
// entries, so the requests of its other connections are answered meanwhile, and it does not sleep with one
// that still waits: every body comes back whole
static void test_server_settle_shared (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	char *large = (char *) malloc (SERVER_TEST_LARGE_SIZE);
	test_check_ptr (large);
	server_test_body_fill (large, SERVER_TEST_LARGE_SIZE);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_plain_thread, server), 0, NULL);

	for (u32 stream_id = 1; stream_id < (2 * SERVER_TEST_SETTLE_BODIES); stream_id += 2) {
		http2_client_request (&client, stream_id, "POST", "/http2/echo", NULL, 0, false);
		http2_client_send_data (&client, stream_id, large, SERVER_TEST_LARGE_SIZE, true);
		server_test_check_echo (&client, stream_id, large, SERVER_TEST_LARGE_SIZE);
	}

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_true (client.n_stream_updates > 0);

	free (large);

	http2_client_close (&client);

	server_test_stop (server);

}

// every connection that the loops of a cerver accepted ended: none of them is still being ended by its backend
static void server_test_wait_ended (const Cerver *cerver) {

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());
	while (
		(event_loop_group_ended (cerver) != event_loop_group_accepted (cerver)) && (test_wait_now () < deadline)
	) {
		server_test_pause ();
	}

}

// a cerver whose responses have a time to leave, and a client that takes as much as the cerver has for it:
// only its socket limits what it gets. It asks for more than its socket and the one of the cerver keep
static ServerTest *server_test_slow_start (Http2TestClient *client, const unsigned int send_timeout) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_concurrent_streams = SERVER_TEST_SLOW_STREAMS;

	server_test_send_timeout = send_timeout;

	ServerTest *server = server_test_start (&settings);

	http2_client_connect (client, server->port);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 value = SERVER_TEST_SLOW_WINDOW;
	http2_client_send_settings (client, &setting, &value, 1);
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_SLOW_WINDOW);

	for (u32 idx = 0; idx < SERVER_TEST_SLOW_STREAMS; idx++) {
		http2_client_request (client, (2 * idx) + 1, "GET", "/http2/large", NULL, 0, true);
	}

	return server;

}

// a client that takes nothing of what its connection has for it: the output of its connection waits for it for
// the time that a response has to leave, and then its connection ends, with all its streams
static void test_server_send_timeout (void) {

	Http2TestClient client;
	ServerTest *server = server_test_slow_start (&client, SERVER_TEST_SLOW_SEND_TIMEOUT);

	// its client reads nothing until the cerver ended it, however long a slow one takes to fill the sockets
	server_test_wait_ended (server->cerver);
	test_check_true (event_loop_group_ended (server->cerver) == event_loop_group_accepted (server->cerver));

	// what its socket kept is read, and nothing follows it
	test_check_true (http2_client_wait_end (&client, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));

	http2_client_close (&client);

	// the cerver goes on
	server_test_request_ok (server);

	server_test_stop (server);

}

// a client that takes its responses slowly, a frame at a time, for longer than the time that a response has to
// leave: what waits in its connection moves, and so does each of its streams, so none of them is cut. Every
// response arrives whole
static void test_server_send_slow (void) {

	const unsigned int send_timeout = SERVER_TEST_SLOW_READ_TIMEOUT * test_time_scale ();

	Http2TestClient client;
	ServerTest *server = server_test_slow_start (&client, send_timeout);

	const int buffer = SERVER_TEST_SLOW_READ_BUFFER;
	test_check_int_eq (setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (buffer)), 0, NULL);

	const double started = test_wait_now ();

	size_t received = 0;
	unsigned int ended = 0;
	unsigned int resets = 0;

	Http2TestFrame frame;
	while (
		(ended < SERVER_TEST_SLOW_STREAMS) && !resets
		&& http2_client_next (&client, &frame, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS)
	) {
		if (frame.header.type == HTTP2_FRAME_TYPE_RST_STREAM) resets += 1;

		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
			received += frame.header.length;

			if (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM) ended += 1;

			server_test_pause_for ((long) SERVER_TEST_SLOW_FRAME_PAUSE * (long) test_time_scale ());
		}

		http2_client_frame_delete (&frame);
	}

	test_check_unsigned_eq (resets, 0, NULL);
	test_check_unsigned_eq (ended, SERVER_TEST_SLOW_STREAMS, NULL);
	test_check_true (received == ((size_t) SERVER_TEST_SLOW_STREAMS * SERVER_TEST_LARGE_SIZE));

	// it took longer than the time that a response has to leave
	test_check_true ((test_wait_now () - started) > ((double) send_timeout / SERVER_TEST_MILLISECONDS));

	http2_client_close (&client);

	server_test_stop (server);

}

// the frames of the window that two responses share, and the most frames that they arrive in: the ones of a file end
// where its pieces do
#define SERVER_ORDER_FRAMES					8
#define SERVER_ORDER_WINDOW					(SERVER_ORDER_FRAMES * HTTP2_FRAME_DEFAULT_MAX_SIZE)
#define SERVER_ORDER_MAX_FRAMES				(SERVER_ORDER_FRAMES * 3)

// the window of the streams: only the one of the connection holds them
#define SERVER_ORDER_STREAM_WINDOW			(1 << 20)

#define SERVER_ORDER_STREAMS				2

// the ids of the two streams of a check
#define SERVER_ORDER_FIRST					1
#define SERVER_ORDER_SECOND					3

// the priorities of streams that are not open yet that a client sends, more than the ones that are remembered
#define SERVER_ORDER_UPDATES				(HTTP2_CONNECTION_UPDATES + 1)

// two large responses that share a connection, and which one gets its window
typedef struct ServerOrder {

	const char *name;

	// the path and the priority header of the requests, NULL without it
	const char *paths[SERVER_ORDER_STREAMS];
	const char *priorities[SERVER_ORDER_STREAMS];

	// a PRIORITY_UPDATE of a stream before the requests, and one while both responses wait
	u32 updated;
	const char *early;
	const char *late;

	// the stream that gets every frame, 0 when they take turns
	u32 expected;

} ServerOrder;

// each order whose winner is one stream is also checked the other way: the same stream never wins both
static const ServerOrder server_orders[] = {
	{ "urgency", { "/http2/large", "/http2/large" }, { "u=5", "u=1" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "urgency, the other way", { "/http2/large", "/http2/large" }, { "u=1", "u=5" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "urgency of a file", { "/http2/large", "/http2/file" }, { "u=5", "u=1" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "urgency of a file, the other way", { "/http2/file", "/http2/large" }, { "u=1", "u=5" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "serial files", { "/http2/file", "/http2/file" }, { "u=3", "u=3" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "urgency of incremental ones", { "/http2/large", "/http2/large" }, { "u=5, i", "u=1, i" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "urgency of incremental ones, the other way", { "/http2/large", "/http2/large" }, { "u=1, i", "u=5, i" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "early update", { "/http2/large", "/http2/large" }, { NULL, NULL }, SERVER_ORDER_SECOND, "u=0", NULL, SERVER_ORDER_SECOND },
	{ "early update, the other way", { "/http2/large", "/http2/large" }, { NULL, NULL }, SERVER_ORDER_FIRST, "u=0", NULL, SERVER_ORDER_FIRST },
	{ "early update over the header", { "/http2/large", "/http2/large" }, { "u=2", "u=7" }, SERVER_ORDER_SECOND, "u=0", NULL, SERVER_ORDER_SECOND },
	{ "early update over the header, the other way", { "/http2/large", "/http2/large" }, { "u=7", "u=2" }, SERVER_ORDER_FIRST, "u=0", NULL, SERVER_ORDER_FIRST },
	{ "late update", { "/http2/large", "/http2/large" }, { "u=1", "u=5" }, SERVER_ORDER_SECOND, NULL, "u=0", SERVER_ORDER_SECOND },
	{ "late update, the other way", { "/http2/large", "/http2/large" }, { "u=5", "u=1" }, SERVER_ORDER_FIRST, NULL, "u=0", SERVER_ORDER_FIRST },
	{ "late update of a file", { "/http2/file", "/http2/file" }, { "u=1", "u=5" }, SERVER_ORDER_SECOND, NULL, "u=0", SERVER_ORDER_SECOND },
	{ "late update of a file, the other way", { "/http2/file", "/http2/file" }, { "u=5", "u=1" }, SERVER_ORDER_FIRST, NULL, "u=0", SERVER_ORDER_FIRST },
	{ "route over the client", { "/http2/large", "/order/urgent" }, { "u=2", "u=7" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "route over the client, the other way", { "/order/urgent", "/http2/large" }, { "u=7", "u=2" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "response over the route", { "/order/late", "/http2/large" }, { "u=0", "u=5" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "response over the route, the other way", { "/http2/large", "/order/late" }, { "u=5", "u=0" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "incremental route", { "/order/shared", "/order/shared" }, { "u=3", "u=3" }, 0, NULL, NULL, 0 },
	{ "response without an urgency", { "/member/turns", "/http2/large" }, { "u=5", "u=1" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "response without an urgency, the other way", { "/http2/large", "/member/turns" }, { "u=1", "u=5" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "incremental response", { "/member/turns", "/member/turns" }, { "u=3", "u=3" }, 0, NULL, NULL, 0 },
	{ "response with only an urgency", { "/member/least", "/member/least" }, { "i", "i" }, 0, NULL, NULL, 0 },
	{ "serial", { "/http2/large", "/http2/large" }, { "u=3", "u=3" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "one signal", { "/http2/large", "/http2/large" }, { NULL, "u=3" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "incremental", { "/http2/large", "/http2/large" }, { "i", "i" }, 0, NULL, NULL, 0 },
	{ "without a signal", { "/http2/large", "/http2/large" }, { NULL, NULL }, 0, NULL, NULL, 0 },
	{ "update that is not valid", { "/http2/large", "/http2/large" }, { NULL, NULL }, SERVER_ORDER_SECOND, "u=0,,", NULL, 0 },
	{ "late update to incremental", { "/http2/large", "/http2/large" }, { "i", "u=3" }, SERVER_ORDER_SECOND, NULL, "i", 0 }
};

#define SERVER_ORDER_COUNT					(sizeof (server_orders) / sizeof (server_orders[0]))

static void server_order_request (
	Http2TestClient *client, const u32 stream_id, const char *path, const char *priority
) {

	const Http2TestField field = { HTTP2_PRIORITY_HEADER, priority };
	http2_client_request (client, stream_id, "GET", path, &field, priority ? 1 : 0, true);

}

static void server_order_update (Http2TestClient *client, const u32 stream_id, const char *priority) {

	u8 payload[HTTP2_FRAME_WORD_SIZE + HTTP2_PRIORITY_VALUE_SIZE];
	const size_t length = strlen (priority);

	http2_frame_word_write (payload, stream_id);
	(void) memcpy (payload + HTTP2_FRAME_WORD_SIZE, priority, length);

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PRIORITY_UPDATE, 0, 0, payload, HTTP2_FRAME_WORD_SIZE + length);

}

// opens the window of the connection for some frames, and checks the stream of each one
static void server_order_check_frames (Http2TestClient *client, const ServerOrder *order) {

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_ORDER_WINDOW);

	u32 streams[SERVER_ORDER_MAX_FRAMES] = { 0 };

	bool right = true;
	size_t received = 0;
	unsigned int count = 0;
	while ((received < SERVER_ORDER_WINDOW) && (count < SERVER_ORDER_MAX_FRAMES)) {
		Http2TestFrame frame;
		http2_client_expect (client, &frame);
		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);

		received += frame.header.length;
		streams[count] = frame.header.stream_id;
		http2_client_frame_delete (&frame);

		if (order->expected) right = right && (streams[count] == order->expected);
		else right = right && (!count || (streams[count] != streams[count - 1]));

		count += 1;
	}

	test_check_unsigned_eq (received, SERVER_ORDER_WINDOW, NULL);

	if (!right) {
		(void) fprintf (stderr, "the order of \"%s\" is", order->name);
		for (unsigned int index = 0; index < count; index++) (void) fprintf (stderr, " %u", streams[index]);
		(void) fprintf (stderr, "\n");
	}

	test_check (right, "the DATA frames are not in the order of their priorities");

}

static void server_order_check (const u16 port, const ServerOrder *order) {

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 window = SERVER_ORDER_STREAM_WINDOW;

	Http2TestClient client;
	http2_client_open (&client, port);
	http2_client_start (&client, &setting, &window, 1);
	client.auto_window = false;

	if (order->early) server_order_update (&client, order->updated, order->early);

	Http2TestResponse responses[SERVER_ORDER_STREAMS];
	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) {
		http2_client_response_init (&responses[index], (2 * index) + 1);
		server_order_request (&client, (2 * index) + 1, order->paths[index], order->priorities[index]);
	}

	// both responses wait for the window of the connection
	test_check_false (http2_client_collect (&client, responses, SERVER_ORDER_STREAMS, HTTP2_TEST_CLIENT_QUIET));
	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) {
		test_check_unsigned_eq (responses[index].status, SERVER_TEST_STATUS_OK, NULL);
	}
	test_check_unsigned_eq (responses[0].body_size + responses[1].body_size, HTTP2_WINDOW_DEFAULT_SIZE, NULL);

	if (order->late) {
		server_order_update (&client, order->updated, order->late);
		server_test_check_ping (&client);
	}

	server_order_check_frames (&client, order);

	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) http2_client_response_end (&responses[index]);
	http2_client_close (&client);

}

// the DATA of the responses of a connection leaves in the order of their priorities (RFC 9218 section 10)
static void test_server_order (void) {

	server_test_file_create (SERVER_TEST_LARGE_SIZE);

	ServerTest *server = server_test_start (NULL);

	for (size_t index = 0; index < SERVER_ORDER_COUNT; index++) server_order_check (server->port, &server_orders[index]);

	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// the priority of a response is also a header of it, that a proxy can use
static void test_server_order_header (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Http2TestResponse response;
	http2_client_get (&client, 1, "/order/late", &response);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	test_check_str_eq (http2_client_response_field (&response, HTTP2_PRIORITY_HEADER), "u=7, i=?0", NULL);
	http2_client_response_end (&response);

	// the one of an endpoint is only of the cerver
	http2_client_get (&client, 3, "/order/urgent", &response);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	test_check_null_ptr (http2_client_response_field (&response, HTTP2_PRIORITY_HEADER));
	http2_client_response_end (&response);

	http2_client_close (&client);

	server_test_stop (server);

}

// a response that waits for the window of its own stream does not hold the ones that are less urgent
static void test_server_order_closed_stream (void) {

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 closed = 0;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, &setting, &closed, 1);

	server_order_request (&client, SERVER_ORDER_FIRST, "/http2/ok", "u=0");
	server_order_request (&client, SERVER_ORDER_SECOND, "/http2/ok", "u=7");

	Http2TestResponse responses[SERVER_ORDER_STREAMS];
	http2_client_response_init (&responses[0], SERVER_ORDER_FIRST);
	http2_client_response_init (&responses[1], SERVER_ORDER_SECOND);
	test_check_false (http2_client_collect (&client, responses, SERVER_ORDER_STREAMS, HTTP2_TEST_CLIENT_QUIET));

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, SERVER_ORDER_SECOND, HTTP2_WINDOW_DEFAULT_SIZE);
	test_check (
		http2_client_collect (&client, &responses[1], 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS),
		"a stream without a window held a less urgent one"
	);
	test_check_false (responses[0].ended);

	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) http2_client_response_end (&responses[index]);
	http2_client_close (&client);

	server_test_stop (server);

}

// the frames of a priority of a stream that cannot be: the ones of a cerver, and the connection
static void server_order_update_rejected (const ServerTest *server, const u32 stream_id) {

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_order_update (&client, stream_id, "u=0");
	server_test_check_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);

	http2_client_close (&client);

}

// a priority of a stream that ended, or that is not valid, changes nothing; too many of them end the connection
static void test_server_order_updates (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_CONTROL_FRAMES;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	server_order_update (&client, 1, "u=0");
	server_order_update (&client, 3, "u=,");
	server_order_update (&client, 3, "");

	http2_client_get (&client, 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	http2_client_close (&client);

	server_order_update_rejected (server, 0);
	server_order_update_rejected (server, 2);

	http2_client_connect (&client, server->port);
	for (unsigned int index = 0; index < (SERVER_TEST_CONTROL_FRAMES * 2); index++) {
		server_order_update (&client, 1, "u=0");
	}
	server_test_check_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);
	http2_client_close (&client);

	server_test_stop (server);

}

// only the last priorities of streams that are not open yet are remembered: the first one was replaced
static void test_server_order_updates_many (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_ORDER_UPDATES * 2;

	ServerTest *server = server_test_start (&settings);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 window = SERVER_ORDER_STREAM_WINDOW;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, &setting, &window, 1);
	client.auto_window = false;

	// the first stream has the most urgent one, but it is forgotten: the second one, that is less urgent, goes first
	server_order_update (&client, SERVER_ORDER_FIRST, "u=0");
	server_order_update (&client, SERVER_ORDER_SECOND, "u=1");
	for (unsigned int index = 2; index < SERVER_ORDER_UPDATES; index++) {
		server_order_update (&client, (2 * index) + 1, "u=7");
	}

	Http2TestResponse responses[SERVER_ORDER_STREAMS];
	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) {
		http2_client_response_init (&responses[index], (2 * index) + 1);
		server_order_request (&client, (2 * index) + 1, "/http2/large", NULL);
	}
	test_check_false (http2_client_collect (&client, responses, SERVER_ORDER_STREAMS, HTTP2_TEST_CLIENT_QUIET));

	const ServerOrder order = {
		"forgotten update", { NULL, NULL }, { NULL, NULL }, 0, NULL, NULL, SERVER_ORDER_SECOND
	};
	server_order_check_frames (&client, &order);

	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) http2_client_response_end (&responses[index]);
	http2_client_close (&client);

	server_test_stop (server);

}

// the milliseconds that a response has to leave there, the ones between the frames that its client reads, and the
// times of a response that the thread of another connection waits at most
#define SERVER_ORDER_WAITS_TIMEOUT			1000
#define SERVER_ORDER_WAITS_PAUSE			5
#define SERVER_ORDER_WAITS_TIMES			2.5

// the most urgent response of a connection takes all its turns, and the other ones keep all the threads of a pool:
// they get one more time to be sent, and then the threads are free for another connection
static void test_server_order_threads (void) {

	const unsigned int send_timeout = SERVER_ORDER_WAITS_TIMEOUT * test_time_scale ();
	server_test_send_timeout = send_timeout;

	ServerTest *server = server_test_start (NULL);

	// the relief of the pool ends one of them before that
	cerver_http_set_send_pressure_relief (server->http_cerver, false);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 window = HTTP2_WINDOW_MAX_SIZE;
	const int buffer = SERVER_TEST_FILES_SOCKET_BUFFER;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	test_check_int_eq (setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (buffer)), 0, NULL);
	http2_client_start (&client, &setting, &window, 1);
	http2_client_send_word (
		&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_MAX_SIZE - HTTP2_WINDOW_DEFAULT_SIZE
	);
	client.auto_window = false;

	unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	server_order_request (&client, 1, "/order/endless", NULL);
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled + 1, TEST_WAIT_SECONDS), handled + 1, NULL);

	for (unsigned int index = 1; index <= SERVER_TEST_THREADS; index++) {
		server_order_request (&client, (2 * index) + 1, "/member/waits", "u=7");
	}

	handled += SERVER_TEST_THREADS + 1;
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	const double started = test_wait_now ();

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	http2_client_request (&other, 1, "GET", "/http2/pool", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	const double limit = (double) (SERVER_ORDER_WAITS_TIMES * send_timeout) / SERVER_TEST_MILLISECONDS;
	while (!response.ended && ((test_wait_now () - started) < limit)) {
		Http2TestFrame frame;
		if (http2_client_next (&client, &frame, SERVER_ORDER_WAITS_PAUSE)) http2_client_frame_delete (&frame);

		(void) http2_client_collect (&other, &response, 1, SERVER_ORDER_WAITS_PAUSE * (int) test_time_scale ());
	}

	const double waited = test_wait_now () - started;

	server_test_check_ok (&response);
	http2_client_response_end (&response);

	// close to two times: they waited for their turn, and their client was reading
	test_check_true (waited > ((1.5 * (double) send_timeout) / SERVER_TEST_MILLISECONDS));

	test_check_unsigned_eq (
		cerver_http_get_send_pressure_cuts (server->http_cerver), 0, "a stream of a client that reads ended"
	);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_timeout_streams >= 1);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&other);
	http2_client_close (&client);

	server_test_stop (server);

}

// the secs that the client of a pressure test reads before it stops, and the ones that it stops for
#define SERVER_PRESSURE_READS				1
#define SERVER_PRESSURE_STOPS				2
// the milliseconds that its responses have, far more than the test
#define SERVER_PRESSURE_TIMEOUT				(1 << 20)

// a client keeps all the threads of a pool with its streams, that it does not read yet, and a request waits for one
static ServerTest *server_pressure_start_with (
	Http2TestClient *client, Http2TestClient *other,
	const char *pool_name, const unsigned int threads, const char *waits, const char *asked
) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;

	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	const HttpPool *pool = cerver_http_pool_get_with_name (server->http_cerver, pool_name);
	test_check_ptr (pool);
	Thpool *thpool = pool->thpool ? pool->thpool : server->cerver->thpool;

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 window = HTTP2_WINDOW_MAX_SIZE;
	const int buffer = SERVER_TEST_FILES_SOCKET_BUFFER;

	http2_client_open (client, server->port);
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (buffer)), 0, NULL);
	http2_client_start (client, &setting, &window, 1);
	http2_client_send_word (
		client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_MAX_SIZE - HTTP2_WINDOW_DEFAULT_SIZE
	);
	client->auto_window = false;

	// the first one is all that the responses of a connection keep in memory: the threads of the next ones wait
	unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + 1;
	server_order_request (client, 1, "/order/endless", NULL);
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	handled += threads;
	for (unsigned int index = 1; index <= threads; index++) {
		server_order_request (client, (2 * index) + 1, waits, "u=7");
	}
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	http2_client_connect (other, server->port);
	http2_client_request (other, 1, "GET", asked, NULL, 0, true);

	const double end = test_wait_now () + (TEST_WAIT_SECONDS * test_time_scale ());
	while (!thpool_get_queued (thpool)) {
		test_check (test_wait_now () < end, "the request does not wait for a thread");
		(void) usleep (SERVER_ORDER_WAITS_PAUSE * 1000);
	}

	return server;

}

static ServerTest *server_pressure_start (Http2TestClient *client, Http2TestClient *other) {

	return server_pressure_start_with (
		client, other, HTTP_POOL_DEFAULT_NAME, SERVER_TEST_THREADS, "/member/waits", "/http2/pool"
	);

}

static void server_pressure_silent (ServerTest *server, Http2TestClient *client, Http2TestClient *other) {

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (other, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (server->http_cerver), 1, NULL);

	http2_client_close (other);
	http2_client_close (client);
	server_test_stop (server);

}

// one of the streams of a client that does not read ends for the request that waits, and only one
static void test_server_pressure_silent (void) {

	Http2TestClient client;
	Http2TestClient other;
	ServerTest *server = server_pressure_start (&client, &other);

	server_pressure_silent (server, &client, &other);

}

// the same in the pool that the endpoint chose: the threads of the default one are free, and are not the ones it needs
static void test_server_pressure_pool (void) {

	Http2TestClient client;
	Http2TestClient other;
	ServerTest *server = server_pressure_start_with (
		&client, &other, server_test_narrow_name, 1, "/member/narrow", "/member/narrow/ok"
	);

	server_pressure_silent (server, &client, &other);

}

static void server_pressure_read (Http2TestClient *client) {

	const double end = test_wait_now () + SERVER_PRESSURE_READS;
	while (test_wait_now () < end) {
		Http2TestFrame frame;
		if (http2_client_next (client, &frame, SERVER_ORDER_WAITS_PAUSE)) http2_client_frame_delete (&frame);
		(void) usleep (SERVER_ORDER_WAITS_PAUSE * 1000);
	}

}

// a client that reads and stops for a moment keeps all its streams, however long the request waits
static void test_server_pressure_healthy (void) {

	Http2TestClient client;
	Http2TestClient other;
	ServerTest *server = server_pressure_start (&client, &other);

	server_pressure_read (&client);
	(void) sleep (SERVER_PRESSURE_STOPS);
	server_pressure_read (&client);

	test_check_unsigned_eq (
		cerver_http_get_send_pressure_cuts (server->http_cerver), 0, "a stream of a client that reads ended"
	);

	http2_client_close (&other);
	http2_client_close (&client);
	server_test_stop (server);

}

// the bytes per second of a client that takes less than the least, and of one that takes more
#define SERVER_DRIP_SLOW					3072
#define SERVER_DRIP_ENOUGH					32768
// the secs in which a response ends, the ones in which none does, and the ones before the request, without slow clients
// and with them
#define SERVER_DRIP_SECONDS					10
#define SERVER_DRIP_HEALTHY					6
#define SERVER_DRIP_BEFORE					1
#define SERVER_DRIP_WATCHED					4.03
// between the starts of two clients, in ms: their threads look each 250, that is the same in a slow run, so this one is
// not scaled either: with four times as much they would look at the same time
#define SERVER_DRIP_APART					62
#define SERVER_DRIP_PACE					250
// the milliseconds in which each one reads what came
#define SERVER_DRIP_TAKE					5

// each thread of the pool waits for a client that opens its windows a little, again and again, each one at its turn: what
// is counted changes each time that they close. The last ones take less than the least that is asked: one of them ends
// for the request that waits, and never the ones of the others. With none of them, no response ends. A client opens the
// window of its stream and the one of its connection, or only the last one
static void server_pressure_drip (const unsigned int n_slow, const unsigned int every, const bool connection_only) {

	const unsigned int n_healthy = SERVER_TEST_THREADS - n_slow;

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	// its connection is there before the threads are taken
	Http2TestClient other;
	http2_client_connect (&other, server->port);
	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 window = 1 << 24;

	// each thread looks at its response at a time of its own, and the ones of the slow clients after the other ones: the
	// one that looks is not the one whose client takes the least
	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);
	double start = 0;

	Http2TestClient clients[SERVER_TEST_THREADS];
	Http2TestResponse taken[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], &setting, &window, connection_only ? 1 : 0);
		clients[index].auto_window = false;

		http2_client_request (&clients[index], 1, "GET", "/member/stream", NULL, 0, true);
		http2_client_response_init (&taken[index], 1);

		const unsigned int expected = handled + index + 1;
		test_check_unsigned_eq (test_wait_counter (&server_test_handled, expected, TEST_WAIT_SECONDS), expected, NULL);

		start = test_wait_now ();
		server_order_sleep (SERVER_DRIP_APART);
	}

	// the slow ones were watched for long enough when the request comes, that is after the last look of all of them
	const double asks = start + (n_slow ? SERVER_DRIP_WATCHED : SERVER_DRIP_BEFORE);
	const double end = asks + (n_slow ? (SERVER_DRIP_SECONDS * test_time_scale ()) : SERVER_DRIP_HEALTHY);

	double opened[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) opened[index] = test_wait_now ();

	bool asked = false;
	bool answered = false;
	for (unsigned int turn = 0; !answered && (test_wait_now () < end); turn++) {
		const unsigned int index = turn % SERVER_TEST_THREADS;
		const double now = test_wait_now ();
		const u32 bytes = (u32) ((now - opened[index]) * ((index >= n_healthy) ? SERVER_DRIP_SLOW : SERVER_DRIP_ENOUGH));

		if (!taken[index].reset && bytes) {
			opened[index] = now;

			http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, bytes);
			if (!connection_only) http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, bytes);

			(void) http2_client_collect (&clients[index], &taken[index], 1, SERVER_DRIP_TAKE);
		}

		if (!asked && (test_wait_now () >= asks)) {
			test_check_unsigned_eq (
				cerver_http_get_send_pressure_cuts (server->http_cerver), 0, "a response ended without a request that waits"
			);

			http2_client_request (&other, 1, "GET", "/http2/pool", NULL, 0, true);
			asked = true;
		}

		answered = http2_client_collect (&other, &response, 1, (int) (every / SERVER_TEST_THREADS) - SERVER_DRIP_TAKE);
	}

	// nobody opens a window from here, and the request can still wait: no client is judged for that
	cerver_http_set_send_pressure_relief (server->http_cerver, false);

	const u64 cuts = cerver_http_get_send_pressure_cuts (server->http_cerver);
	if (n_slow) {
		test_check (answered, "a request waited for the clients that open their windows a little at a time");
		server_test_check_ok (&response);
		test_check_unsigned_eq (cuts, 1, NULL);
	}

	else {
		test_check_false (answered);
		test_check_unsigned_eq (cuts, 0, "a client that takes more than the least lost its response");
	}

	for (unsigned int index = 0; index < n_healthy; index++) {
		(void) http2_client_collect (&clients[index], &taken[index], 1, HTTP2_TEST_CLIENT_QUIET);
		test_check_false (taken[index].reset);
	}

	http2_client_response_end (&response);
	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_response_end (&taken[index]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

static void test_server_pressure_drip (void) {

	server_pressure_drip (SERVER_TEST_THREADS, SERVER_DRIP_PACE, false);

}

// faster and slower than the looks at a response, and than what makes two of them follow each other
static void test_server_pressure_drip_paces (void) {

	static const unsigned int paces[] = { 40, 600, 900 };

	for (size_t index = 0; index < (sizeof (paces) / sizeof (paces[0])); index++) {
		server_pressure_drip (SERVER_TEST_THREADS, paces[index], false);
	}

}

static void test_server_pressure_drip_connection (void) {

	server_pressure_drip (SERVER_TEST_THREADS, SERVER_DRIP_PACE, true);

}

static void test_server_pressure_drip_enough (void) {

	server_pressure_drip (0, SERVER_DRIP_PACE, false);
	server_pressure_drip (0, SERVER_DRIP_PACE, true);

}

// only the slow one of a pool of clients that read
static void test_server_pressure_drip_one (void) {

	server_pressure_drip (1, SERVER_DRIP_PACE, false);

}

// the least that the clients of the next test have to take, that take twice as much, and the secs that it goes on
#define SERVER_PAUSE_MIN_RATE				(1 << 20)
#define SERVER_PAUSE_PACE					40
#define SERVER_PAUSE_SECONDS				14

// the clients take all that they have at once, and then nothing for as long as their handlers do not write: that time is
// not theirs, and no response ends for the request that waits when they write more
static void test_server_pressure_pause (void) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);
	cerver_http_set_send_pressure_min_rate (server->http_cerver, SERVER_PAUSE_MIN_RATE);

	Http2TestClient other;
	http2_client_connect (&other, server->port);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + SERVER_TEST_THREADS;

	Http2TestClient clients[SERVER_TEST_THREADS];
	Http2TestResponse taken[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_connect (&clients[index], server->port);
		clients[index].auto_window = false;
		http2_client_request (&clients[index], 1, "GET", "/member/pause", NULL, 0, true);
		http2_client_response_init (&taken[index], 1);
	}

	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	// it waits for a thread until the end
	http2_client_request (&other, 1, "GET", "/http2/pool", NULL, 0, true);
	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	const u32 bytes = (SERVER_PAUSE_MIN_RATE / SERVER_TEST_MILLISECONDS) * 2 * SERVER_PAUSE_PACE;
	size_t given[SERVER_TEST_THREADS] = { 0 };
	const double end = test_wait_now () + SERVER_PAUSE_SECONDS;
	double next = test_wait_now ();
	while (next < end) {
		next += (double) SERVER_PAUSE_PACE / SERVER_TEST_MILLISECONDS;

		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			// what a pause does not take is not kept for later
			const u32 opens = (u32) (taken[index].body_size + bytes - given[index]);
			if (opens) {
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, opens);
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, opens);
				given[index] += opens;
			}

			(void) http2_client_collect (&clients[index], &taken[index], 1, SERVER_PAUSE_PACE / (2 * SERVER_TEST_THREADS));
			test_check (!taken[index].reset, "a stream ended for the time that its handler took");
		}

		// no faster than that
		const double left = next - test_wait_now ();
		if (left > 0) server_order_sleep ((unsigned int) (left * SERVER_TEST_MILLISECONDS));
	}

	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (server->http_cerver), 0, NULL);
	test_check_false (http2_client_collect (&other, &response, 1, SERVER_PAUSE_PACE));

	http2_client_response_end (&response);
	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_response_end (&taken[index]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

// the secs in which a client that never reads loses its response: what its kernel took by itself does not make it a fast
// one, that would keep its thread for the four seconds of the last two windows
#define SERVER_PRESSURE_BUFFERED			3.7

static void test_server_pressure_buffered (void) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 window = 1 << 24;
	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + SERVER_TEST_THREADS;

	Http2TestClient other;
	http2_client_connect (&other, server->port);

	Http2TestClient clients[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], &setting, &window, 1);
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, window);
		http2_client_request (&clients[index], 1, "GET", "/member/stream", NULL, 0, true);
	}
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	const double start = test_wait_now ();
	http2_client_request (&other, 1, "GET", "/http2/pool", NULL, 0, true);
	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&other, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check (
		(test_wait_now () - start) < (SERVER_PRESSURE_BUFFERED * test_time_scale ()),
		"what the kernel of a client took counts as read"
	);
	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (server->http_cerver), 1, NULL);

	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) http2_client_close (&clients[index]);
	server_test_stop (server);

}

// the bytes of its windows that a healthy client opens again each time that it read them, the milliseconds that it takes
// to read them, 50 KiB per second, the requests that wait, more than twice the threads, and the secs that they do
#define SERVER_WINDOW_READ					32768
#define SERVER_WINDOW_PACE					640
#define SERVER_WINDOW_WAITING				((2 * SERVER_TEST_THREADS) + 1)
#define SERVER_WINDOW_SECONDS				5

// a connection has only a part of a pool for its streams, so each request that waits has its own; they are open before the
// threads are taken
static void server_pressure_wait_open (Http2TestClient *waiting, const ServerTest *server) {

	for (unsigned int index = 0; index < SERVER_WINDOW_WAITING; index++) http2_client_connect (&waiting[index], server->port);

}

static void server_pressure_wait_ask (Http2TestClient *waiting, const ServerTest *server) {

	for (unsigned int index = 0; index < SERVER_WINDOW_WAITING; index++) {
		http2_client_request (&waiting[index], 1, "GET", "/http2/pool", NULL, 0, true);
	}

	const double end = test_wait_now () + (TEST_WAIT_SECONDS * test_time_scale ());
	while (thpool_get_queued (server->cerver->thpool) < (2 * SERVER_TEST_THREADS)) {
		test_check (test_wait_now () < end, "the requests do not wait for a thread");
		(void) usleep (1000);
	}

}

// each thread waits for a client that spent the first window of its stream before that wait, and that opens half of it
// when it read that much: the first time is after the response settled, so nothing is counted then. No response ends,
// however many requests wait
static void test_server_pressure_window (void) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	Http2TestClient waiting[SERVER_WINDOW_WAITING];
	server_pressure_wait_open (waiting, server);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + SERVER_TEST_THREADS;

	Http2TestClient clients[SERVER_TEST_THREADS];
	Http2TestResponse taken[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_connect (&clients[index], server->port);
		clients[index].auto_window = false;
		http2_client_request (&clients[index], 1, "GET", "/member/stream", NULL, 0, true);
		http2_client_response_init (&taken[index], 1);
	}
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	server_pressure_wait_ask (waiting, server);

	const double every = (double) SERVER_WINDOW_PACE / SERVER_TEST_MILLISECONDS;
	double next = test_wait_now () + every;
	const double end = test_wait_now () + SERVER_WINDOW_SECONDS;
	while (next < end) {
		const double left = next - test_wait_now ();
		if (left > 0) server_order_sleep ((unsigned int) (left * SERVER_TEST_MILLISECONDS));
		next += every;

		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			(void) http2_client_collect (&clients[index], &taken[index], 1, SERVER_DRIP_TAKE);

			if (!taken[index].reset) {
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_WINDOW_READ);
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_WINDOW_READ);
			}
		}
	}

	// nobody opens a window from here
	cerver_http_set_send_pressure_relief (server->http_cerver, false);

	test_check_unsigned_eq (
		cerver_http_get_send_pressure_cuts (server->http_cerver), 0, "a client that reads its windows lost its response"
	);

	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		(void) http2_client_collect (&clients[index], &taken[index], 1, HTTP2_TEST_CLIENT_QUIET);
		test_check_false (taken[index].reset);
		test_check (taken[index].body_size > HTTP2_WINDOW_DEFAULT_SIZE, "a client did not read what it opened");

		http2_client_response_end (&taken[index]);
		http2_client_close (&clients[index]);
	}

	for (unsigned int index = 0; index < SERVER_WINDOW_WAITING; index++) http2_client_close (&waiting[index]);
	server_test_stop (server);

}

// the milliseconds after their first wait in which no response ends
#define SERVER_LATE_WATCHED					1500

// the first wait of each thread comes when its client had no room for a while, as its handler took a moment to write
// more: the clients are watched for two seconds all the same, and one of the responses ends after them
static void test_server_pressure_late (void) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	Http2TestClient waiting[SERVER_WINDOW_WAITING];
	server_pressure_wait_open (waiting, server);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient clients[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_connect (&clients[index], server->port);
		http2_client_request (&clients[index], 1, "GET", "/member/late", NULL, 0, true);
	}

	// each handler counts twice, the second time when it goes on
	const unsigned int started = handled + SERVER_TEST_THREADS;
	test_check (test_wait_counter (&server_test_handled, started, TEST_WAIT_SECONDS) >= started, NULL);
	server_pressure_wait_ask (waiting, server);

	const unsigned int first = started + 1;
	test_check (test_wait_counter (&server_test_handled, first, TEST_WAIT_SECONDS) >= first, NULL);
	server_order_sleep (SERVER_LATE_WATCHED);
	test_check_unsigned_eq (
		cerver_http_get_send_pressure_cuts (server->http_cerver), 0, "a response ended before its client was watched"
	);

	const double end = test_wait_now () + (SERVER_DRIP_SECONDS * test_time_scale ());
	while (!cerver_http_get_send_pressure_cuts (server->http_cerver)) {
		test_check (test_wait_now () < end, "no response ended for the requests that wait");
		(void) usleep (1000);
	}

	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) http2_client_close (&clients[index]);
	for (unsigned int index = 0; index < SERVER_WINDOW_WAITING; index++) http2_client_close (&waiting[index]);
	server_test_stop (server);

}

// a client that reads one stream fast and never opens the windows of the other ones: they keep all the threads of a pool,
// and what it takes of its connection does not speak for them
static void test_server_pressure_own (void) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + SERVER_TEST_THREADS;

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = false;
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 1 << 30);

	Http2TestResponse taken[SERVER_TEST_THREADS + 1];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_request (&client, (2 * index) + 1, "GET", "/member/stream", NULL, 0, true);
		http2_client_response_init (&taken[index], (2 * index) + 1);
	}
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	const u32 fast = (2 * SERVER_TEST_THREADS) + 1;
	http2_client_request (&client, fast, "GET", "/order/endless", NULL, 0, true);
	http2_client_response_init (&taken[SERVER_TEST_THREADS], fast);

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	http2_client_request (&other, 1, "GET", "/http2/pool", NULL, 0, true);
	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	bool answered = false;
	const double end = test_wait_now () + (SERVER_DRIP_SECONDS * test_time_scale ());
	while (!answered && (test_wait_now () < end)) {
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, fast, SERVER_DRIP_ENOUGH / 4);
		(void) http2_client_collect (&client, taken, SERVER_TEST_THREADS + 1, SERVER_PAUSE_PACE);

		answered = http2_client_collect (&other, &response, 1, SERVER_PAUSE_PACE);
	}

	test_check (answered, "a stream that its client reads spoke for the ones that it does not");
	server_test_check_ok (&response);
	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (server->http_cerver), 1, NULL);

	http2_client_response_end (&response);
	for (unsigned int index = 0; index <= SERVER_TEST_THREADS; index++) http2_client_response_end (&taken[index]);
	http2_client_close (&other);
	http2_client_close (&client);
	server_test_stop (server);

}

// the connections with two responses each one, that keep all the threads; the window of each response, that pays for six
// seconds; the buffer of the clients; the milliseconds between the steps, and after the first response took its window; and
// the ones in which none ends: less than what the window pays for, and less than twice that, as two of them share the cost
#define SERVER_PAID_CLIENTS					(SERVER_TEST_THREADS / 2)
#define SERVER_PAID_WINDOW					(6 << 16)
#define SERVER_PAID_BUFFER					(1 << 16)
#define SERVER_PAID_STEP					200
#define SERVER_PAID_APART					1000
#define SERVER_PAID_WATCHED					4500
#define SERVER_PAID_SHARED					8000
#define SERVER_PAID_SECONDS					30

// reads the frames of a client until one of its streams took some bytes
static void server_paid_until (Http2TestClient *client, const u32 stream_id, const size_t bytes) {

	size_t taken = 0;

	Http2TestFrame frame;
	while ((taken < bytes) && http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if ((frame.header.type == HTTP2_FRAME_TYPE_DATA) && (frame.header.stream_id == stream_id)) {
			taken += frame.header.length;
		}

		http2_client_frame_delete (&frame);
	}

	test_check_unsigned_eq (taken, bytes, NULL);

}

static void server_paid_open (Http2TestClient *client, const ServerTest *server) {

	static const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	static const u32 window = SERVER_PAID_WINDOW;

	http2_client_open (client, server->port);

	const int size = SERVER_PAID_BUFFER;
	(void) setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	http2_client_start (client, &setting, &window, 1);
	client->auto_window = false;
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 1 << 30);

}

// a cerver without the relief keeps nothing of its streams for it, and they have it from when it is turned on
static void test_server_pressure_places (void) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, false);
	__atomic_store_n (&server_places_stream, NULL, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	server_paid_open (&client, server);
	http2_client_request (&client, 1, "GET", "/member/places", NULL, 0, true);
	server_paid_until (&client, 1, SERVER_PAID_WINDOW);

	const HttpConnection *stream = __atomic_load_n (&server_places_stream, __ATOMIC_SEQ_CST);
	test_check_ptr (stream);
	test_check_null_ptr (__atomic_load_n (&stream->output_places, __ATOMIC_ACQUIRE));

	cerver_http_set_send_pressure_relief (server->http_cerver, true);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_PAID_WINDOW);
	server_paid_until (&client, 1, SERVER_PAID_WINDOW);
	test_check_ptr (__atomic_load_n (&stream->output_places, __ATOMIC_ACQUIRE));

	http2_client_close (&client);
	server_test_stop (server);

}

// a response whose client took all its window, while another one of its connection fills the socket behind it, or also
// between its bytes: what waits there of the other one is not of the first one, that has the time of what it took
static void server_pressure_paid_others (const bool between) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + SERVER_TEST_THREADS;

	// each step has the time to leave: the bytes are in this machine in the order of the steps
	Http2TestClient clients[SERVER_PAID_CLIENTS];
	for (unsigned int step = 0; step < 4; step++) {
		for (unsigned int index = 0; index < SERVER_PAID_CLIENTS; index++) {
			Http2TestClient *client = &clients[index];

			if (!step) {
				server_paid_open (client, server);
				http2_client_request (client, 1, "GET", "/member/stream", NULL, 0, true);
			}

			else if (step == 1) http2_client_request (client, 3, "GET", "/member/stream", NULL, 0, true);

			else if (step == 2) {
				if (between) http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_PAID_WINDOW);
			}

			else http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, 1 << 28);
		}

		server_order_sleep (SERVER_PAID_STEP);
	}

	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	// the clients take the first window and nothing after it
	for (unsigned int index = 0; index < SERVER_PAID_CLIENTS; index++) {
		server_paid_until (&clients[index], 1, SERVER_PAID_WINDOW);
	}

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	http2_client_request (&other, 1, "GET", "/http2/pool", NULL, 0, true);

	server_order_sleep (SERVER_PAID_WATCHED);
	test_check_unsigned_eq (
		cerver_http_get_send_pressure_cuts (server->http_cerver), 0, "what waits of another response was taken from a client"
	);

	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_PAID_CLIENTS; index++) http2_client_close (&clients[index]);
	server_test_stop (server);

}

static void test_server_pressure_paid_others (void) { server_pressure_paid_others (false); }

static void test_server_pressure_paid_between (void) { server_pressure_paid_others (true); }

// two responses of each connection took all their windows, the second one a second later: they share what their silence
// costs, so each one has twice the time that it would have alone, and after it one of them ends
static void test_server_pressure_paid_shares (void) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	Http2TestClient clients[SERVER_PAID_CLIENTS];
	for (unsigned int index = 0; index < SERVER_PAID_CLIENTS; index++) server_paid_open (&clients[index], server);

	for (u32 stream_id = 1; stream_id <= 3; stream_id += 2) {
		for (unsigned int index = 0; index < SERVER_PAID_CLIENTS; index++) {
			http2_client_request (&clients[index], stream_id, "GET", "/member/stream", NULL, 0, true);
			server_paid_until (&clients[index], stream_id, SERVER_PAID_WINDOW);
		}

		if (stream_id == 1) server_order_sleep (SERVER_PAID_APART);
	}

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	http2_client_request (&other, 1, "GET", "/http2/pool", NULL, 0, true);

	const double start = test_wait_now ();
	server_order_sleep (SERVER_PAID_SHARED);
	test_check_unsigned_eq (
		cerver_http_get_send_pressure_cuts (server->http_cerver), 0, "two responses of a client paid as two clients"
	);

	while (!cerver_http_get_send_pressure_cuts (server->http_cerver)) {
		test_check (
			(test_wait_now () - start) < (SERVER_PAID_SECONDS * test_time_scale ()),
			"a response had more time than what it paid for"
		);
		(void) usleep (1000);
	}

	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_PAID_CLIENTS; index++) http2_client_close (&clients[index]);
	server_test_stop (server);

}

// the round trip that the clients tell, longer than what a response waits for, in microseconds; the secs in which nothing
// is confirmed; and the ones before which no response ends, and in which one does
#define SERVER_FAR_ROUND_TRIP				10000000
#define SERVER_FAR_CONFIRMS					3600.0
#define SERVER_FAR_LEAST					3.5
#define SERVER_FAR_MOST						7.0

// the clients are far away and never open the windows of their streams: one response ends, later than the one of a client
// that is near, and not after all the distance that it tells
static void test_server_pressure_far (void) {

	server_test_send_timeout = SERVER_PRESSURE_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	test_far_start (SERVER_FAR_ROUND_TRIP, true, SERVER_FAR_CONFIRMS);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + SERVER_TEST_THREADS;

	static const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	static const u32 closed = 0;

	Http2TestClient clients[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], &setting, &closed, 1);
		http2_client_request (&clients[index], 1, "GET", "/member/stream", NULL, 0, true);
	}
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	const double start = test_wait_now ();

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	Http2TestResponse response;
	http2_client_get (&other, 1, "/http2/pool", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	const double took = test_wait_now () - start;
	test_check (took >= SERVER_FAR_LEAST, "a client that is far away was judged as one that is near");
	test_check (took < (SERVER_FAR_MOST * test_time_scale ()), "a response waited for all the distance of its client");
	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (server->http_cerver), 1, NULL);

	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) http2_client_close (&clients[index]);

	test_far_end ();
	server_test_stop (server);

}

// the bytes that a client takes in each send timeout, much over the least that is asked, the window of a client that only
// its socket limits, the ms between two of its reads, and the send timeouts that it is watched for
#define SERVER_RENEW_SPEED					(1 << 18)
#define SERVER_RENEW_WINDOW					(1 << 30)
#define SERVER_RENEW_BUFFER					(1 << 16)
#define SERVER_RENEW_PACE					20
#define SERVER_RENEW_TIMES					4.5
#define SERVER_RENEW_PIECE_TIMES			5.5
#define SERVER_RENEW_SLOW					(1 << 12)

// a thread sends a stream to a client that takes it slowly, with the window that it opens or with what it reads of its
// socket: it goes on for several send timeouts with the relief when it takes more than the least
static void server_renew_path (
	const char *path, const unsigned int most, const double times, const bool relief, const bool socket, const size_t speed
) {

	server_test_default_send_timeout = (u32) test_time_scale ();
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, relief);
	if (most) cerver_http_set_send_max_milliseconds (server->http_cerver, most * 1000 * (unsigned int) test_time_scale ());

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + 1;

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 window = socket ? SERVER_RENEW_WINDOW : SERVER_RENEW_BUFFER;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	const int size = SERVER_RENEW_BUFFER;
	if (socket) test_check_int_eq (setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int)), 0, NULL);
	http2_client_start (&client, &setting, &window, 1);
	client.auto_window = false;

	// the window of the connection is never the one that closes
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_RENEW_WINDOW);
	http2_client_request (&client, 1, "GET", path, NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	char *piece = (char *) malloc (SERVER_RENEW_SPEED);
	test_check_ptr (piece);

	const double scale = (double) test_time_scale ();
	const double start = test_wait_now ();

	size_t taken = 0;
	bool works = true;
	while (works && ((test_wait_now () - start) < (times * scale))) {
		server_order_sleep (SERVER_RENEW_PACE);

		const size_t due = (size_t) (((test_wait_now () - start) / scale) * (double) speed) - taken;
		if (due) {
			if (socket) (void) recv (client.fd, piece, (due < SERVER_RENEW_SPEED) ? due : SERVER_RENEW_SPEED, MSG_DONTWAIT);

			else {
				while (recv (client.fd, piece, SERVER_RENEW_SPEED, MSG_DONTWAIT) > 0);
				http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, (u32) due);
			}
		}
		taken += due;

		works = thpool_get_num_threads_working (server->cerver->thpool) > 0;
	}

	test_check_bool_eq (works, relief && (speed == SERVER_RENEW_SPEED), "the response went on");

	free (piece);
	http2_client_close (&client);
	server_test_stop (server);

}

static void server_renew (const bool relief, const bool socket, const size_t speed) {

	server_renew_path ("/member/stream", 0, SERVER_RENEW_TIMES, relief, socket, speed);

}

// one piece takes longer than the most time and the time of the thread that waits for it together, and nobody needs it
static void test_server_renew_piece (void) {

	server_renew_path ("/member/piece", 1, SERVER_RENEW_PIECE_TIMES, true, false, SERVER_RENEW_SPEED);

}

static void test_server_renew (void) { server_renew (true, false, SERVER_RENEW_SPEED); }

static void test_server_renew_off (void) { server_renew (false, false, SERVER_RENEW_SPEED); }

static void test_server_renew_socket (void) { server_renew (true, true, SERVER_RENEW_SPEED); }

static void test_server_renew_socket_off (void) { server_renew (false, true, SERVER_RENEW_SPEED); }

static void test_server_renew_slow (void) { server_renew (true, false, SERVER_RENEW_SLOW); }

// a client that never opens the window of one of its streams has only that one ended, whatever it takes of the other
static void test_server_renew_own (void) {

	server_test_default_send_timeout = (u32) test_time_scale ();
	ServerTest *server = server_test_start (NULL);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + 2;

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 window = 0;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, &setting, &window, 1);
	client.auto_window = false;
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_RENEW_WINDOW);

	http2_client_request (&client, 1, "GET", "/member/stream", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/member/stream", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	char *piece = (char *) malloc (SERVER_RENEW_SPEED);
	test_check_ptr (piece);

	const double scale = (double) test_time_scale ();
	const double start = test_wait_now ();

	size_t taken = 0;
	while ((test_wait_now () - start) < (SERVER_RENEW_TIMES * scale)) {
		server_order_sleep (SERVER_RENEW_PACE);

		const size_t due = (size_t) (((test_wait_now () - start) / scale) * SERVER_RENEW_SPEED) - taken;
		while (recv (client.fd, piece, SERVER_RENEW_SPEED, MSG_DONTWAIT) > 0);
		if (due) http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, (u32) due);
		taken += due;
	}

	test_check_unsigned_eq (thpool_get_num_threads_working (server->cerver->thpool), 1, "the stream that is closed goes on");

	free (piece);
	http2_client_close (&client);
	server_test_stop (server);

}

// the requests of the connection that fills the pool that are not urgent
#define SERVER_TURNS_REST					6

// a connection with many requests that wait for a pool, the last one more urgent, and another one with only one
static void server_turns_check (const unsigned int share, const unsigned int urgent, const unsigned int other) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.pool_share = share;

	// the two connections are of the same loop, that orders its own requests
	server_test_io_threads = 1;

	ServerTest *server = server_test_start (&settings);

	__atomic_store_n (&server_turns_count, 0, __ATOMIC_SEQ_CST);

	// one in the thread of the pool, and one in its queue
	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_test_held_request (&client, 1, "/http2/narrow");
	http2_client_request (&client, 3, "GET", "/http2/narrow", NULL, 0, true);

	u32 stream_id = 5;
	for (unsigned int index = 0; index < SERVER_TURNS_REST; index++, stream_id += 2) {
		server_order_request (&client, stream_id, "/turns/rest", "u=3");
	}
	server_order_request (&client, stream_id, "/turns/urgent", "u=0");
	server_test_check_ping (&client);

	Http2TestClient last;
	http2_client_connect (&last, server->port);
	http2_client_request (&last, 1, "GET", "/turns/other", NULL, 0, true);
	server_test_check_ping (&last);

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	const unsigned int count = SERVER_TURNS_REST + 2;
	test_check_unsigned_eq (test_wait_counter (&server_turns_count, count, TEST_WAIT_SECONDS), count, NULL);

	test_check_unsigned_eq (__atomic_load_n (&server_turns_urgent, __ATOMIC_SEQ_CST), urgent, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server_turns_other, __ATOMIC_SEQ_CST), other, NULL);

	http2_client_close (&last);
	http2_client_close (&client);

	server_test_stop (server);

}

// the request of a connection does not wait for all the ones of another that already has its part of the pool
static void test_server_turns (void) {

	server_turns_check (HTTP2_DEFAULT_POOL_SHARE, 2, 1);

	// without parts they get their places as they arrived
	server_turns_check (HTTP2_MAX_POOL_SHARE, SERVER_TURNS_REST + 1, SERVER_TURNS_REST + 2);

}

// a client that leaves with only a parked stream, while the requests of another one have the pool: its turn leaves the
// list of the lane with it, and the ones that come later wait in the same list
static void test_server_close_parked_alone (void) {

	// all the connections are of the same loop
	server_test_io_threads = 1;
	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	// one in the thread of the pool, and one in its queue
	Http2TestClient busy;
	http2_client_connect (&busy, server->port);
	server_test_held_request (&busy, 1, "/http2/narrow");
	http2_client_request (&busy, 3, "GET", "/http2/narrow", NULL, 0, true);
	server_test_check_ping (&busy);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	http2_client_request (&client, 1, "GET", "/http2/narrow", NULL, 0, true);
	server_test_check_ping (&client);

	http2_client_close (&client);

	// the cerver saw the end of its client before the next one waits
	server_test_request_ok (server);

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	http2_client_request (&other, 1, "GET", "/http2/narrow", NULL, 0, true);
	server_test_check_ping (&other);

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	// the two of the first client and the one of the last one ran; the one of the client that left never did
	test_check_unsigned_eq (
		test_wait_counter (&server_test_handled, handled + 4, TEST_WAIT_SECONDS), handled + 4, NULL
	);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&other, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	http2_client_close (&other);
	http2_client_close (&busy);

	server_test_stop (server);

	test_check_unsigned_eq (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST), handled + 4, NULL);

}

// a client that asks for files and does not read
typedef struct ServerTestFiles {

	Http2TestClient client;

	// the stream of its next request
	u32 next_id;

	// the socket of the cerver for it
	int socket;

	// the descriptors of its file with its streams open: the frames that wait have no other ones
	size_t descriptors;

	// the last stream that fills the sockets, and the frames that it was asked for
	u32 fill_id;
	unsigned int fill_frames;

} ServerTestFiles;

// true for a descriptor of the process that is one of the file of the tests
static bool server_test_descriptor_is_file (const char *descriptor) {

	char path[SERVER_TEST_TASK_PATH_SIZE] = { 0 };
	(void) snprintf (path, SERVER_TEST_TASK_PATH_SIZE, SERVER_TEST_DESCRIPTORS_DIRECTORY "/%s", descriptor);

	char name[SERVER_TEST_TASK_PATH_SIZE] = { 0 };
	const ssize_t length = readlink (path, name, SERVER_TEST_TASK_PATH_SIZE - 1);

	return (length > 0) && !strcmp (name, server_test_file_name);

}

// the descriptors of the file of the tests that the process has open: the other ones can be of the loops of a
// cerver that was not drained, that close them at any time
static size_t server_test_descriptors (void) {

	size_t count = 0;

	DIR *directory = opendir (SERVER_TEST_DESCRIPTORS_DIRECTORY);
	if (directory) {
		const struct dirent *entry = readdir (directory);
		while (entry) {
			if ((entry->d_name[0] != '.') && server_test_descriptor_is_file (entry->d_name)) count += 1;

			entry = readdir (directory);
		}

		(void) closedir (directory);
	}

	return count;

}

// a program that the application starts does not get the files of the responses that are being sent
static void server_test_descriptors_close_on_exec (void) {

	DIR *directory = opendir (SERVER_TEST_DESCRIPTORS_DIRECTORY);
	test_check_ptr (directory);

	const struct dirent *entry = NULL;
	while ((entry = readdir (directory))) {
		if ((entry->d_name[0] != '.') && server_test_descriptor_is_file (entry->d_name)) {
			const int flags = fcntl (atoi (entry->d_name), F_GETFD);
			test_check ((flags < 0) || (flags & FD_CLOEXEC), "a file of a response is inherited by other programs");
		}
	}

	(void) closedir (directory);

}

// waits until the file of the tests has at least, or at most, some descriptors; returns the last count
static size_t server_test_descriptors_wait (const size_t expected, const bool least) {

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());

	size_t count = server_test_descriptors ();
	while ((least ? (count < expected) : (count > expected)) && (test_wait_now () < deadline)) {
		server_test_pause ();

		count = server_test_descriptors ();
	}

	return count;

}

// the loop of the cerver handled all the frames that its client sent before: the handler of a HEAD ran in it after
// them. Its response has no DATA, so it does not need a window, and nothing has to be read
static void server_test_files_handled (ServerTestFiles *files) {

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	http2_client_request (&files->client, files->next_id, "HEAD", "/http2/ok", NULL, 0, true);
	files->next_id += 2;

	test_check_unsigned_eq (
		test_wait_counter (&server_test_handled, handled + 1, TEST_WAIT_SECONDS), handled + 1, NULL
	);

}

// a stream that sends a file as its client opens its window: it starts closed
static u32 server_test_files_open (ServerTestFiles *files) {

	const u32 stream_id = files->next_id;

	http2_client_request (&files->client, stream_id, "GET", "/http2/file", NULL, 0, true);
	files->next_id += 2;

	return stream_id;

}

// asks for a whole frame of a file, of a stream that still has one
static void server_test_files_fill_frame (ServerTestFiles *files) {

	if (!files->fill_id || (files->fill_frames == SERVER_TEST_FILES_FILL_FRAMES)) {
		files->fill_id = server_test_files_open (files);
		files->fill_frames = 0;

		files->descriptors += 1;
	}

	http2_client_send_word (
		&files->client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, files->fill_id, HTTP2_FRAME_DEFAULT_MAX_SIZE
	);

	files->fill_frames += 1;

	server_test_files_handled (files);

}

// the port of an end of a connection, 0 for a descriptor that is not one
static u16 server_test_socket_port (const int fd, int (*name) (int, struct sockaddr *, socklen_t *)) {

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (address));
	socklen_t length = sizeof (address);

	u16 port = 0;
	if (!name (fd, (struct sockaddr *) &address, &length)) {
		if (address.ss_family == AF_INET) port = ntohs (((struct sockaddr_in *) &address)->sin_port);
		else if (address.ss_family == AF_INET6) port = ntohs (((struct sockaddr_in6 *) &address)->sin6_port);
	}

	return port;

}

// the cerver runs in the process of the test: its socket for a client is the one whose peer has the port of it
static int server_test_socket_of (const Http2TestClient *client) {

	const u16 port = server_test_socket_port (client->fd, getsockname);
	test_check_true (port > 0);

	int found = -1;

	DIR *directory = opendir (SERVER_TEST_DESCRIPTORS_DIRECTORY);
	test_check_ptr (directory);

	const struct dirent *entry = NULL;
	while ((found < 0) && (entry = readdir (directory))) {
		const int fd = atoi (entry->d_name);

		if ((entry->d_name[0] != '.') && (server_test_socket_port (fd, getpeername) == port)) found = fd;
	}

	(void) closedir (directory);

	test_check_true (found >= 0);

	return found;

}

// the bytes that the socket of the cerver took and that the client did not read, in the sockets of both sides:
// the ones that arrived without their ACK are counted twice for a moment
static size_t server_test_files_taken (const ServerTestFiles *files) {

	int unsent = 0;
	int unread = 0;
	test_check_int_eq (ioctl (files->socket, TIOCOUTQ, &unsent), 0, NULL);
	test_check_int_eq (ioctl (files->client.fd, FIONREAD, &unread), 0, NULL);

	return (size_t) unsent + (size_t) unread;

}

// true when the socket of the cerver did not take some bytes, look after look: a part of them waits in the output
static bool server_test_files_waiting (const ServerTestFiles *files, const size_t bytes) {

	const struct timespec pause = { 0, (long) SERVER_TEST_UNREAD_CHECK * 1000000L };

	unsigned int looks = 0;
	while (
		(looks < SERVER_TEST_UNREAD_CHECKS)
		&& (server_test_files_taken (files) < bytes)
	) {
		(void) nanosleep (&pause, NULL);

		looks += 1;
	}

	return (looks == SERVER_TEST_UNREAD_CHECKS);

}

// fills the sockets of both sides a frame at a time, so the output of the connection keeps only the last ones:
// its streams can still give it more
static void server_test_files_fill (ServerTestFiles *files) {

	const unsigned int most = SERVER_TEST_FILES_FILL_STREAMS * SERVER_TEST_FILES_FILL_FRAMES;

	unsigned int frames = 0;
	bool full = false;
	while (!full && (frames < most)) {
		server_test_files_fill_frame (files);
		frames += 1;

		full = server_test_files_waiting (files, (size_t) frames * HTTP2_FRAME_DEFAULT_MAX_SIZE);
	}

	test_check (full, "the sockets of a client that does not read never filled");

	for (unsigned int index = 0; index < SERVER_TEST_FILES_FILL_LEFT; index++) server_test_files_fill_frame (files);

}

// a client that does not read, with its streams closed until it opens them
static ServerTest *server_test_files_start (ServerTestFiles *files) {

	server_test_file_create (SERVER_TEST_LARGE_SIZE);

	server_test_send_timeout = SERVER_TEST_FILES_SEND_WAITS
		* TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS * test_time_scale ();

	ServerTest *server = server_test_start (NULL);

	test_check_true (server_test_descriptors () == 0);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 closed = 0;
	const int buffer = SERVER_TEST_FILES_SOCKET_BUFFER;

	(void) memset (files, 0, sizeof (ServerTestFiles));
	files->next_id = 1;

	http2_client_open (&files->client, server->port);
	test_check_int_eq (setsockopt (files->client.fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (buffer)), 0, NULL);
	http2_client_start (&files->client, &setting, &closed, 1);

	files->socket = server_test_socket_of (&files->client);

	// a size that is set does not grow, so once it is full it stays so
	test_check_int_eq (setsockopt (files->socket, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof (buffer)), 0, NULL);

	// only the windows of the streams stop them
	http2_client_send_word (
		&files->client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_MAX_SIZE - HTTP2_WINDOW_DEFAULT_SIZE
	);

	// all of them stay open, also the ones that fill the sockets
	__atomic_store_n (&server->http_cerver->output.max_carrier_files, SERVER_TEST_FILES_STREAMS * 2, __ATOMIC_SEQ_CST);

	return server;

}

// a client that does not read and that asks for its files a byte at a time: all the frames of files that its
// connection takes wait in its output, and its streams still have more
static ServerTest *server_test_files_hold (ServerTestFiles *files, u32 *streams) {

	ServerTest *server = server_test_files_start (files);

	for (unsigned int index = 0; index < SERVER_TEST_FILES_STREAMS; index++) {
		streams[index] = server_test_files_open (files);
	}

	// the handlers of the files run in a pool: each one leaves its file open in the output of its stream
	files->descriptors = SERVER_TEST_FILES_STREAMS;
	test_check_true (server_test_descriptors_wait (files->descriptors, true) >= files->descriptors);

	server_test_files_fill (files);

	// every round is handled before the next one, so each stream asks for a frame of one byte in each round
	for (unsigned int round = 0; round < SERVER_TEST_FILES_ROUNDS; round++) {
		for (unsigned int index = 0; index < SERVER_TEST_FILES_STREAMS; index++) {
			http2_client_send_word (&files->client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, streams[index], 1);
		}

		server_test_files_handled (files);
	}

	// the frames of the last round were given to the connection before this one is handled
	server_test_files_handled (files);

	// a file is counted once for its response, not for each one of its frames that waits
	test_check_unsigned_eq (
		__atomic_load_n (&server->http_cerver->output.files, __ATOMIC_SEQ_CST), files->descriptors, NULL
	);

	return server;

}

// true for the DATA of one of the streams that asked for a byte at a time
static bool server_test_files_is_small (const Http2TestFrame *frame, const u32 *streams) {

	bool small = false;

	for (unsigned int index = 0; !small && (index < SERVER_TEST_FILES_STREAMS); index++) {
		small = (frame->header.type == HTTP2_FRAME_TYPE_DATA) && (frame->header.stream_id == streams[index]);
	}

	return small;

}

// the frames of files that a connection does not take yet hold only the streams that send files: the least urgent
// response of all, that is of bytes, leaves before them, and they leave too once the client reads
static void test_server_files_waiting (void) {

	ServerTestFiles files;
	u32 streams[SERVER_TEST_FILES_STREAMS];
	ServerTest *server = server_test_files_hold (&files, streams);

	server_test_descriptors_close_on_exec ();

	const u32 bytes_id = files.next_id;
	files.next_id += 2;

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	const Http2TestField priority = { HTTP2_PRIORITY_HEADER, "u=7" };
	http2_client_request (&files.client, bytes_id, "GET", "/http2/ok", &priority, 1, true);
	http2_client_send_word (&files.client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, bytes_id, HTTP2_WINDOW_DEFAULT_SIZE);
	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled + 1, TEST_WAIT_SECONDS), handled + 1, NULL);

	server_test_files_handled (&files);

	size_t after = 0;
	size_t received = 0;
	bool bytes = false;
	while (received < ((size_t) SERVER_TEST_FILES_STREAMS * SERVER_TEST_FILES_ROUNDS)) {
		Http2TestFrame frame;
		http2_client_expect (&files.client, &frame);

		if (server_test_files_is_small (&frame, streams)) {
			received += frame.header.length;
			if (bytes) after += frame.header.length;
		}

		else if (frame.header.stream_id == bytes_id) bytes = true;

		http2_client_frame_delete (&frame);
	}

	test_check (bytes && after, "a response of bytes waited for the files of its connection");

	http2_client_close (&files.client);

	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// the frames of a file that wait in the output of their connection send it from the descriptor of its response: a
// client that does not read and that asks for its files a byte at a time takes no more than one for each stream,
// and all of them are closed when it leaves
static void test_server_files_unread (void) {

	ServerTestFiles files;
	u32 streams[SERVER_TEST_FILES_STREAMS];
	ServerTest *server = server_test_files_hold (&files, streams);

	const size_t waiting = server_test_descriptors_wait (files.descriptors, false);
	if (waiting != files.descriptors) {
		(void) fprintf (
			stderr, "\t\tdescriptors %zu with the streams open, %zu with their frames waiting\n",
			files.descriptors, waiting
		);
	}

	test_check (waiting == files.descriptors, "the frames that wait have descriptors of their own");

	// the connection is still open, with its frames waiting: they are not the ones of one that ended
	server_test_files_handled (&files);
	test_check_true (server_test_files_waiting (&files, server_test_files_taken (&files) + 1));
	test_check_true (server_test_descriptors () == files.descriptors);

	http2_client_close (&files.client);

	test_check (server_test_descriptors_wait (0, false) == 0, "the descriptors of a client that left are open");

	// the cerver goes on
	server_test_request_ok (server);

	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// asks for a path with all the threads of a pool, that wait for a client that does not read
static u32 server_test_files_threads (ServerTestFiles *files, const char *path) {

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST) + SERVER_TEST_THREADS;

	const u32 first = files->next_id;
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_request (&files->client, files->next_id, "GET", path, NULL, 0, true);
		files->next_id += 2;
	}

	test_check_unsigned_eq (test_wait_counter (&server_test_handled, handled, TEST_WAIT_SECONDS), handled, NULL);

	return first;

}

// the relief ends one of those streams for a request that waits
static void server_test_files_relieved (const ServerTest *server, Http2TestClient *other) {

	Http2TestResponse response;
	http2_client_get (other, 1, "/http2/pool", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (server->http_cerver), 1, NULL);

}

static void server_test_files_leave (ServerTest *server, ServerTestFiles *files, Http2TestClient *other) {

	http2_client_close (&files->client);
	test_check (server_test_descriptors_wait (0, false) == 0, "the descriptors of a client that left are open");
	test_check_unsigned_eq (__atomic_load_n (&server->http_cerver->output.files, __ATOMIC_SEQ_CST), 0, NULL);

	http2_client_close (other);
	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// a stream of a client ends for a request that waits: the frames of its files, that wait in the connection, keep their
// descriptors until it leaves
static void test_server_files_relief (void) {

	Http2TestClient other;
	ServerTestFiles files;
	u32 streams[SERVER_TEST_FILES_STREAMS];
	ServerTest *server = server_test_files_hold (&files, streams);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);
	http2_client_connect (&other, server->port);

	(void) server_test_files_threads (&files, "/member/stream");
	server_test_files_relieved (server, &other);

	server_test_files_handled (&files);
	test_check_true (server_test_descriptors () == files.descriptors);

	server_test_files_leave (server, &files, &other);

}

// the client cancels streams whose frames wait: each file stays open until the last one of its frames left, so they
// have its bytes and never the ones of another file that took its descriptor, and then it is closed
static void test_server_files_canceled (void) {

	ServerTestFiles files;
	u32 streams[SERVER_TEST_FILES_STREAMS];
	ServerTest *server = server_test_files_hold (&files, streams);

	for (unsigned int index = 0; index < SERVER_TEST_FILES_STREAMS; index++) {
		http2_client_send_word (&files.client, HTTP2_FRAME_TYPE_RST_STREAM, streams[index], HTTP2_ERROR_CANCEL);
	}

	http2_client_send_word (&files.client, HTTP2_FRAME_TYPE_RST_STREAM, files.fill_id, HTTP2_ERROR_CANCEL);

	server_test_files_handled (&files);

	const size_t left = files.descriptors - SERVER_TEST_FILES_STREAMS - 1;
	test_check (server_test_descriptors () > left, "no frame of a canceled stream waited with its file");

	// the descriptors that are free are taken by files that have no bytes
	int others[SERVER_TEST_FILES_STREAMS * 2];
	const size_t n_others = sizeof (others) / sizeof (others[0]);
	for (size_t index = 0; index < n_others; index++) {
		others[index] = open ("/dev/null", O_RDONLY | O_CLOEXEC);
		test_check_true (others[index] >= 0);
	}

	char *content = (char *) malloc (SERVER_TEST_LARGE_SIZE);
	test_check_ptr (content);
	server_test_body_fill (content, SERVER_TEST_LARGE_SIZE);

	size_t *offsets = (size_t *) calloc (files.next_id, sizeof (size_t));
	test_check_ptr (offsets);

	// the answer to a PING leaves after all the frames that waited
	http2_client_send_frame (&files.client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, sizeof (server_test_ping));

	size_t canceled = 0;
	bool answered = false;
	while (!answered) {
		Http2TestFrame frame;
		http2_client_expect (&files.client, &frame);

		test_check (frame.header.type != HTTP2_FRAME_TYPE_GOAWAY, "the connection ended with its canceled streams");

		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
			const u32 stream_id = frame.header.stream_id;
			test_check_true (stream_id < files.next_id);
			test_check_true ((offsets[stream_id] + frame.header.length) <= SERVER_TEST_LARGE_SIZE);

			test_check (
				!memcmp (frame.payload, content + offsets[stream_id], frame.header.length),
				"a frame does not have the bytes of its file"
			);

			offsets[stream_id] += frame.header.length;

			if (server_test_files_is_small (&frame, streams)) canceled += frame.header.length;
		}

		answered = (frame.header.type == HTTP2_FRAME_TYPE_PING);

		http2_client_frame_delete (&frame);
	}

	test_check (canceled > 0, "no frame of a canceled stream left");

	test_check (server_test_descriptors_wait (left, false) == left, "the file of a canceled stream is open");

	for (size_t index = 0; index < n_others; index++) (void) close (others[index]);

	free (offsets);
	free (content);

	http2_client_close (&files.client);

	test_check (server_test_descriptors_wait (0, false) == 0, "the descriptors of a client that left are open");

	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// waits until a count of the loops of a cerver is the one that a test expects, returns the last one that it read
static unsigned int server_test_wait_count (
	unsigned int (*count) (const Cerver *cerver), const Cerver *cerver, const unsigned int expected
) {

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());
	while ((count (cerver) != expected) && (test_wait_now () < deadline)) server_test_pause ();

	return count (cerver);

}

// the requests of the connections of a cerver that ended
static unsigned int server_test_connection_requests (const Cerver *cerver) {

	const CerverHttp *http_cerver = (const CerverHttp *) cerver->cerver_data;

	return (unsigned int) CERVER_STATS_GET (http_cerver->n_connection_requests);

}

// the requests of a connection are counted with it, when it ends: the ones of a connection of HTTP/2 are the
// streams that it opened
static void test_server_connection_requests (void) {

	ServerTest *server = server_test_start (NULL);
	const Cerver *cerver = server->cerver;

	// the connection of the request that told that the cerver listens ended
	const unsigned int before = server_test_wait_count (server_test_connection_requests, cerver, 1);
	test_check_unsigned_eq (before, 1, NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	for (u32 index = 0; index < SERVER_TEST_COUNTED_STREAMS; index++) {
		http2_client_get (&client, (index * 2) + 1, "/http2/ok", &response);
		test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
		http2_client_response_end (&response);
	}

	// nothing is counted of a connection that is alive
	test_check_unsigned_eq (server_test_connection_requests (cerver), before, NULL);

	http2_client_close (&client);

	test_check_unsigned_eq (
		server_test_wait_count (server_test_connection_requests, cerver, before + SERVER_TEST_COUNTED_STREAMS),
		before + SERVER_TEST_COUNTED_STREAMS, NULL
	);

	server_test_stop (server);

}

// a connection that ends because of an error still has to send what it wrote and the frame that tells why:
// a client that does not read them is waited for the send timeout of the cerver, and its connection ends
static void test_server_failed_unread (void) {

	server_test_send_timeout = test_milliseconds (SERVER_TEST_SLOW_SEND_TIMEOUT);

	ServerTest *server = server_test_start (NULL);
	const Cerver *cerver = server->cerver;

	server_test_request_ok (server);
	server_test_wait_ended (cerver);

	const u64 ended = event_loop_group_ended (cerver);

	Http2TestClient client;
	(void) server_test_unread_start (&client, server->port);

	// its socket is full before the send timeout of what waits in it ends
	const struct timespec pause = { 0, (long) SERVER_TEST_UNREAD_PAUSE * 1000000L };
	(void) nanosleep (&pause, NULL);

	// a PING frame without all its bytes is an error of the connection
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_WORD_SIZE);

	server_test_wait_ended (cerver);

	test_check_true (event_loop_group_ended (cerver) == (ended + 1));
	test_check_unsigned_eq (server_test_wait_count (event_loop_group_connections, cerver, 0), 0, NULL);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 1);

	http2_client_close (&client);

	server_test_stop (server);

}

// the streams of a connection that ends because of an error end with it, not when its client took what it wrote:
// who still handles a request is told at once
static void test_server_failed_streams (void) {

	// longer than the wait for the request
	server_test_send_timeout = SERVER_TEST_FAILED_SEND_WAITS
		* TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS * test_time_scale ();

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	(void) server_test_unread_start (&client, server->port);

	CerverHttpContext *context = server_test_deferred_request (
		&client, (SERVER_TEST_UNREAD_STREAMS * 2) + 1, "/http2/deferred"
	);

	test_check_false (cerver_http_context_client_is_gone (context));

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_WORD_SIZE);

	test_check_true (server_test_client_gone (context));
	test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);

	http2_client_close (&client);

	server_test_stop (server);

}

// a cerver that stops with a connection that ended because of an error and whose client does not read, with
// the milliseconds of its send timeout and the seconds of its drain: it is torn down before a limit of seconds
static void server_test_failed_drain_with (
	const unsigned int send_timeout, const unsigned int drain_timeout, const double limit
) {

	const size_t threads = server_test_event_threads_alive ();

	server_test_send_timeout = send_timeout;
	server_test_drain_timeout = drain_timeout;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	(void) server_test_unread_start (&client, server->port);

	const struct timespec pause = { 0, (long) SERVER_TEST_UNREAD_PAUSE * 1000000L };
	(void) nanosleep (&pause, NULL);

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_WORD_SIZE);

	// its loop took the frame: the connection waits for its client with what it has left
	const Cerver *cerver = server->cerver;
	const double errors = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());
	while (!server_test_stats (server).n_connection_errors && (test_wait_now () < errors)) server_test_pause ();

	test_check_true (server_test_stats (server).n_connection_errors == 1);
	test_check_unsigned_eq (event_loop_group_connections (cerver), 1, NULL);

	const double started = test_wait_now ();

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SERVER_TEST_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	test_check_true ((test_wait_now () - started) < limit);

	http2_client_close (&client);

	free (server);

	server_test_event_threads_expect (threads);

}

// the drain of a cerver waits for a connection that ended and whose client does not read the send timeout of
// the cerver at most, not its whole time, and its loops end
static void test_server_failed_drain (void) {

	server_test_failed_drain_with (
		test_milliseconds (SERVER_TEST_SLOW_SEND_TIMEOUT), SERVER_TEST_DRAIN_TIMEOUT * test_time_scale (),
		(double) (SERVER_TEST_DRAIN_TIMEOUT * test_time_scale ()) / SERVER_TEST_FAILED_DRAIN_SHARE
	);

}

// and with a send timeout longer than its drain, the connection still waits for its client when the time of
// the drain ends: it ends in its grace, so the cerver is drained and its loops end
static void test_server_failed_drain_short (void) {

	const unsigned int drain = SERVER_TEST_DRAIN_SHORT * test_time_scale ();

	server_test_failed_drain_with (
		(drain + SERVER_TEST_FAILED_DRAIN_OVER) * SERVER_TEST_MILLISECONDS, drain,
		(double) (drain + CERVER_DRAIN_GRACE_TIMEOUT)
			+ (SERVER_TEST_FAILED_DRAIN_MARGIN * (double) test_time_scale ())
	);

}

typedef enum ServerTestUnread {

	SERVER_TEST_UNREAD_HTTP2		= 0,	// the streams of a connection of HTTP/2
	SERVER_TEST_UNREAD_HTTP1		= 1,	// a response of HTTP/1.1 in its loop
	SERVER_TEST_UNREAD_POOL			= 2,	// and one whose handler waits for its client in a pool

	SERVER_TEST_UNREADS				= 3

} ServerTestUnread;

static int server_test_stop_connect (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, "socket () failed");

	const int size = SERVER_TEST_UNREAD_BUFFER;
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int)), 0, NULL);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	test_check_int_eq (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);

	return fd;

}

// a client of HTTP/1.1 that sends its requests and never reads: together they are more than what the sockets take
static int server_test_unread_http1 (const u16 port, const char *path) {

	const int fd = server_test_stop_connect (port);

	char request[SERVER_TEST_UNREAD_REQUEST];
	const int length = snprintf (request, sizeof (request), "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n", path);
	for (unsigned int index = 0; index < SERVER_TEST_UNREAD_STREAMS; index++) {
		test_check (send (fd, request, (size_t) length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");
	}

	return fd;

}

// a client that does not read its response, with a send timeout that is longer than the drain and its grace
static void server_test_stop_unread (const ServerTestUnread unread) {

	const size_t threads = server_test_event_threads_alive ();

	const unsigned int drain = SERVER_TEST_DRAIN_SHORT;
	server_test_drain_timeout = drain;
	server_test_send_timeout = SERVER_TEST_UNREAD_SEND_TIMEOUT * SERVER_TEST_MILLISECONDS;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	int fd = -1;
	if (unread == SERVER_TEST_UNREAD_HTTP2) (void) server_test_unread_start (&client, server->port);
	else {
		fd = server_test_unread_http1 (
			server->port, (unread == SERVER_TEST_UNREAD_POOL) ? "/http2/large/pool" : "/http2/large"
		);
	}

	// the sockets are full
	const struct timespec pause = { 0, (long) SERVER_TEST_UNREAD_PAUSE * 1000000L };
	(void) nanosleep (&pause, NULL);
	test_check_unsigned_eq (event_loop_group_connections (server->cerver), 1, NULL);

	const double started = test_wait_now ();
	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);
	test_check_true ((test_wait_now () - started) < (
		(double) (drain + CERVER_DRAIN_GRACE_TIMEOUT) + (SERVER_TEST_FAILED_DRAIN_MARGIN * (double) test_time_scale ())
	));

	// while its client is still there: its end would also end its connection
	server_test_event_threads_expect (threads);

	if (unread == SERVER_TEST_UNREAD_HTTP2) http2_client_close (&client);
	else (void) close (fd);

	free (server);

}

// the connections of the clients that do not read end in the grace of the drain, so the cerver is drained and its
// loops end
static void test_server_stop_unread (void) {

	for (unsigned int unread = 0; unread < SERVER_TEST_UNREADS; unread++) {
		server_test_stop_unread ((ServerTestUnread) unread);
	}

}

static void server_test_stop_frame (
	Http2TestClient *client, const Http2TestFrame *frame, unsigned int *status, bool *ended
);

static void *server_test_stop_thread (void *server_ptr) {

	const ServerTest *server = (const ServerTest *) server_ptr;

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	return NULL;

}

// a connection that waits for the handler of its request, and not for its client, is not cut in the grace of the drain:
// a response that a pool writes in the last second of it still leaves
static void test_server_stop_waits (void) {

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_test_held_request (&client, 1, "/http2/narrow");

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_stop_thread, server), 0, NULL);

	const struct timespec pause = {
		SERVER_TEST_DRAIN_SHORT + CERVER_DRAIN_GRACE_TIMEOUT - 1, (long) SERVER_TEST_STOP_PAUSE * 1000000L
	};
	(void) nanosleep (&pause, NULL);

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	unsigned int status = 0;
	bool ended = false;

	// the frames of the stop come before the ones of the stream
	Http2TestFrame frame;
	while (!ended && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if (frame.header.stream_id == 1) server_test_stop_frame (&client, &frame, &status, &ended);

		http2_client_frame_delete (&frame);
	}

	test_check_true (ended);
	test_check_unsigned_eq (status, HTTP_STATUS_OK, NULL);

	http2_client_close (&client);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	free (server);

}

// the bytes that a client of HTTP/1.1 reads until its connection ends
static size_t server_test_stop_read (const int fd) {

	size_t received = 0;

	char buffer[SERVER_TEST_STOP_READ_SIZE];
	ssize_t rc = 0;
	while ((rc = recv (fd, buffer, SERVER_TEST_STOP_READ_SIZE, 0)) > 0) received += (size_t) rc;

	return received;

}

// a file that starts when the responses that nobody reads are already cut is sent whole to a client that reads it
static void test_server_stop_file (void) {

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;
	server_test_file_create (SERVER_TEST_STOP_FILE_SIZE);

	ServerTest *server = server_test_start (NULL);

	__atomic_store_n (&server_test_released, 0, __ATOMIC_SEQ_CST);
	const unsigned int entered = __atomic_load_n (&server_test_entered, __ATOMIC_SEQ_CST);

	static const char request[] = { "GET /http2/file/held HTTP/1.1\r\nHost: localhost\r\n\r\n" };
	const int fd = server_test_stop_connect (server->port);
	const ssize_t sent = send (fd, request, sizeof (request) - 1, MSG_NOSIGNAL);
	test_check (sent == (ssize_t) (sizeof (request) - 1), "send () failed");
	test_check_unsigned_eq (
		test_wait_counter (&server_test_entered, entered + 1, TEST_WAIT_SECONDS), entered + 1, NULL
	);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_stop_thread, server), 0, NULL);

	const struct timespec pause = {
		SERVER_TEST_DRAIN_SHORT + CERVER_DRAIN_GRACE_TIMEOUT - 1, (long) SERVER_TEST_STOP_PAUSE * 1000000L
	};
	(void) nanosleep (&pause, NULL);

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	test_check_true (server_test_stop_read (fd) > SERVER_TEST_STOP_FILE_SIZE);

	(void) close (fd);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	free (server);

	(void) remove (server_test_file_name);

}

// the milliseconds of a pause of a client that reads slowly
static void server_test_stop_pause (const unsigned int seconds) {

	const struct timespec pause = { (time_t) seconds, (long) SERVER_TEST_STOP_PAUSE * 1000000L };
	(void) nanosleep (&pause, NULL);

}

// a client whose window is used each time that the loop looks at it, but that opens it again a little later, gets its
// whole response in the last second of the drain
static void test_server_stop_slow_window (void) {

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_test_window_take (&client, 1, "/http2/large");

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_stop_thread, server), 0, NULL);

	const size_t left = SERVER_TEST_LARGE_SIZE - HTTP2_WINDOW_DEFAULT_SIZE;
	const u32 part = (u32) ((left / SERVER_TEST_STOP_WINDOWS) + 1);
	for (unsigned int index = 0; index < SERVER_TEST_STOP_WINDOWS; index++) {
		server_test_stop_pause (index ? 0 : (SERVER_TEST_DRAIN_SHORT + CERVER_DRAIN_GRACE_TIMEOUT - 1));

		http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, part);
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, part);
	}

	size_t received = 0;
	bool ended = false;

	Http2TestFrame frame;
	while (!ended && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if ((frame.header.stream_id == 1) && (frame.header.type == HTTP2_FRAME_TYPE_DATA)) {
			received += frame.header.length;
			ended = (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);
		}

		http2_client_frame_delete (&frame);
	}

	test_check_true (ended);
	test_check_unsigned_eq (received, left, NULL);

	http2_client_close (&client);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	free (server);

}

// and one of HTTP/1.1 whose socket is full when the loop looks at it, that reads a little later
static void test_server_stop_slow_socket (void) {

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;
	server_test_file_create (SERVER_TEST_STOP_SLOW_SIZE);

	ServerTest *server = server_test_start (NULL);

	static const char request[] = { "GET /http2/file HTTP/1.1\r\nHost: localhost\r\n\r\n" };
	const int fd = server_test_stop_connect (server->port);
	const ssize_t sent = send (fd, request, sizeof (request) - 1, MSG_NOSIGNAL);
	test_check (sent == (ssize_t) (sizeof (request) - 1), "send () failed");
	server_test_stop_pause (0);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_stop_thread, server), 0, NULL);
	server_test_stop_pause (SERVER_TEST_DRAIN_SHORT + CERVER_DRAIN_GRACE_TIMEOUT - 1);

	test_check_true (server_test_stop_read (fd) > SERVER_TEST_STOP_SLOW_SIZE);

	(void) close (fd);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	free (server);

	(void) remove (server_test_file_name);

}

static void *server_test_stop_reader (void *fd_ptr) {

	(void) server_test_stop_read (*(const int *) fd_ptr);

	return NULL;

}

// a response that never ends does not keep its cerver after its drain, with a client that reads all of it
static void server_test_stop_endless (const char *request) {

	const size_t threads = server_test_event_threads_alive ();

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;

	ServerTest *server = server_test_start (NULL);

	const unsigned int entered = __atomic_load_n (&server_test_entered, __ATOMIC_SEQ_CST);

	int fd = server_test_stop_connect (server->port);
	const ssize_t sent = send (fd, request, strlen (request), MSG_NOSIGNAL);
	test_check (sent == (ssize_t) strlen (request), "send () failed");
	test_check_unsigned_eq (
		test_wait_counter (&server_test_entered, entered + 1, TEST_WAIT_SECONDS), entered + 1, NULL
	);

	pthread_t reader;
	test_check_int_eq (pthread_create (&reader, NULL, server_test_stop_reader, &fd), 0, NULL);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	server_test_event_threads_expect (threads);

	test_check_int_eq (pthread_join (reader, NULL), 0, NULL);

	(void) close (fd);
	free (server);

}

static void test_server_stop_endless (void) {

	server_test_stop_endless ("GET /http2/endless HTTP/1.1\r\nHost: localhost\r\n\r\n");

}

static void test_server_stop_endless_slow (void) {

	server_test_stop_endless ("GET /http2/endless/slow HTTP/1.1\r\nHost: localhost\r\n\r\n");

}

// its pieces are never sent
static void test_server_stop_endless_head (void) {

	server_test_stop_endless ("HEAD /http2/endless/slow HTTP/1.1\r\nHost: localhost\r\n\r\n");

}

// the requests that stopped waiting in their loops for a place in a pool, whatever the time that they waited
static u64 server_test_pool_waited (const HttpPool *pool) {

	u64 waited = 0;

	for (unsigned int bucket = 0; bucket < THPOOL_HISTOGRAM_BUCKETS; bucket++) {
		waited += __atomic_load_n (&pool->parked_histogram[bucket], __ATOMIC_RELAXED);
	}

	return waited;

}

// what the loops of a cerver count of a stream: it is not one of their connections, it is never accepted nor
// ended, and it is parked and deferred with the counts of any request, that go back when it leaves its lane
// and when its request is completed. A loop that finishes looks at those two counts to find what is left
static void test_server_stream_counters (void) {

	ServerTest *server = server_test_start (NULL);

	const Cerver *cerver = server->cerver;

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (server_test_wait_count (event_loop_group_connections, cerver, 0), 0, NULL);

	// a loop counts a connection out when it ends, and as ended some steps later, when its backend has nothing
	// of it: the one of the start of the cerver is counted as ended before the counts of the test are taken
	server_test_wait_ended (cerver);

	const u64 accepted = event_loop_group_accepted (cerver);
	const u64 ended = event_loop_group_ended (cerver);

	test_check_true (ended == accepted);

	test_check_unsigned_eq (event_loop_group_parked (cerver), 0, NULL);
	test_check_unsigned_eq (event_loop_group_deferred (cerver), 0, NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const HttpPool *narrow = cerver_http_pool_get_with_name (server->http_cerver, server_test_narrow_name);
	test_check_ptr (narrow);

	const u64 waited = server_test_pool_waited (narrow);

	// one in the thread of the narrow pool, one in its queue and one parked in its loop
	server_test_narrow_fill (&client);

	test_check_unsigned_eq (event_loop_group_parked (cerver), 1, NULL);
	test_check_true (server_test_pool_waited (narrow) == waited);

	CerverHttpContext *context = server_test_deferred_request (&client, 7, "/http2/deferred");

	test_check_unsigned_eq (event_loop_group_deferred (cerver), 1, NULL);

	// four streams, and only their connection is counted
	test_check_unsigned_eq (event_loop_group_connections (cerver), 1, NULL);
	test_check_true (event_loop_group_accepted (cerver) == (accepted + 1));

	// the parked one leaves its lane when its client resets it
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, SERVER_TEST_PARKED_STREAM, HTTP2_ERROR_CANCEL);

	test_check_unsigned_eq (server_test_wait_count (event_loop_group_parked, cerver, 0), 0, NULL);

	// and its pool counts it once among the requests that stopped waiting for a place
	test_check_true (server_test_pool_waited (narrow) == (waited + 1));

	// the deferred one stops counting when it is completed
	test_check_unsigned_eq (event_loop_group_deferred (cerver), 1, NULL);

	test_check_unsigned_eq (cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK), 0, NULL);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

	test_check_unsigned_eq (server_test_wait_count (event_loop_group_deferred, cerver, 0), 0, NULL);

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (
		test_wait_counter (&server_test_handled, handled + 2, TEST_WAIT_SECONDS), handled + 2, NULL
	);

	http2_client_close (&client);

	// its connection ended once, and its streams never did
	test_check_unsigned_eq (server_test_wait_count (event_loop_group_connections, cerver, 0), 0, NULL);

	server_test_wait_ended (cerver);

	test_check_true (event_loop_group_ended (cerver) == (ended + 1));
	test_check_true (event_loop_group_accepted (cerver) == (accepted + 1));

	server_test_stop (server);

}

static void server_test_stop_head (Http2TestClient *client, const Http2TestFrame *frame, unsigned int *status);

static void server_test_stop_frame (
	Http2TestClient *client, const Http2TestFrame *frame, unsigned int *status, bool *ended
);

// the loops of a cerver are asked to stop and it is torn down in another thread, so its client reads what its
// drain does meanwhile; returns the seconds of the clock of the tests when the drain started
static double server_test_stop_rejecting (ServerTest *server, pthread_t *thread) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SERVER_TEST_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	const double started = test_wait_now ();

	test_check_int_eq (pthread_create (thread, NULL, server_test_teardown_thread, server), 0, NULL);

	return started;

}

// the seconds that a drain of SERVER_TEST_DRAIN_SHORT that rejects takes at most: its time and its grace
static double server_test_stop_limit (void) {

	return ((double) SERVER_TEST_DRAIN_SHORT + (double) CERVER_DRAIN_GRACE_TIMEOUT) * (double) test_time_scale ();

}

// the thread of the pool returns, and the cerver that was being torn down ends
static void server_test_stop_rejected (ServerTest *server, Http2TestClient *client, const pthread_t thread) {

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	http2_client_close (client);

	free (server);

}

// a cerver that stops with a stream parked for a pool whose thread does not return in the time of its drain:
// the parked stream is answered with 503, it would never get its place, and the cerver ends
static void test_server_stop_parked (void) {

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_narrow_fill (&client);

	pthread_t thread;
	const double started = server_test_stop_rejecting (server, &thread);

	const int timeout = (int) ((SERVER_TEST_DRAIN_SHORT + TEST_WAIT_SECONDS) * SERVER_TEST_MILLISECONDS * test_time_scale ());

	// the frames of the stop come first
	unsigned int parked_status = 0;
	unsigned int other_status = 0;

	bool parked_ended = false;

	// the GOAWAY frames that came before the answer of the parked stream
	unsigned int goaways = 0;

	Http2TestFrame frame;
	while (!parked_ended && http2_client_next (&client, &frame, timeout)) {
		if (frame.header.stream_id == SERVER_TEST_PARKED_STREAM) {
			test_check_true (frame.header.type != HTTP2_FRAME_TYPE_RST_STREAM);

			server_test_stop_frame (&client, &frame, &parked_status, &parked_ended);
		}

		else if (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY) goaways += 1;

		else server_test_stop_head (&client, &frame, &other_status);

		http2_client_frame_delete (&frame);
	}

	test_check_true (parked_ended);
	test_check_unsigned_eq (parked_status, SERVER_TEST_STATUS_UNAVAILABLE, NULL);

	// a cerver that rejects has no time for the answer to its PING: the frame with the last stream that it
	// took comes with the answers of the ones that it rejects, after the one that told that it stops
	test_check_unsigned_eq (goaways, SERVER_TEST_STOP_GOAWAYS, NULL);

	// by the drain that rejects, not when the thread of the pool returns
	test_check_true ((test_wait_now () - started) < server_test_stop_limit ());

	server_test_stop_rejected (server, &client, thread);

}

// the status of the head of a response, one of the fields of its block
static int server_test_status_field (void *data, const Http2HpackField *field) {

	unsigned int *status = (unsigned int *) data;

	const size_t name_length = sizeof (server_test_status_name) - 1;
	if ((field->name_length == name_length) && !memcmp (field->name, server_test_status_name, name_length)) {
		*status = 0;

		for (size_t index = 0; index < field->value_length; index++) {
			*status = (*status * SERVER_TEST_DECIMAL_BASE) + (unsigned int) (field->value[index] - '0');
		}
	}

	return 0;

}

// the head of any response is decoded, the one of a stream that is not looked at too: the fields of the next
// one can be the ones that it left in the table of the client
static void server_test_stop_head (Http2TestClient *client, const Http2TestFrame *frame, unsigned int *status) {

	if (frame->header.type != HTTP2_FRAME_TYPE_HEADERS) return;

	test_check_unsigned_eq (
		http2_hpack_decode (
			client->decoder, frame->payload, frame->header.length, 0, server_test_status_field, status
		), HTTP2_HPACK_ERROR_NONE, NULL
	);

}

// a frame of a stream that a cerver that stops answers: its head has its status and a frame ends it. Only then
// can it be reset, without an error, to tell its client to send no more of a body that was not read
static void server_test_stop_frame (
	Http2TestClient *client, const Http2TestFrame *frame, unsigned int *status, bool *ended
) {

	if (frame->header.type == HTTP2_FRAME_TYPE_RST_STREAM) {
		test_check_true (*ended);
		test_check_true (http2_frame_word_read (frame->payload) == HTTP2_ERROR_NO_ERROR);

		return;
	}

	server_test_stop_head (client, frame, status);

	*ended = (frame->header.flags & HTTP2_FRAME_FLAG_END_STREAM) != 0;

}

// a cerver that stops and rejects, with a stream whose request is still being read: its body will not be waited
// for, so it is answered with 503 as the one that is parked, never reset
static void test_server_stop_read (void) {

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// the thread of the narrow pool does not return in the time of the drain, so the loops reject
	server_test_narrow_fill (&client);

	// the head of a request and a part of its body, that its loop has when it answers the PING
	const Http2TestField length[] = { { "content-length", server_test_read_length } };
	http2_client_request (&client, SERVER_TEST_READ_STREAM, "POST", "/http2/echo", length, 1, false);
	http2_client_send_frame (
		&client, HTTP2_FRAME_TYPE_DATA, 0, SERVER_TEST_READ_STREAM, server_test_piece, sizeof (server_test_piece) - 1
	);

	server_test_check_ping (&client);

	pthread_t thread;
	const double started = server_test_stop_rejecting (server, &thread);

	const int timeout = (int) ((SERVER_TEST_DRAIN_SHORT + TEST_WAIT_SECONDS) * SERVER_TEST_MILLISECONDS * test_time_scale ());

	// the frames of the stop come among the ones of the two streams
	unsigned int parked_status = 0;
	unsigned int read_status = 0;
	unsigned int other_status = 0;

	bool parked_ended = false;
	bool read_ended = false;

	Http2TestFrame frame;
	while (!(parked_ended && read_ended) && http2_client_next (&client, &frame, timeout)) {
		if (frame.header.stream_id == SERVER_TEST_PARKED_STREAM) {
			server_test_stop_frame (&client, &frame, &parked_status, &parked_ended);
		}

		else if (frame.header.stream_id == SERVER_TEST_READ_STREAM) {
			server_test_stop_frame (&client, &frame, &read_status, &read_ended);
		}

		else server_test_stop_head (&client, &frame, &other_status);

		http2_client_frame_delete (&frame);
	}

	test_check_true (parked_ended);
	test_check_true (read_ended);

	test_check_unsigned_eq (parked_status, SERVER_TEST_STATUS_UNAVAILABLE, NULL);
	test_check_unsigned_eq (read_status, SERVER_TEST_STATUS_UNAVAILABLE, NULL);

	// by the drain that rejects, not when the thread of the pool returns or the body takes too long
	test_check_true ((test_wait_now () - started) < server_test_stop_limit ());

	server_test_stop_rejected (server, &client, thread);

}

// a connection of HTTP/2 whose streams take a pool and wait for it, all at once: the request of another
// connection for that pool waits its turn behind them and is answered with 503 when its own wait ends, it is
// never left without an answer, and the requests for another pool are handled meanwhile
static void test_server_pool_shared (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// one in the thread of the pool, one in its queue, and the rest parked in their loop
	server_test_held_request (&client, 1, "/http2/brief");

	for (u32 index = 1; index < SERVER_TEST_BRIEF_STREAMS; index++) {
		http2_client_request (&client, (index * 2) + 1, "GET", "/http2/brief", NULL, 0, true);
	}

	// the cerver handled them all: the request of the other connection comes behind them, it never takes the
	// place of the queue before one of them does
	server_test_check_ping (&client);

	char response[RAW_RESPONSE_SIZE];

	// another pool
	int fd = raw_connect (server->port);
	test_check_int_eq (
		raw_request (fd, server_test_pool_request, strlen (server_test_pool_request), response),
		SERVER_TEST_STATUS_OK, NULL
	);
	(void) close (fd);

	// the same pool, from another connection
	const double started = test_wait_now ();

	fd = raw_connect (server->port);
	test_check_int_eq (
		raw_request (fd, server_test_brief_request, strlen (server_test_brief_request), response),
		SERVER_TEST_STATUS_UNAVAILABLE, NULL
	);
	(void) close (fd);

	test_check_true (
		(test_wait_now () - started) < ((double) SERVER_TEST_BRIEF_WAIT + (SERVER_TEST_BRIEF_MARGIN * (double) test_time_scale ()))
	);

	// another pool, again
	fd = raw_connect (server->port);
	test_check_int_eq (
		raw_request (fd, server_test_pool_request, strlen (server_test_pool_request), response),
		SERVER_TEST_STATUS_OK, NULL
	);
	(void) close (fd);

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	// the connection of the streams is alive
	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a cerver that stops with a pool whose thread does not return in the time of its drain, and a stream whose
// verdict is given while the drain waits for that pool: its handler finds no place and its stream is parked,
// after its loop was asked to stop and with nothing that rejects it. The loop that finishes answers it with 503,
// it would never get its place, so its connection ends and its loop does too
static void test_server_drain_parked (void) {

	const size_t threads = server_test_event_threads_alive ();

	server_test_drain_timeout = SERVER_TEST_DRAIN_SHORT;

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// its authentication runs in the thread of the narrow pool, that is free again once the verdict is deferred
	CerverHttpContext *context = server_test_deferred_request (&client, 1, "/http2/verdict/narrow");

	// one in the thread of the narrow pool and one in its queue: none is parked when the cerver stops
	server_test_held_request (&client, 3, "/http2/narrow");
	http2_client_request (&client, 5, "GET", "/http2/narrow", NULL, 0, true);

	// the cerver handled the three: the answer to a PING comes after them
	server_test_check_ping (&client);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SERVER_TEST_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	const double started = test_wait_now ();

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_teardown_thread, server), 0, NULL);

	// the loops are quiet at once, and the drain waits for the narrow pool
	const double when = test_wait_now () + SERVER_TEST_DRAIN_PARKED_DELAY;
	while (test_wait_now () < when) server_test_pause ();

	test_check_unsigned_eq (cerver_http_context_authentication_complete (context, true), 0, NULL);

	const int timeout = (int) ((SERVER_TEST_DRAIN_SHORT + TEST_WAIT_SECONDS) * SERVER_TEST_MILLISECONDS * test_time_scale ());

	test_check_true (server_test_stream_answered (&client, 1, timeout));

	// by the loop that finished with the first pass of the drain, before its grace rejects what is left
	test_check_true ((test_wait_now () - started) < SERVER_TEST_DRAIN_PARKED_LIMIT);

	__atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	http2_client_close (&client);

	free (server);

	server_test_event_threads_expect (threads);

}

// a client that resets a stream whose request the loop still reads: the request ends there
static void test_server_reset_read (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// a request that says that a body follows, that never comes
	const Http2TestField length[] = { { "content-length", "16" } };
	http2_client_request (&client, 1, "POST", "/http2/ok", length, 1, false);

	server_test_check_ping (&client);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	server_test_check_ping (&client);

	Http2TestResponse response;
	http2_client_get (&client, 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client that takes the window of its streams to zero in the middle of a response leaves the one of a stream
// under zero (RFC 9113 section 6.9.2): the frame that only ends the stream has no bytes and needs no window
static void test_server_window_negative (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/pieces/held");

	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	// the head and the first piece arrived: the window of the stream has less than the one that it started with
	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_HEADERS);
	http2_client_frame_delete (&frame);

	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_DATA);
	test_check_true (frame.header.length == (sizeof (server_test_piece) - 1));
	test_check_true (!(frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM));
	http2_client_frame_delete (&frame);

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { 0 };
	http2_client_send_settings (&client, ids, values, 1);

	server_test_check_ping (&client);

	server_test_held_release (handled);

	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_DATA);
	test_check_true (frame.header.stream_id == 1);
	test_check_true (frame.header.length == 0);
	test_check_true ((frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM) != 0);
	http2_client_frame_delete (&frame);

	http2_client_response_end (&response);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client that starts with no window for its streams gets the head of a response and none of its bytes: they
// leave when its settings give a window to its streams, without a WINDOW_UPDATE (RFC 9113 section 6.9.2)
static void test_server_window_settings (void) {

	ServerTest *server = server_test_start (NULL);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 closed = 0;
	const u32 opened = HTTP2_WINDOW_DEFAULT_SIZE;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, &setting, &closed, 1);

	http2_client_request (&client, 1, "GET", "/http2/ok", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	test_check_unsigned_eq (response.n_data_frames, 0, NULL);
	test_check_false (response.ended);

	http2_client_send_settings (&client, &setting, &opened, 1);

	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (client.n_settings_acks, 1, NULL);

	http2_client_close (&client);

	server_test_stop (server);

}

// the body of a response that waits for the window of its stream gets to a size, and nothing follows it
static void server_test_window_body (Http2TestClient *client, Http2TestResponse *response, const size_t size) {

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());
	while ((response->body_size < size) && !client->closed && (test_wait_now () < deadline)) {
		(void) http2_client_collect (client, response, 1, HTTP2_TEST_CLIENT_QUIET);
	}

	test_check_false (http2_client_collect (client, response, 1, HTTP2_TEST_CLIENT_QUIET));

	test_check_true (response->body_size == size);
	test_check_false (response->ended);

}

// the settings of a client change the window of the streams that are open by the difference: the bytes that a
// stream sent still count, so a smaller one leaves it under zero, and it sends nothing until its client gives
// back more than what it is under
static void test_server_window_open (void) {

	// a response whose window stays closed waits longer than this test
	server_test_send_timeout = TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS * test_time_scale ();

	ServerTest *server = server_test_start (NULL);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 closed = 0;
	const u32 small = SERVER_TEST_WINDOW_SMALL;
	const u32 opened = HTTP2_WINDOW_DEFAULT_SIZE;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, &setting, &closed, 1);

	http2_client_request (&client, 1, "GET", "/http2/large", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	server_test_window_body (&client, &response, 0);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);

	http2_client_send_settings (&client, &setting, &small, 1);
	server_test_window_body (&client, &response, SERVER_TEST_WINDOW_SMALL);

	http2_client_send_settings (&client, &setting, &closed, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_WINDOW_UNDER);
	server_test_window_body (&client, &response, SERVER_TEST_WINDOW_SMALL);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_WINDOW_OVER);
	server_test_window_body (&client, &response, SERVER_TEST_WINDOW_SMALL + 1);

	// the rest of the response, with nothing lost
	client.auto_window = true;
	http2_client_send_settings (&client, &setting, &opened, 1);

	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));
	test_check_false (response.reset);
	test_check_true (response.body_size == SERVER_TEST_LARGE_SIZE);
	test_check_true (server_test_body_check (response.body, response.body_size));
	http2_client_response_end (&response);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client that keeps no dynamic table: the first header block tells that its table is empty before its fields
// (RFC 7541 section 4.2), and the ones that follow neither open it again nor use a field that it does not have
static void test_server_table_empty (void) {

	ServerTest *server = server_test_start (NULL);

	const u16 setting = HTTP2_SETTING_HEADER_TABLE_SIZE;
	const u32 empty = 0;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, &setting, &empty, 1);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/ok", &response);
	server_test_check_ok (&response);
	test_check_true (response.block_size > 0);
	http2_client_response_end (&response);

	// the bytes of the last block stay in the client
	test_check_unsigned_eq (client.block[0], SERVER_TEST_TABLE_EMPTY, NULL);

	// the decoder has no table since that block: a field of a dynamic table can not be decoded
	http2_client_get (&client, 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check_true ((client.block[0] & SERVER_TEST_TABLE_UPDATE_MASK) != SERVER_TEST_TABLE_EMPTY);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// what ends with a time never ends before it: a slow machine only makes it longer
static void server_test_check_lasted (const double started, const unsigned int milliseconds) {

	const double lasted = (test_wait_now () - started) * (double) SERVER_TEST_MILLISECONDS;

	test_check_true (lasted >= (double) (milliseconds - (milliseconds / SERVER_TEST_LASTED_PARTS)));

}

// a client that reads its connection and never opens the window of a stream: its response has the time to send
// to leave, and then only its stream ends, with the error of a response that was cut. Its connection goes on
static void test_server_window_timeout (void) {

	const unsigned int timeout = test_milliseconds (SERVER_TEST_CUT_TIMEOUT);

	server_test_send_timeout = timeout;

	ServerTest *server = server_test_start (NULL);

	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 small = SERVER_TEST_WINDOW_SMALL;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, &setting, &small, 1);

	const double started = test_wait_now ();

	http2_client_request (&client, 1, "GET", "/http2/large", NULL, 0, true);

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (
		http2_hpack_decode (client.decoder, frame.payload, frame.header.length, 0, NULL, NULL), HTTP2_HPACK_ERROR_NONE, NULL
	);
	http2_client_frame_delete (&frame);

	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);
	test_check_unsigned_eq (frame.header.length, SERVER_TEST_WINDOW_SMALL, NULL);
	http2_client_frame_delete (&frame);

	// the connection is read, and its stream ends when its response had its whole time
	server_test_check_ping (&client);

	http2_client_expect_reset (&client, 1, HTTP2_ERROR_CANCEL);
	server_test_check_lasted (started, timeout);

	// no GOAWAY follows it, and the next stream is answered
	Http2TestResponse response;
	http2_client_get (&client, 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check_true (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET));

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_timeout_streams == 1);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// the response of a request with a body is that body
static void server_test_check_echo (
	Http2TestClient *client, const u32 stream_id, const char *body, const size_t size
) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check_true (http2_client_collect (client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));

	test_check_false (response.reset);
	test_check_true (response.ended);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);

	test_check_true (response.body_size == size);
	test_check_true (!size || !memcmp (response.body, body, size));

	http2_client_response_end (&response);

}

// the body of a request arrives in DATA frames and reaches its handler whole: one that fits in a frame, one
// that says no length, and one larger than the window of its stream, that the cerver opens as it takes its bytes
static void server_test_echo_path (const char *path) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	char *large = (char *) malloc (SERVER_TEST_LARGE_SIZE);
	test_check_ptr (large);
	server_test_body_fill (large, SERVER_TEST_LARGE_SIZE);

	const Http2TestField length[] = { { "content-length", "22" } };
	http2_client_request (&client, 1, "POST", path, length, 1, false);
	http2_client_send_data (&client, 1, server_test_piece, sizeof (server_test_piece) - 1, true);
	server_test_check_echo (&client, 1, server_test_piece, sizeof (server_test_piece) - 1);

	http2_client_request (&client, 3, "POST", path, NULL, 0, false);
	http2_client_send_data (&client, 3, server_test_piece, sizeof (server_test_piece) - 1, true);
	server_test_check_echo (&client, 3, server_test_piece, sizeof (server_test_piece) - 1);

	http2_client_request (&client, 5, "POST", path, NULL, 0, false);
	http2_client_send_data (&client, 5, large, SERVER_TEST_LARGE_SIZE, true);
	server_test_check_echo (&client, 5, large, SERVER_TEST_LARGE_SIZE);

	// the window of the stream was given back while its body arrived
	test_check_true (client.n_stream_updates > 0);

	// a body that ends with an empty frame
	http2_client_request (&client, 7, "POST", path, NULL, 0, false);
	http2_client_send_data (&client, 7, server_test_piece, sizeof (server_test_piece) - 1, false);
	http2_client_send_data (&client, 7, NULL, 0, true);
	server_test_check_echo (&client, 7, server_test_piece, sizeof (server_test_piece) - 1);

	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	free (large);

	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_echo (void) {

	server_test_echo_path ("/http2/echo");

}

static void test_server_echo_pool (void) {

	server_test_echo_path ("/http2/echo/pool");

}

// a client that sends more than the window of a stream in a frame, without waiting for it: the stream is reset
// and its connection goes on (RFC 9113 section 6.9.1). A frame of exactly the window is taken
static void test_server_body_window (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.initial_window_size = SERVER_TEST_HOLD_WINDOW;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	char *body = (char *) malloc (SERVER_TEST_HOLD_WINDOW + 1);
	test_check_ptr (body);
	server_test_body_fill (body, SERVER_TEST_HOLD_WINDOW + 1);

	http2_client_request (&client, 1, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 1, body, SERVER_TEST_HOLD_WINDOW + 1);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_FLOW_CONTROL_ERROR);

	server_test_check_ping (&client);

	http2_client_request (&client, 3, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_frame (
		&client, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_END_STREAM, 3, body, SERVER_TEST_HOLD_WINDOW
	);
	server_test_check_echo (&client, 3, body, SERVER_TEST_HOLD_WINDOW);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	free (body);

	http2_client_close (&client);

	server_test_stop (server);

}

// sends a DATA frame with one byte of a body and its padding, that takes from the windows with all its bytes
static void server_test_padded_send (Http2TestClient *client, const u32 stream_id, const char byte, const bool end) {

	u8 payload[SERVER_TEST_PADDED_FRAME] = { 0 };
	payload[0] = SERVER_TEST_PADDED_PADDING;
	payload[1] = (u8) byte;

	http2_client_send_frame (
		client, HTTP2_FRAME_TYPE_DATA, (u8) (HTTP2_FRAME_FLAG_PADDED | (end ? HTTP2_FRAME_FLAG_END_STREAM : 0)),
		stream_id, payload, sizeof (payload)
	);

	client->send_window -= (i64) sizeof (payload);
	client->stream_windows[stream_id] -= (i64) sizeof (payload);

}

// the padding of the frames of a body takes from the window of its stream and goes back to it with the bytes
// of the body: a client whose padding is more than the whole window never finds it closed
static void test_server_body_padded (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.initial_window_size = SERVER_TEST_HOLD_WINDOW;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	char body[SERVER_TEST_PADDED_FRAMES];
	server_test_body_fill (body, sizeof (body));

	http2_client_request (&client, 1, "POST", "/http2/echo", NULL, 0, false);

	for (size_t index = 0; index < sizeof (body); index++) {
		// what the cerver gave back for the frames that it took comes before the answer to a PING
		if (client.stream_windows[1] < SERVER_TEST_PADDED_FRAME) server_test_check_ping (&client);
		test_check_true (client.stream_windows[1] >= SERVER_TEST_PADDED_FRAME);

		server_test_padded_send (&client, 1, body[index], index == (sizeof (body) - 1));
	}

	server_test_check_echo (&client, 1, body, sizeof (body));

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// the window of a stream that its client filled opens again, nothing else arrives before
static void server_test_window_wait (Http2TestClient *client, const u32 stream_id) {

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());
	while ((client->stream_windows[stream_id] <= 0) && (test_wait_now () < deadline)) {
		test_check_true (http2_client_quiet (client, SERVER_TEST_HOLD_QUIET));
		test_check_false (client->closed);
	}

	test_check_true (client->stream_windows[stream_id] > 0);

}

// a stream has no Connection header: the response that is written before a verdict that rejects ends its stream,
// and its connection takes the next request
static void test_server_verdict_answered (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const unsigned int deferred = __atomic_load_n (&server_test_deferred_count, __ATOMIC_SEQ_CST);

	http2_client_request (&client, 1, "GET", "/http2/verdict", NULL, 0, true);

	test_check_unsigned_eq (
		test_wait_counter (&server_test_deferred_count, deferred + 1, TEST_WAIT_SECONDS), deferred + 1, NULL
	);

	CerverHttpContext *context = __atomic_load_n (&server_test_deferred_context, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (
		cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_BAD_REQUEST), 0, NULL
	);
	test_check_unsigned_eq (cerver_http_context_authentication_complete (context, false), 0, NULL);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	test_check_false (response.reset);
	test_check_unsigned_eq (response.status, HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_null_ptr (http2_client_response_field (&response, "connection"));
	http2_client_response_end (&response);

	http2_client_get (&client, 3, "/http2/ok", &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);

	server_test_stop (server);

}

// the body of a request that waits for the verdict of its authentication is kept, and its window with it: its
// client fills it and gets it back once the verdict is given, so a body larger than the window arrives whole
static void test_server_body_verdict (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	char *body = (char *) malloc (SERVER_TEST_LARGE_SIZE);
	test_check_ptr (body);
	server_test_body_fill (body, SERVER_TEST_LARGE_SIZE);

	const unsigned int deferred = __atomic_load_n (&server_test_deferred_count, __ATOMIC_SEQ_CST);

	http2_client_request (&client, 1, "POST", "/http2/verdict/echo", NULL, 0, false);

	test_check_unsigned_eq (
		test_wait_counter (&server_test_deferred_count, deferred + 1, TEST_WAIT_SECONDS), deferred + 1, NULL
	);

	const size_t window = (size_t) client.stream_windows[1];
	http2_client_send_data (&client, 1, body, window, false);

	// the loop returned from the handler and took all the bytes: none of them went back
	server_test_check_ping (&client);
	test_check_unsigned_eq (client.n_stream_updates, 0, NULL);

	CerverHttpContext *context = __atomic_load_n (&server_test_deferred_context, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (cerver_http_context_authentication_complete (context, true), 0, NULL);

	server_test_window_wait (&client, 1);

	http2_client_send_data (&client, 1, body + window, SERVER_TEST_LARGE_SIZE - window, true);
	server_test_check_echo (&client, 1, body, SERVER_TEST_LARGE_SIZE);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);

	free (body);

	http2_client_close (&client);

	server_test_stop (server);

}

// a request that expects to be told before it sends its body gets an interim head in its stream, that does not
// end it, and then its response
static void server_test_expect_path (const char *path) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const Http2TestField expect[] = { { "expect", "100-continue" }, { "content-length", "22" } };
	http2_client_request (&client, 1, "POST", path, expect, 2, false);
	http2_client_send_data (&client, 1, server_test_piece, sizeof (server_test_piece) - 1, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));

	test_check_false (response.reset);
	test_check_true (response.ended);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);

	// the interim head, the one of the response, and its body
	test_check_true (response.n_recorded >= 3);
	test_check_true (response.types[0] == HTTP2_FRAME_TYPE_HEADERS);
	test_check_true (!(response.flags[0] & HTTP2_FRAME_FLAG_END_STREAM));
	test_check_true (response.types[1] == HTTP2_FRAME_TYPE_HEADERS);

	test_check_true (response.body_size == (sizeof (server_test_piece) - 1));
	test_check_true (!memcmp (response.body, server_test_piece, response.body_size));

	http2_client_response_end (&response);

	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_expect (void) {

	server_test_expect_path ("/http2/echo");

}

static void test_server_expect_pool (void) {

	server_test_expect_path ("/http2/echo/pool");

}

// writes the body of a form with one text field whose value has a size: whole, or cut inside its value
// returns its bytes
static size_t server_test_form_write (char *body, const size_t value_size, const bool whole) {

	const size_t head_size = sizeof (server_test_form_head) - 1;
	const size_t end_size = sizeof (server_test_form_end) - 1;

	test_check_true ((head_size + value_size + end_size) <= SERVER_TEST_FORM_SIZE);

	(void) memcpy (body, server_test_form_head, head_size);
	(void) memset (body + head_size, SERVER_TEST_FORM_LETTER, value_size);

	if (whole) (void) memcpy (body + head_size + value_size, server_test_form_end, end_size);

	return head_size + value_size + (whole ? end_size : 0);

}

// opens a stream with a form and sends it: whole, or only the first bytes of the value of its field
static void server_test_form_send (
	Http2TestClient *client, const u32 stream_id, const size_t value_size, const bool whole
) {

	char body[SERVER_TEST_FORM_SIZE];
	const size_t size = server_test_form_write (body, value_size, whole);

	const Http2TestField fields[] = { { "content-type", server_test_form_type } };
	http2_client_request (client, stream_id, "POST", "/http2/ok", fields, 1, false);

	http2_client_send_data (client, stream_id, body, size, whole);

}

// the text of the parts of a form is kept in memory, in the arena of its request: in a stream of HTTP/2 it has
// the limit of the cerver for the bodies of a connection, and the form that passes it is answered with 413
static void test_server_form_limit (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_buffered_size = SERVER_TEST_BUFFERED_SIZE;

	ServerTest *server = server_test_start (&settings);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Http2TestResponse response;

	server_test_form_send (&client, 1, SERVER_TEST_FORM_LARGE, false);

	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_TOO_LARGE, NULL);
	http2_client_response_end (&response);

	http2_client_expect_reset (&client, 1, HTTP2_ERROR_NO_ERROR);

	// a form under the limit is taken
	server_test_form_send (&client, 3, SERVER_TEST_FORM_SMALL, true);

	http2_client_response_init (&response, 3);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	http2_client_response_end (&response);

	server_test_check_ping (&client);

	// only the last request reached its handler
	test_check_unsigned_eq (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST), handled + 1, NULL);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// the body of a request of HTTP/2 that is kept in memory has the limit of the cerver for the ones of a
// connection: one that says a larger length is answered with 413 before it is received, also when it expects to
// be told to send it; one that says no length is answered when its bytes pass the limit; and the connection goes on
static void test_server_buffered_limit (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_buffered_size = SERVER_TEST_BUFFERED_SIZE;

	ServerTest *server = server_test_start (&settings);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	char *large = (char *) malloc (SERVER_TEST_LARGE_SIZE);
	test_check_ptr (large);
	server_test_body_fill (large, SERVER_TEST_LARGE_SIZE);

	Http2TestResponse response;

	// a length over the limit
	const Http2TestField length[] = { { "content-length", "4096" } };
	http2_client_request (&client, 1, "POST", "/http2/echo", length, 1, false);

	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_TOO_LARGE, NULL);
	http2_client_response_end (&response);

	// its client is told to stop sending a request that was answered before it ended (RFC 9113 section 8.1.1)
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_NO_ERROR);

	// the same one, that waits to be told: it never is
	const Http2TestField expect[] = { { "expect", "100-continue" }, { "content-length", "4096" } };
	http2_client_request (&client, 3, "POST", "/http2/echo", expect, 2, false);

	http2_client_response_init (&response, 3);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_TOO_LARGE, NULL);
	test_check_true (response.types[0] == HTTP2_FRAME_TYPE_HEADERS);
	test_check_true (response.n_recorded < 3 || response.types[1] != HTTP2_FRAME_TYPE_HEADERS);
	http2_client_response_end (&response);

	http2_client_expect_reset (&client, 3, HTTP2_ERROR_NO_ERROR);

	// a body without a length, that passes the limit as it arrives
	http2_client_request (&client, 5, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 5, large, SERVER_TEST_BUFFERED_SIZE * 2);

	http2_client_response_init (&response, 5);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_TOO_LARGE, NULL);
	http2_client_response_end (&response);

	http2_client_expect_reset (&client, 5, HTTP2_ERROR_NO_ERROR);

	// a body under the limit is taken
	http2_client_request (&client, 7, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_data (&client, 7, server_test_piece, sizeof (server_test_piece) - 1, true);
	server_test_check_echo (&client, 7, server_test_piece, sizeof (server_test_piece) - 1);

	server_test_check_ping (&client);

	// only the last request reached its handler
	test_check_unsigned_eq (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST), handled + 1, NULL);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	free (large);

	http2_client_close (&client);

	server_test_stop (server);

}

// opens a stream with a body of a length and sends its first bytes
static void server_test_hold_open (
	Http2TestClient *client, const u32 stream_id, const char *length, const char *body
) {

	const Http2TestField fields[] = { { "content-length", length } };
	http2_client_request (client, stream_id, "POST", "/http2/echo", fields, 1, false);

	http2_client_send_data (client, stream_id, body, SERVER_TEST_HOLD_PART, false);

}

// what the client can still send in a stream gets to a size, and it stays there while the cerver says nothing
static void server_test_hold_window (Http2TestClient *client, const u32 stream_id, const i64 size) {

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());
	do {
		test_check_true (http2_client_quiet (client, SERVER_TEST_HOLD_QUIET));
	} while ((client->stream_windows[stream_id] != size) && (test_wait_now () < deadline));

	test_check_true (client->stream_windows[stream_id] == size);

}

// sends the rest of a body and takes it back
static void server_test_hold_finish (
	Http2TestClient *client, const u32 stream_id, const char *body, const size_t sent, const size_t size
) {

	http2_client_send_data (client, stream_id, body + sent, size - sent, true);

	server_test_check_echo (client, stream_id, body, size);

}

// the bodies of the streams of a connection that are kept in memory have a limit together: over it only the
// oldest stream that still sends its body gets its window back, the others get theirs when the connection keeps
// less (a body ended and its request left, or its stream was reset), and what a stream that ended kept is not
// counted anymore: a connection never keeps a body of the largest size for each one of its streams
static void test_server_buffered_hold (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.initial_window_size = SERVER_TEST_HOLD_WINDOW;
	settings.max_buffered_size = SERVER_TEST_HOLD_LIMIT;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	char *body = (char *) malloc (SERVER_TEST_HOLD_SMALL);
	test_check_ptr (body);
	server_test_body_fill (body, SERVER_TEST_HOLD_SMALL);

	const i64 whole = (i64) SERVER_TEST_HOLD_WINDOW;
	const i64 held = whole - (i64) SERVER_TEST_HOLD_PART;

	// the first two streams, under the limit
	server_test_hold_open (&client, 1, "3000", body);
	server_test_hold_open (&client, 3, "3000", body);
	server_test_hold_window (&client, 1, whole);
	test_check_true (client.stream_windows[3] == whole);

	// the next ones pass it: what they sent is not given back
	server_test_hold_open (&client, 5, "3000", body);
	server_test_hold_open (&client, 7, "3000", body);
	server_test_hold_open (&client, 9, "3000", body);
	server_test_hold_window (&client, 5, held);
	test_check_true (client.stream_windows[7] == held);
	test_check_true (client.stream_windows[9] == held);

	// their client resets the first two: the connection still keeps as much as its limit, and the oldest one
	// that is left goes on over it
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 3, HTTP2_ERROR_CANCEL);
	server_test_hold_window (&client, 5, whole);
	test_check_true (client.stream_windows[7] == held);
	test_check_true (client.stream_windows[9] == held);

	// it ends and its request leaves: the two that are left are under the limit
	server_test_hold_finish (&client, 5, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);
	server_test_hold_window (&client, 7, whole);
	test_check_true (client.stream_windows[9] == whole);

	server_test_hold_finish (&client, 7, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);
	server_test_hold_finish (&client, 9, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);

	// nothing is counted of the streams that ended: two bodies fit again
	server_test_hold_open (&client, 11, "3000", body);
	server_test_hold_open (&client, 13, "3000", body);
	server_test_hold_window (&client, 11, whole);
	test_check_true (client.stream_windows[13] == whole);

	server_test_hold_finish (&client, 11, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);
	server_test_hold_finish (&client, 13, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);

	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	free (body);

	http2_client_close (&client);

	server_test_stop (server);

}

// the text of the forms of the streams of a connection counts with their bodies: three forms that still send
// the value of a field keep more than the limit, so a stream that comes after them does not get its window
// back until they leave, and nothing is counted of them once they did
static void test_server_form_hold (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.initial_window_size = SERVER_TEST_HOLD_WINDOW;
	settings.max_buffered_size = SERVER_TEST_HOLD_LIMIT;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	char *body = (char *) malloc (SERVER_TEST_HOLD_SMALL);
	test_check_ptr (body);
	server_test_body_fill (body, SERVER_TEST_HOLD_SMALL);

	const i64 whole = (i64) SERVER_TEST_HOLD_WINDOW;
	const i64 held = whole - (i64) SERVER_TEST_HOLD_PART;

	// each form is under the limit, and the oldest one always gets its window back
	server_test_form_send (&client, 1, SERVER_TEST_FORM_PART, false);
	server_test_form_send (&client, 3, SERVER_TEST_FORM_PART, false);
	server_test_form_send (&client, 5, SERVER_TEST_FORM_PART, false);
	server_test_hold_window (&client, 1, whole);

	// a body that alone is under the limit: with the forms the connection keeps more
	server_test_hold_open (&client, 7, "3000", body);
	server_test_hold_window (&client, 7, held);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 3, HTTP2_ERROR_CANCEL);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 5, HTTP2_ERROR_CANCEL);
	server_test_hold_window (&client, 7, whole);

	server_test_hold_finish (&client, 7, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);

	// nothing is counted of the forms that left: two bodies fit again
	server_test_hold_open (&client, 9, "3000", body);
	server_test_hold_open (&client, 11, "3000", body);
	server_test_hold_window (&client, 9, whole);
	test_check_true (client.stream_windows[11] == whole);

	server_test_hold_finish (&client, 9, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);
	server_test_hold_finish (&client, 11, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);

	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	free (body);

	http2_client_close (&client);

	server_test_stop (server);

}

// the memory of the body of a request goes back when its handler ends, not when its client took its whole
// response: a client that reads a response slowly does not hold back the bodies of the other streams
static void test_server_buffered_release (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.initial_window_size = SERVER_TEST_HOLD_WINDOW;
	settings.max_buffered_size = SERVER_TEST_HOLD_LIMIT;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// the client takes less of a response than what the first one has
	const u16 setting = HTTP2_SETTING_INITIAL_WINDOW_SIZE;
	const u32 value = SERVER_TEST_BUFFERED_SIZE;
	http2_client_send_settings (&client, &setting, &value, 1);

	char *body = (char *) malloc (SERVER_TEST_HOLD_SMALL);
	test_check_ptr (body);
	server_test_body_fill (body, SERVER_TEST_HOLD_SMALL);

	const i64 whole = (i64) SERVER_TEST_HOLD_WINDOW;
	const i64 held = whole - (i64) SERVER_TEST_HOLD_PART;

	// with the three bodies the connection keeps as much as its limit: the last one is held back
	server_test_hold_open (&client, 1, "3000", body);
	server_test_hold_open (&client, 3, "3000", body);
	server_test_hold_open (&client, 5, "3000", body);
	server_test_hold_window (&client, 1, whole);
	test_check_true (client.stream_windows[3] == whole);
	test_check_true (client.stream_windows[5] == held);

	// the first request ends and its handler runs: its response waits for the window of its client
	http2_client_send_data (
		&client, 1, body + SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL - SERVER_TEST_HOLD_PART, true
	);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_false (http2_client_collect (&client, &response, 1, SERVER_TEST_HOLD_QUIET));
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_OK, NULL);
	test_check_false (response.ended);

	// its body is not kept anymore: the last one goes on
	test_check_true (client.stream_windows[5] == whole);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_HOLD_SMALL);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));
	test_check_true (response.body_size == SERVER_TEST_HOLD_SMALL);
	test_check_true (!memcmp (response.body, body, SERVER_TEST_HOLD_SMALL));
	http2_client_response_end (&response);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, SERVER_TEST_HOLD_SMALL);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 5, SERVER_TEST_HOLD_SMALL);

	server_test_hold_finish (&client, 3, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);
	server_test_hold_finish (&client, 5, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);

	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	free (body);

	http2_client_close (&client);

	server_test_stop (server);

}

// a stream whose window is held back is not idle, however long the streams before it take: its client can not
// send its body, so the time that a read waits for it does not run, and it goes on when it gets its window
static void test_server_buffered_idle (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.initial_window_size = SERVER_TEST_HOLD_WINDOW;
	settings.max_buffered_size = SERVER_TEST_HOLD_LIMIT;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	char *body = (char *) malloc (SERVER_TEST_HOLD_SMALL);
	test_check_ptr (body);
	server_test_body_fill (body, SERVER_TEST_HOLD_SMALL);

	const i64 whole = (i64) SERVER_TEST_HOLD_WINDOW;
	const i64 held = whole - (i64) SERVER_TEST_HOLD_PART;

	server_test_hold_open (&client, 1, "3000", body);
	server_test_hold_open (&client, 3, "3000", body);
	server_test_hold_open (&client, 5, "3000", body);
	server_test_hold_window (&client, 5, held);

	// the first two send a byte in each second, for longer than a read waits: the last one can send nothing
	size_t sent = SERVER_TEST_HOLD_PART;
	for (unsigned int round = 0; round < SERVER_TEST_HOLD_ROUNDS; round++) {
		http2_client_send_data (&client, 1, body + sent, 1, false);
		http2_client_send_data (&client, 3, body + sent, 1, false);
		sent += 1;

		test_check_true (http2_client_quiet (&client, SERVER_TEST_MILLISECONDS));
	}

	test_check_true (client.stream_windows[5] == held);

	server_test_hold_finish (&client, 1, body, sent, SERVER_TEST_HOLD_SMALL);
	server_test_hold_window (&client, 5, whole);

	server_test_hold_finish (&client, 3, body, sent, SERVER_TEST_HOLD_SMALL);
	server_test_hold_finish (&client, 5, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);

	server_test_check_ping (&client);

	free (body);

	http2_client_close (&client);

	server_test_stop (server);

}

// a stream that was held back is late again since it gets its window: one whose client then sends nothing is
// answered with 408 when the time that a read waits ends, not when the one of a whole request does
static void test_server_buffered_late (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.initial_window_size = SERVER_TEST_HOLD_WINDOW;
	settings.max_buffered_size = SERVER_TEST_HOLD_LIMIT;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	char *body = (char *) malloc (SERVER_TEST_HOLD_SMALL);
	test_check_ptr (body);
	server_test_body_fill (body, SERVER_TEST_HOLD_SMALL);

	const i64 whole = (i64) SERVER_TEST_HOLD_WINDOW;
	const i64 held = whole - (i64) SERVER_TEST_HOLD_PART;

	server_test_hold_open (&client, 1, "3000", body);
	server_test_hold_open (&client, 3, "3000", body);
	server_test_hold_open (&client, 5, "3000", body);
	server_test_hold_window (&client, 5, held);

	// the streams before it end, and it gets its window
	server_test_hold_finish (&client, 1, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);
	server_test_hold_finish (&client, 3, body, SERVER_TEST_HOLD_PART, SERVER_TEST_HOLD_SMALL);
	server_test_hold_window (&client, 5, whole);

	Http2TestResponse response;
	http2_client_response_init (&response, 5);
	test_check_true (http2_client_collect (&client, &response, 1, SERVER_TEST_LATE_WAIT));
	test_check_false (response.reset);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_TIMEOUT, NULL);
	http2_client_response_end (&response);

	// its client is told to stop sending its body
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_NO_ERROR);

	server_test_check_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	free (body);

	http2_client_close (&client);

	server_test_stop (server);

}

// a header block in a stream that already has its request never starts another one (RFC 9113 section 8.1): it
// is its trailers when it ends the stream, and its handler runs once
static void test_server_trailers (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const Http2TestField trailers[] = { { "x-checksum", "abc" } };

	// trailers that end the stream after its body
	http2_client_request (&client, 1, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_data (&client, 1, server_test_piece, sizeof (server_test_piece) - 1, false);
	http2_client_send_headers (&client, 1, trailers, 1, true);
	server_test_check_echo (&client, 1, server_test_piece, sizeof (server_test_piece) - 1);

	// a block that does not end its stream is not trailers
	http2_client_request (&client, 3, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_data (&client, 3, server_test_piece, sizeof (server_test_piece) - 1, false);
	http2_client_send_headers (&client, 3, trailers, 1, false);
	http2_client_expect_reset (&client, 3, HTTP2_ERROR_PROTOCOL_ERROR);

	// a pseudo-header is never a trailer
	const Http2TestField pseudo[] = { { ":path", "/http2/echo" } };
	http2_client_request (&client, 5, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_headers (&client, 5, pseudo, 1, true);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_PROTOCOL_ERROR);

	server_test_check_ping (&client);

	// only the first request was complete
	test_check_unsigned_eq (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST), handled + 1, NULL);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	// a block of a stream that the cerver reset can be late: it is dropped, and its connection goes on
	http2_client_send_headers (&client, 3, trailers, 1, true);
	server_test_check_ping (&client);

	// a block of a stream that ended whole, its request and its response, is an error of the connection
	// (RFC 9113 section 5.1)
	http2_client_send_headers (&client, 1, trailers, 1, true);
	server_test_check_goaway (&client, HTTP2_ERROR_STREAM_CLOSED);

	http2_client_close (&client);

	server_test_stop (server);

}

// the frames of a stream that ended are answered by how it ended (RFC 9113 section 5.1): the ones of a stream
// that its client reset, or that ended whole, are errors of the stream; the ones of a stream that the cerver
// reset can have been sent before its client knew, and are dropped
static void test_server_closed_frames (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// a stream that its client resets while its request is read, and then sends more of it
	http2_client_request (&client, 1, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 1, server_test_piece, sizeof (server_test_piece) - 1);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_STREAM_CLOSED);

	// a stream that ended whole, and then gets bytes
	Http2TestResponse response;
	http2_client_get (&client, 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 3, server_test_piece, sizeof (server_test_piece) - 1);
	http2_client_expect_reset (&client, 3, HTTP2_ERROR_STREAM_CLOSED);

	// a stream that the cerver reset: the bytes that its client had already sent are dropped without an answer
	const Http2TestField more[] = { { "content-length", "4" } };
	http2_client_request (&client, 5, "POST", "/http2/echo", more, 1, false);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 5, server_test_piece, sizeof (server_test_piece) - 1);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_PROTOCOL_ERROR);

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 5, server_test_piece, sizeof (server_test_piece) - 1);

	// the next frame is the answer to the PING: nothing came for the bytes that were dropped
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_PING_SIZE);

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_PING);
	http2_client_frame_delete (&frame);

	test_check_unsigned_eq (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST), handled + 1, NULL);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a body with more or less bytes than its request said is malformed (RFC 9113 section 8.1.1): its stream is
// reset and its handler never runs
static void test_server_body_length (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const Http2TestField more[] = { { "content-length", "4" } };
	http2_client_request (&client, 1, "POST", "/http2/echo", more, 1, false);
	http2_client_send_data (&client, 1, server_test_piece, sizeof (server_test_piece) - 1, true);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_PROTOCOL_ERROR);

	const Http2TestField less[] = { { "content-length", "64" } };
	http2_client_request (&client, 3, "POST", "/http2/echo", less, 1, false);
	http2_client_send_data (&client, 3, server_test_piece, sizeof (server_test_piece) - 1, true);
	http2_client_expect_reset (&client, 3, HTTP2_ERROR_PROTOCOL_ERROR);

	server_test_check_ping (&client);

	test_check_unsigned_eq (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST), handled, NULL);

	http2_client_close (&client);

	server_test_stop (server);

}

// trailers that end a stream before all the bytes that its request said: the request is malformed and its handler
// never runs
static void test_server_trailers_short (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const Http2TestField length[] = { { "content-length", "64" } };
	const Http2TestField trailers[] = { { "x-checksum", "abc" } };

	http2_client_request (&client, 1, "POST", "/http2/echo", length, 1, false);
	http2_client_send_data (&client, 1, server_test_piece, sizeof (server_test_piece) - 1, false);
	http2_client_send_headers (&client, 1, trailers, 1, true);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_PROTOCOL_ERROR);

	server_test_expect_ping (&client);

	test_check_unsigned_eq (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST), handled, NULL);

	http2_client_close (&client);

	server_test_stop (server);

}

// the trailers of a stream that its client reset are an error of the stream, and its connection goes on
static void test_server_trailers_reset (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const Http2TestField trailers[] = { { "x-checksum", "abc" } };

	http2_client_request (&client, 1, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	http2_client_send_headers (&client, 1, trailers, 1, true);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_STREAM_CLOSED);

	Http2TestResponse response;
	http2_client_get (&client, 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a stream that was reset while a thread has its request: the connection goes on, and nothing of the stream is
// sent when its handler ends
static void server_test_held_dropped (Http2TestClient *client, const u32 next_id) {

	server_test_expect_ping (client);

	server_test_held_release (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST));

	// a frame of any other stream fails here
	Http2TestResponse response;
	http2_client_get (client, next_id, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	server_test_expect_ping (client);

}

// a stream whose client already ended it gets more frames while its handler runs: they are an error of the stream
// (RFC 9113 section 5.1), and its response is never sent
static void test_server_held_frames (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");
	http2_client_send_data (&client, 1, server_test_piece, sizeof (server_test_piece) - 1, false);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_STREAM_CLOSED);
	server_test_held_dropped (&client, 3);

	const Http2TestField trailers[] = { { "x-checksum", "abc" } };

	server_test_held_request (&client, 5, "/http2/held");
	http2_client_send_headers (&client, 5, trailers, 1, true);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_STREAM_CLOSED);
	server_test_held_dropped (&client, 7);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 2);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a WINDOW_UPDATE frame that is an error of its stream: only the stream ends (RFC 9113 sections 6.9 and 6.9.1)
static void server_test_held_update (const u32 increment, const u32 error) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, increment);
	http2_client_expect_reset (&client, 1, error);
	server_test_held_dropped (&client, 3);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 1);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// an increment of nothing
static void test_server_update_zero (void) {

	server_test_held_update (0, HTTP2_ERROR_PROTOCOL_ERROR);

}

// an increment that takes the window of the stream over its largest size
static void test_server_update_overflow (void) {

	server_test_held_update (HTTP2_WINDOW_MAX_SIZE, HTTP2_ERROR_FLOW_CONTROL_ERROR);

}

// a stream that the cerver reset is not reset again by the frames that its client sent before it knew (RFC 9113
// section 5.4.2)
static void test_server_update_repeated (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, 0);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, 0);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_PROTOCOL_ERROR);

	// a second reset would come before the answer of its PING frame
	server_test_held_dropped (&client, 3);

	// also when the memory of the stream went back
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, 0);
	server_test_expect_ping (&client);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_stream_errors == 1);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// the limit of the headers of a response is the one of its cerver in a stream too, and the next response is right
static void test_server_long_header (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Http2TestResponse response;

	http2_client_request (&client, 1, "GET", "/http2/headers/long", NULL, 0, true);
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_ptr (http2_client_response_field (&response, "x-long"));
	test_check_unsigned_eq (response.longest_value, SERVER_TEST_LONG_HEADER_SIZE, NULL);
	test_check_true (response.block_size >= SERVER_TEST_LONG_HEADER_SIZE);
	http2_client_response_end (&response);

	http2_client_request (&client, 3, "GET", "/http2/ok", NULL, 0, true);
	http2_client_response_init (&response, 3);
	test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

static unsigned int server_test_fields_count (
	const Http2TestResponse *response, const char *name, const char *value
) {

	unsigned int count = 0;

	for (unsigned int idx = 0; idx < response->n_fields; idx++) {
		if (!strcmp (response->names[idx], name)) {
			count += (!value || !strcmp (response->values[idx], value)) ? 1 : 0;
		}
	}

	return count;

}

// the length that a handler sets: the one of the body that is sent wins, compressed or not, and a response without its
// body keeps it
static void test_server_own_length (void) {

	static const struct { const char *method; const char *path; bool gzip; const char *length; } tests[] = {
		{ "GET", "/http2/bodies/200/wrong", false, NULL },
		{ "GET", "/http2/bodies/200/wrong", true, NULL },
		{ "GET", "/http2/bodies/304/length", false, "4" },
		{ "HEAD", "/http2/bodies/200/length", false, "4" },
		{ "GET", "/http2/bodies/200/length", false, "0" }
	};

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const Http2TestField asked[] = { { "accept-encoding", "gzip" } };

	for (unsigned int idx = 0; idx < (sizeof (tests) / sizeof (tests[0])); idx++) {
		const u32 stream = (idx * 2) + 1;
		const bool gzip = tests[idx].gzip && cerver_http_compression_available ();

		Http2TestResponse response;
		http2_client_request (&client, stream, tests[idx].method, tests[idx].path, asked, gzip ? 1 : 0, true);
		http2_client_response_init (&response, stream);
		test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));

		test_check_false (response.reset);
		test_check_true (response.ended);
		test_check_unsigned_eq (server_test_fields_count (&response, "content-encoding", "gzip"), gzip ? 1 : 0, NULL);

		// without a length of the test, it is the one of the body that arrived
		char length[SERVER_TEST_BODY_PATH_SIZE] = { 0 };
		(void) snprintf (length, sizeof (length), "%zu", response.body_size);

		test_check_unsigned_eq (server_test_fields_count (&response, "content-length", NULL), 1, NULL);
		test_check_str_eq (
			http2_client_response_field (&response, "content-length"),
			tests[idx].length ? tests[idx].length : length, NULL
		);

		if (tests[idx].length) test_check_unsigned_eq (response.body_size, 0, NULL);
		else test_check_true (gzip == (response.body_size < SERVER_TEST_WRONG_SIZE));

		http2_client_response_end (&response);
	}

	http2_client_close (&client);
	server_test_stop (server);

}

// the compressed body and its 304 say how they vary, with a weak entity tag instead of the one of the application
static void test_server_own_headers (void) {

	if (cerver_http_compression_available ()) {
		ServerTest *server = server_test_start (NULL);

		Http2TestClient client;
		http2_client_connect (&client, server->port);

		const Http2TestField asked[] = { { "accept-encoding", "gzip" }, { "if-none-match", "\"own-1\"" } };
		const unsigned int statuses[] = { HTTP_STATUS_OK, HTTP_STATUS_NOT_MODIFIED };

		for (unsigned int idx = 0; idx < 2; idx++) {
			const u32 stream = (idx * 2) + 1;

			Http2TestResponse response;
			http2_client_request (&client, stream, "GET", "/http2/headers/own", asked, idx + 1, true);
			http2_client_response_init (&response, stream);
			test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));

			test_check_unsigned_eq (response.status, statuses[idx], NULL);
			test_check_unsigned_eq (server_test_fields_count (&response, "vary", NULL), 2, NULL);
			test_check_unsigned_eq (server_test_fields_count (&response, "vary", "Cookie"), 1, NULL);
			test_check_unsigned_eq (server_test_fields_count (&response, "vary", "Accept-Encoding"), 1, NULL);
			test_check_unsigned_eq (server_test_fields_count (&response, "etag", NULL), 1, NULL);
			test_check_unsigned_eq (server_test_fields_count (&response, "etag", "W/\"own-1\""), 1, NULL);

			http2_client_response_end (&response);
		}

		http2_client_close (&client);
		server_test_stop (server);
	}

}

static ServerTest *server_test_start_streams (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_concurrent_streams = SERVER_TEST_OPEN_STREAMS;

	return server_test_start (&settings);

}

// the response of a stream whose handler was held, once it goes on
static void server_test_check_held (Http2TestClient *client, const u32 stream_id) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check_true (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
	server_test_check_ok (&response);
	http2_client_response_end (&response);

}

// a client with all the streams that it can have open opens one more: it is refused (RFC 9113 section 5.1.2),
// and there is a place for the next one when one of the others ends
static void test_server_max_streams (void) {

	ServerTest *server = server_test_start_streams ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// one in its handler, and one that still sends its request
	server_test_held_request (&client, 1, "/http2/held");
	http2_client_request (&client, 3, "POST", "/http2/echo", NULL, 0, false);

	http2_client_request (&client, 5, "GET", "/http2/ok", NULL, 0, true);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_REFUSED_STREAM);

	Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_refused_streams == 1);

	http2_client_send_data (&client, 3, server_test_piece, sizeof (server_test_piece) - 1, true);
	server_test_check_echo (&client, 3, server_test_piece, sizeof (server_test_piece) - 1);

	Http2TestResponse response;
	http2_client_get (&client, 7, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	server_test_held_release (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST));
	server_test_check_held (&client, 1);

	stats = server_test_stats (server);
	test_check_true (stats.n_refused_streams == 1);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// the place of a stream that ended is free, with its response sent or reset by its client: a connection serves
// more streams than the ones that it can have open at once
static void test_server_streams_reused (void) {

	ServerTest *server = server_test_start_streams ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u32 stream_id = 1;
	for (unsigned int index = 0; index < SERVER_TEST_REQUESTS; index++) {
		Http2TestResponse response;
		http2_client_get (&client, stream_id, "/http2/ok", &response);
		server_test_check_ok (&response);
		http2_client_response_end (&response);

		stream_id += 2;
	}

	// as many resets as places
	for (unsigned int index = 0; index < SERVER_TEST_OPEN_STREAMS; index++) {
		http2_client_request (&client, stream_id, "POST", "/http2/echo", NULL, 0, false);
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, HTTP2_ERROR_CANCEL);

		stream_id += 2;
	}

	// the resets were handled before the next stream
	server_test_expect_ping (&client);

	Http2TestResponse response;
	http2_client_get (&client, stream_id, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_refused_streams == 0);
	test_check_true (stats.n_reset_streams == SERVER_TEST_OPEN_STREAMS);

	http2_client_close (&client);

	server_test_stop (server);

}

// the frames that the client of a refused stream had already sent are dropped without an answer: only one
// RST_STREAM is sent, and the block of its trailers is decoded and does not end the connection
static void test_server_refused_frames (void) {

	ServerTest *server = server_test_start_streams ();

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");
	server_test_held_request (&client, 3, "/http2/held");

	http2_client_request (&client, 5, "POST", "/http2/echo", NULL, 0, false);
	http2_client_send_data (&client, 5, server_test_piece, sizeof (server_test_piece) - 1, false);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_REFUSED_STREAM);

	server_test_expect_ping (&client);

	const Http2TestField trailers[] = { { "x-checksum", "abc" } };
	http2_client_send_headers (&client, 5, trailers, 1, true);

	server_test_expect_ping (&client);

	// the two that were held
	server_test_held_release (handled + 1);

	Http2TestResponse responses[SERVER_TEST_OPEN_STREAMS];
	http2_client_response_init (&responses[0], 1);
	http2_client_response_init (&responses[1], 3);
	test_check_true (http2_client_collect (&client, responses, SERVER_TEST_OPEN_STREAMS, HTTP2_TEST_CLIENT_TIMEOUT));

	for (unsigned int index = 0; index < SERVER_TEST_OPEN_STREAMS; index++) {
		server_test_check_ok (&responses[index]);
		http2_client_response_end (&responses[index]);
	}

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_refused_streams == 1);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a client says once that it is leaving: the GOAWAY frames that follow ask for work and carry nothing
static void test_server_goaway_flood (void) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_control_frames = SERVER_TEST_CONTROL_FRAMES;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// without an open stream, the first one would end the connection
	server_test_held_request (&client, 1, "/http2/held");

	u8 goaway[HTTP2_FRAME_GOAWAY_MIN_SIZE];
	http2_frame_word_write (goaway, 0);
	http2_frame_word_write (goaway + HTTP2_FRAME_WORD_SIZE, HTTP2_ERROR_NO_ERROR);

	for (unsigned int index = 0; index < (SERVER_TEST_CONTROL_FRAMES * 2); index++) {
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_GOAWAY, 0, 0, goaway, HTTP2_FRAME_GOAWAY_MIN_SIZE);
	}

	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_abuse_connections == 1);

	server_test_held_release (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST));

	http2_client_close (&client);

	server_test_stop (server);

}

// a client that said that it is leaving opens no more streams: the ones that it opens are refused, and the ones
// that it had get their responses
static void test_server_client_leaves (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");

	u8 goaway[HTTP2_FRAME_GOAWAY_MIN_SIZE];
	http2_frame_word_write (goaway, 0);
	http2_frame_word_write (goaway + HTTP2_FRAME_WORD_SIZE, HTTP2_ERROR_NO_ERROR);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_GOAWAY, 0, 0, goaway, HTTP2_FRAME_GOAWAY_MIN_SIZE);

	http2_client_request (&client, 3, "GET", "/http2/ok", NULL, 0, true);
	http2_client_expect_reset (&client, 3, HTTP2_ERROR_REFUSED_STREAM);

	server_test_held_release (__atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST));
	server_test_check_held (&client, 1);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_refused_streams == 1);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);

	server_test_stop (server);

}

// a connection is idle since the end of its last request, never since the last frame of its client: one whose
// request takes more than the time that an idle connection is kept gets its response, and a whole time after it
static void test_server_idle_slow (void) {

	const unsigned int idle = SERVER_TEST_IDLE_MILLISECONDS * test_time_scale ();

	ServerTest *server = server_test_start_with (NULL, idle);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");

	// its handler runs for a time and a half
	const struct timespec held = {
		(time_t) ((idle + (idle / 2)) / SERVER_TEST_MILLISECONDS),
		(long) (((idle + (idle / 2)) % SERVER_TEST_MILLISECONDS) * SERVER_TEST_NANOSECONDS_PER_MILLISECOND)
	};
	(void) nanosleep (&held, NULL);

	const double started = test_wait_now ();

	server_test_held_release (handled);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	// the cerver tells that the connection ends, without an error, a whole time after the response
	http2_client_expect_goaway (&client, HTTP2_ERROR_NO_ERROR);
	server_test_check_lasted (started, idle);

	test_check_true (http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT));

	http2_client_close (&client);

	server_test_stop (server);

}

// the fields of a head of HTTP/1.1 that say how its message is sent, that HTTP/2 does not have, and the one that
// changes with the time
static bool server_test_field_differs (const char *name) {

	return !strcasecmp (name, "connection") || !strcasecmp (name, "keep-alive")
		|| !strcasecmp (name, "transfer-encoding") || !strcasecmp (name, "date");

}

// each field of a head of HTTP/1.1 is in the one of HTTP/2 with the same value, and that one has no others
static void server_test_same_head (char *head, const Http2TestResponse *response) {

	unsigned int fields = 0;

	char *saved = NULL;
	(void) strtok_r (head, "\r\n", &saved);

	for (char *line = strtok_r (NULL, "\r\n", &saved); line; line = strtok_r (NULL, "\r\n", &saved)) {
		char name[SERVER_TEST_LINE_SIZE] = { 0 };
		(void) snprintf (name, SERVER_TEST_LINE_SIZE, "%s", line);

		char *value = strstr (name, ": ");
		test_check_ptr (value);
		*value = '\0';
		value += strlen (": ");

		if (!server_test_field_differs (name)) {
			for (char *letter = name; *letter; letter++) *letter = (char) tolower ((unsigned char) *letter);

			const char *same = http2_client_response_field (response, name);
			if (!same || strcmp (same, value)) {
				(void) fprintf (stderr, "\t\t%s: %s in HTTP/1.1, %s in HTTP/2\n", name, value, same ? same : "nothing");
			}

			test_check_true (same && !strcmp (same, value));

			fields += 1;
		}
	}

	// the status is a field of HTTP/2
	unsigned int others = 0;
	for (unsigned int index = 0; index < response->n_fields; index++) {
		if (!server_test_field_differs (response->names[index]) && strcmp (response->names[index], server_test_status_name)) {
			others += 1;
		}
	}

	test_check_unsigned_eq (others, fields, NULL);

}

// the same request has the same head in the two versions of the protocol
static void test_server_same_heads (void) {

	server_test_file_create (SERVER_TEST_LARGE_SIZE);

	ServerTest *server = server_test_start (NULL);

	static const char *methods[] = { "GET", "HEAD", "POST" };
	static const char *paths[] = { "/http2/ok", "/http2/large", "/http2/empty", "/http2/pieces", "/http2/file", "/http2/none" };

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	u32 stream_id = 1;
	for (size_t method = 0; method < (sizeof (methods) / sizeof (methods[0])); method++) {
		for (size_t path = 0; path < (sizeof (paths) / sizeof (paths[0])); path++) {
			char request[SERVER_TEST_PLAIN_SIZE];
			const int length = snprintf (
				request, SERVER_TEST_PLAIN_SIZE,
				"%s %s HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
				methods[method], paths[path]
			);

			char head[RAW_RESPONSE_SIZE];
			const int fd = raw_connect (server->port);
			const int status = raw_request (fd, request, (size_t) length, head);
			(void) close (fd);

			const Http2TestField empty = { "content-length", "0" };
			http2_client_request (&client, stream_id, methods[method], paths[path], &empty, 1, true);

			Http2TestResponse response;
			http2_client_response_init (&response, stream_id);
			test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));

			test_check_false (response.reset);
			test_check_unsigned_eq (response.status, (unsigned int) status, NULL);
			server_test_same_head (head, &response);

			http2_client_response_end (&response);

			stream_id += 2;
		}
	}

	http2_client_close (&client);

	server_test_stop (server);

	(void) remove (server_test_file_name);

}

// a path without a route is answered in its stream as in HTTP/1.1, and the connection goes on
static void test_server_not_found (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/http2/none", &response);

	test_check_false (response.reset);
	test_check_true (response.ended);
	test_check_unsigned_eq (response.status, SERVER_TEST_STATUS_NOT_FOUND, NULL);

	http2_client_response_end (&response);

	server_test_check_ping (&client);

	http2_client_close (&client);

	server_test_stop (server);

}

// a cerver that stops tells its clients with a GOAWAY frame without an error
static void test_server_stop (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_check_ping (&client);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	server_test_check_goaway (&client, HTTP2_ERROR_NO_ERROR);

	http2_client_close (&client);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SERVER_TEST_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

// a cerver that stops while a stream is being handled lets it end, as the requests of its other connections:
// its client is told first, with a GOAWAY frame that refuses nothing and a PING; once it answers, the GOAWAY
// frame with the last stream leaves and the new ones are refused; the response arrives whole, and then the
// connection ends
static void test_server_stop_flight (void) {

	ServerTest *server = server_test_start (NULL);

	const unsigned int handled = __atomic_load_n (&server_test_handled, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_held_request (&client, 1, "/http2/held");

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY);
	test_check_unsigned_eq (http2_frame_word_read (frame.payload), SERVER_TEST_LAST_STREAM_NONE, NULL);
	test_check_unsigned_eq (http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE), HTTP2_ERROR_NO_ERROR, NULL);
	http2_client_frame_delete (&frame);

	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_PING);
	test_check_true (!(frame.header.flags & HTTP2_FRAME_FLAG_ACK));
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0, frame.payload, HTTP2_FRAME_PING_SIZE);
	http2_client_frame_delete (&frame);

	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY);
	test_check_unsigned_eq (http2_frame_word_read (frame.payload), 1, NULL);
	test_check_unsigned_eq (http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE), HTTP2_ERROR_NO_ERROR, NULL);
	http2_client_frame_delete (&frame);

	// a stream that is opened after the last one that was told is refused: it can be sent again
	http2_client_request (&client, 3, "GET", "/http2/ok", NULL, 0, true);
	http2_client_expect_reset (&client, 3, HTTP2_ERROR_REFUSED_STREAM);

	server_test_held_release (handled);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * SERVER_TEST_MILLISECONDS));
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check_true (http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT));

	http2_client_close (&client);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SERVER_TEST_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

static void *server_test_stopper_thread (void *server_ptr) {

	test_check_unsigned_eq (cerver_teardown (((ServerTest *) server_ptr)->cerver), 0, NULL);

	return NULL;

}

// a cerver that stops while a request is being authenticated still receives its body and answers it whole
static void server_test_stop_authenticating (const bool deferred) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	unsigned int *counter = deferred ? &server_test_deferred_count : &server_test_entered;
	const unsigned int entered = __atomic_load_n (counter, __ATOMIC_SEQ_CST);

	__atomic_store_n (&server_test_released, 0, __ATOMIC_SEQ_CST);

	http2_client_request (&client, 1, "POST", deferred ? "/http2/verdict/echo" : "/http2/held/echo", NULL, 0, false);
	test_check_unsigned_eq (test_wait_counter (counter, entered + 1, TEST_WAIT_SECONDS), entered + 1, NULL);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);

	// the connections are drained by the teardown
	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, server_test_stopper_thread, server), 0, NULL);

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY);
	http2_client_frame_delete (&frame);

	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_PING);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0, frame.payload, HTTP2_FRAME_PING_SIZE);
	http2_client_frame_delete (&frame);

	// the last stream that is served is the one that is being authenticated
	http2_client_expect (&client, &frame);
	test_check_true (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY);
	test_check_unsigned_eq (http2_frame_word_read (frame.payload), 1, NULL);
	http2_client_frame_delete (&frame);

	// the drain has this time to end without the request
	test_check_true (http2_client_quiet (&client, SERVER_TEST_HOLD_QUIET));

	if (deferred) {
		CerverHttpContext *context = __atomic_load_n (&server_test_deferred_context, __ATOMIC_SEQ_CST);
		test_check_unsigned_eq (cerver_http_context_authentication_complete (context, true), 0, NULL);
	}

	else __atomic_store_n (&server_test_released, 1, __ATOMIC_SEQ_CST);

	// the body comes after the verdict, not with it
	test_check_true (http2_client_quiet (&client, SERVER_TEST_HOLD_QUIET));

	http2_client_send_data (&client, 1, server_test_piece, sizeof (server_test_piece) - 1, true);
	server_test_check_echo (&client, 1, server_test_piece, sizeof (server_test_piece) - 1);

	test_check_true (http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT));

	http2_client_close (&client);

	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);

	free (server);

}

static void test_server_stop_authenticating (void) { server_test_stop_authenticating (false); }

static void test_server_stop_verdict (void) { server_test_stop_authenticating (true); }

// true when the cerver ended a connection of HTTP/1.1: what it still sends is read and dropped
static bool server_test_wait_closed (const int fd) {

	bool closed = false;
	bool waits = true;

	char bytes[RAW_RESPONSE_SIZE];
	while (waits) {
		struct pollfd descriptor = { fd, POLLIN, 0 };

		waits = (poll (&descriptor, 1, HTTP2_TEST_CLIENT_TIMEOUT) == 1);
		if (waits) {
			const ssize_t received = recv (fd, bytes, sizeof (bytes), 0);

			closed = (received == 0);
			waits = (received > 0);
		}
	}

	return closed;

}

// a cerver that stops with a connection of HTTP/2, one of HTTP/1.1 that waits for its next request and one whose
// request did not arrive whole: the first one is told with its GOAWAY frame, the second one is closed, and the
// drain ends in its time with the third one
static void test_server_stop_mixed (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_check_ping (&client);

	const int kept = raw_connect (server->port);

	char response[RAW_RESPONSE_SIZE];
	test_check_int_eq (
		raw_request (kept, server_test_ok_keep_request, strlen (server_test_ok_keep_request), response),
		SERVER_TEST_STATUS_OK, NULL
	);

	const int partial = raw_connect (server->port);
	raw_send (partial, server_test_partial_request, strlen (server_test_partial_request));

	// the cerver has the three of them before it stops
	server_test_check_ping (&client);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	server_test_check_goaway (&client, HTTP2_ERROR_NO_ERROR);

	test_check_true (server_test_wait_closed (kept));

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SERVER_TEST_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	http2_client_close (&client);
	(void) close (kept);
	(void) close (partial);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

#pragma endregion

#pragma region tail

// the bytes of the socket of a client that leaves the rest of the response in the socket of the cerver, and of one that
// takes all of it, the ones that it reads before each update of its windows, and the milliseconds that it stops after
// each frame. A client that reads faster takes the rest while the cerver closes its side, and does not show a lost end
#define SERVER_TAIL_SMALL_BUFFER			(1 << 16)
#define SERVER_TAIL_LARGE_BUFFER			(1 << 20)
#define SERVER_TAIL_UPDATE					(1 << 16)
#define SERVER_TAIL_PAUSE					(3 << 7)
#define SERVER_TAIL_KEEP_ALIVE				(1 << 7)

// the milliseconds that a client stops once in the middle, the bytes that one that stops for ever does not read, the
// milliseconds that it keeps its connection at least and at most, and the most of a connection that is not waited for
// and of a new client at the limit
#define SERVER_TAIL_STOP					(1 << 11)
#define SERVER_TAIL_LEFT					(3 << 15)
#define SERVER_TAIL_UNREAD_LEAST			(3 << 10)
#define SERVER_TAIL_UNREAD_MOST				(7 << 10)
#define SERVER_TAIL_READ_MOST				(3 << 10)
#define SERVER_TAIL_PLACE_MOST				(1 << 10)

// the milliseconds of the send timeout of a cerver that stops without a time for its drain, the most that both stops
// take with a client that does not read, and the frames of another request that a client still sends, with their bytes.
// That client leaves more than what its own socket takes: the end is still in the one of the cerver
#define SERVER_TAIL_SEND_TIMEOUT			(1 << 10)
#define SERVER_TAIL_STOP_MOST				(7 << 10)
#define SERVER_TAIL_STOP_NOW_MOST			(3 << 10)
#define SERVER_TAIL_SENT					12
#define SERVER_TAIL_SENT_SIZE				(1 << 14)
#define SERVER_TAIL_LEFT_SENDS				(3 << 16)

#define SERVER_TAIL_CONNECTIONS				4
#define SERVER_IDLE_CONNECTIONS				10
#define SERVER_IDLE_READS_CONNECTIONS		2

// the slow clients of the test of many of them, and the requests of a short route beside them
#define SERVER_TAIL_CLIENTS					(1 << 6)
#define SERVER_TAIL_REQUESTS				(1 << 6)

typedef struct ServerTailReader {

	Http2TestClient client;
	pthread_t thread;
	bool complete;

} ServerTailReader;

static void server_tail_request (Http2TestClient *client, const u16 port, const int buffer) {

	http2_client_connect (client, port);

	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (int)), 0, NULL);

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_LARGE_SIZE);
	http2_client_request (client, 1, "GET", "/http2/large", NULL, 0, true);
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_LARGE_SIZE);

}

// reads the response with a pause after each frame, with the updates of a client that still wants more, and stops once
// in the middle
// the pauses are never scaled: the cerver waits the same time for its client in every run
// returns true when all of it arrived, with its end
static bool server_tail_read (Http2TestClient *client, const unsigned int pause, const unsigned int stop) {

	size_t received = 0;
	size_t updated = 0;

	bool ended = false;
	bool stopped = false;
	Http2TestFrame frame;
	while (!ended && http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
			received += frame.header.length;
			ended = (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);

			if (!ended && ((received - updated) >= SERVER_TAIL_UPDATE)) {
				http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, (u32) (received - updated));
				updated = received;
			}

			const bool stops = stop && !stopped && (received >= SERVER_TAIL_UPDATE);
			if (stops) stopped = true;

			server_test_wait_milliseconds (stops ? stop : pause);
		}

		http2_client_frame_delete (&frame);
	}

	const bool complete = ended && (received == SERVER_TEST_LARGE_SIZE);
	if (!complete) (void) fprintf (stderr, "%zu bytes of the response arrived, end %d\n", received, ended);

	return complete;

}

// reads the response until only these bytes are left, that wait in the sockets
static void server_tail_read_part (Http2TestClient *client, const size_t left) {

	size_t received = 0;
	Http2TestFrame frame;
	while (received < (SERVER_TEST_LARGE_SIZE - left)) {
		http2_client_expect (client, &frame);
		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) received += frame.header.length;
		http2_client_frame_delete (&frame);
	}

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, (u32) received);

}

static void *server_tail_reader (void *reader_ptr) {

	ServerTailReader *reader = (ServerTailReader *) reader_ptr;

	reader->complete = server_tail_read (&reader->client, SERVER_TAIL_PAUSE, 0);

	return NULL;

}

static double server_tail_elapsed (const double start) {

	return (test_wait_now () - start) * SERVER_TEST_MILLISECONDS;

}

// waits for the connections of a cerver to end, returns the milliseconds that it took
static double server_tail_wait_ended (const ServerTest *server) {

	const double start = test_wait_now ();
	while (server_test_stats (server).n_active_connections && (test_wait_now () < (start + TEST_WAIT_SECONDS))) {
		server_test_wait_milliseconds (1);
	}

	test_check_true (!server_test_stats (server).n_active_connections);

	return server_tail_elapsed (start);

}

// a cerver that stops still sends the end of its last response to a slow client
static void test_server_tail_stop (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	server_tail_request (&client, server->port, SERVER_TAIL_SMALL_BUFFER);
	server_test_wait_milliseconds (test_milliseconds (SERVER_TAIL_PAUSE));

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);

	// the connections are drained by the teardown
	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, server_test_stopper_thread, server), 0, NULL);

	test_check (server_tail_read (&client, SERVER_TAIL_PAUSE, 0), "the end of the response was lost");
	http2_client_close (&client);

	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);

	free (server);

}

// a cerver stops in a time with a client that stopped reading: the one of its drain, and without it, its send timeout
static void server_test_tail_stop_unread (const unsigned int drain, const double most) {

	server_test_send_timeout = SERVER_TAIL_SEND_TIMEOUT;
	ServerTest *server = server_test_start (NULL);
	cerver_set_drain_timeout (server->cerver, drain);

	Http2TestClient client;
	server_tail_request (&client, server->port, SERVER_TAIL_SMALL_BUFFER);
	server_tail_read_part (&client, SERVER_TAIL_LEFT);

	const double start = test_wait_now ();
	server_test_stop (server);

	const double elapsed = server_tail_elapsed (start);
	if (elapsed > test_milliseconds (most)) {
		(void) fprintf (stderr, "the cerver stopped after %.0f milliseconds\n", elapsed);
	}

	test_check_true (elapsed <= test_milliseconds (most));

	http2_client_close (&client);

}

static void test_server_tail_stop_unread (void) {

	server_test_tail_stop_unread (SERVER_TEST_DRAIN_SHORT, SERVER_TAIL_STOP_MOST);
	server_test_tail_stop_unread (0, SERVER_TAIL_STOP_NOW_MOST);

}

static void server_test_tail_idle (const unsigned int stop) {

	ServerTest *server = server_test_start_with (NULL, SERVER_TAIL_KEEP_ALIVE);

	Http2TestClient client;
	server_tail_request (&client, server->port, SERVER_TAIL_SMALL_BUFFER);

	test_check (server_tail_read (&client, SERVER_TAIL_PAUSE, stop), "the end of the response was lost");

	http2_client_close (&client);
	server_test_stop (server);

}

// a slow client still receives its last response after the time of an idle connection, also when it stops for a moment
static void test_server_tail_idle (void) {

	server_test_tail_idle (0);
	server_test_tail_idle (SERVER_TAIL_STOP);

}

// a client that still sends another request to a connection that ends does not lose the end of its last response
static void test_server_tail_sends (void) {

	static const u8 body[SERVER_TAIL_SENT_SIZE] = { 0 };

	ServerTest *server = server_test_start_with (NULL, SERVER_TAIL_KEEP_ALIVE);

	Http2TestClient client;
	server_tail_request (&client, server->port, SERVER_TAIL_SMALL_BUFFER);
	server_tail_read_part (&client, SERVER_TAIL_LEFT_SENDS);

	// it told its end and waits for its client
	server_test_wait_milliseconds (SERVER_TAIL_STOP);

	http2_client_request (&client, 3, "POST", "/http2/echo", NULL, 0, false);
	// without its windows, that a connection that ends does not open
	for (unsigned int index = 0; index < SERVER_TAIL_SENT; index++) {
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 3, body, SERVER_TAIL_SENT_SIZE);
		server_test_wait_milliseconds (1);
	}

	bool ended = false;
	Http2TestFrame frame;
	while (!ended && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		ended = (frame.header.type == HTTP2_FRAME_TYPE_DATA) && (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);
		http2_client_frame_delete (&frame);
	}

	test_check (ended, "the end of the response was lost");

	http2_client_close (&client);
	server_test_stop (server);

}

// the ones of the connections that end with an error are not waited for
static void test_server_tail_error (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient clients[SERVER_TAIL_CONNECTIONS];
	for (unsigned int index = 0; index < SERVER_TAIL_CONNECTIONS; index++) {
		server_tail_request (&clients[index], server->port, SERVER_TAIL_SMALL_BUFFER);
		server_tail_read_part (&clients[index], SERVER_TAIL_LEFT);
	}

	// a PING has 8 bytes
	for (unsigned int index = 0; index < SERVER_TAIL_CONNECTIONS; index++) {
		http2_client_send_frame (&clients[index], HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping, HTTP2_FRAME_WORD_SIZE);
	}

	const double elapsed = server_tail_wait_ended (server);
	if (elapsed > test_milliseconds (SERVER_TAIL_READ_MOST)) {
		(void) fprintf (stderr, "the connections ended after %.0f milliseconds\n", elapsed);
	}

	test_check_unsigned_eq (server_test_stats (server).n_connection_errors, SERVER_TAIL_CONNECTIONS, NULL);
	test_check_true (elapsed <= test_milliseconds (SERVER_TAIL_READ_MOST));

	for (unsigned int index = 0; index < SERVER_TAIL_CONNECTIONS; index++) http2_client_close (&clients[index]);
	server_test_stop (server);

}

// a client that stops reading for ever keeps its connection only for a while
static void test_server_tail_unread (void) {

	ServerTest *server = server_test_start_with (NULL, SERVER_TAIL_KEEP_ALIVE);

	Http2TestClient client;
	server_tail_request (&client, server->port, SERVER_TAIL_SMALL_BUFFER);
	server_tail_read_part (&client, SERVER_TAIL_LEFT);

	const double elapsed = server_tail_wait_ended (server);

	if ((elapsed < SERVER_TAIL_UNREAD_LEAST) || (elapsed > test_milliseconds (SERVER_TAIL_UNREAD_MOST))) {
		(void) fprintf (stderr, "the connection ended after %.0f milliseconds\n", elapsed);
	}

	test_check_true (elapsed >= SERVER_TAIL_UNREAD_LEAST);
	test_check_true (elapsed <= test_milliseconds (SERVER_TAIL_UNREAD_MOST));

	http2_client_close (&client);
	server_test_stop (server);

}

// one that read everything is not waited for, also when it keeps its side open and it did not give back all the window
static void test_server_tail_read (void) {

	ServerTest *server = server_test_start_with (NULL, SERVER_TAIL_KEEP_ALIVE);

	Http2TestClient client;
	server_tail_request (&client, server->port, SERVER_TAIL_LARGE_BUFFER);
	test_check_true (server_tail_read (&client, 0, 0));

	// its answer to the PING of the cerver tells it
	bool answered = false;
	Http2TestFrame frame;
	while (!answered && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		answered = (frame.header.type == HTTP2_FRAME_TYPE_PING);
		if (answered) {
			http2_client_send_frame (
				&client, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0, frame.payload, HTTP2_FRAME_PING_SIZE
			);
		}

		http2_client_frame_delete (&frame);
	}

	test_check_true (answered);

	const double elapsed = server_tail_wait_ended (server);
	if (elapsed > test_milliseconds (SERVER_TAIL_READ_MOST)) {
		(void) fprintf (stderr, "the connection ended after %.0f milliseconds\n", elapsed);
	}

	test_check_true (elapsed <= test_milliseconds (SERVER_TAIL_READ_MOST));

	http2_client_close (&client);
	server_test_stop (server);

}

// the clients that are waited for do not keep a new one out at the limit of connections
static void test_server_tail_full (void) {

	server_test_io_threads = 1;
	server_test_max_connections = SERVER_TAIL_CONNECTIONS;
	ServerTest *server = server_test_start_with (NULL, SERVER_TAIL_KEEP_ALIVE);

	Http2TestClient clients[SERVER_TAIL_CONNECTIONS];
	for (unsigned int index = 0; index < SERVER_TAIL_CONNECTIONS; index++) {
		server_tail_request (&clients[index], server->port, SERVER_TAIL_SMALL_BUFFER);
		server_tail_read_part (&clients[index], SERVER_TAIL_LEFT);
	}

	// all of them told their end and wait for their clients
	server_test_wait_milliseconds (SERVER_TAIL_STOP);
	test_check_true (server_test_stats (server).n_active_connections == SERVER_TAIL_CONNECTIONS);

	const double start = test_wait_now ();

	Http2TestClient other;
	http2_client_connect (&other, server->port);

	Http2TestResponse response;
	http2_client_get (&other, 1, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check (
		server_tail_elapsed (start) < test_milliseconds (SERVER_TAIL_PLACE_MOST), "a new client waited for the others"
	);

	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_TAIL_CONNECTIONS; index++) http2_client_close (&clients[index]);
	server_test_stop (server);

}

// many slow clients whose connections end have all of their responses, and a short route beside them does not wait
static void test_server_tail_many (void) {

	ServerTest *server = server_test_start_with (NULL, SERVER_TAIL_KEEP_ALIVE);

	ServerTailReader *readers = (ServerTailReader *) calloc (SERVER_TAIL_CLIENTS, sizeof (ServerTailReader));
	test_check_ptr (readers);

	for (unsigned int index = 0; index < SERVER_TAIL_CLIENTS; index++) {
		server_tail_request (&readers[index].client, server->port, SERVER_TAIL_SMALL_BUFFER);
		test_check_int_eq (pthread_create (&readers[index].thread, NULL, server_tail_reader, &readers[index]), 0, NULL);
	}

	double longest = 0;
	for (unsigned int index = 0; index < SERVER_TAIL_REQUESTS; index++) {
		const double start = test_wait_now ();

		Http2TestClient other;
		http2_client_connect (&other, server->port);

		Http2TestResponse response;
		http2_client_get (&other, 1, "/http2/ok", &response);
		server_test_check_ok (&response);
		http2_client_response_end (&response);

		http2_client_close (&other);

		const double elapsed = server_tail_elapsed (start);
		if (elapsed > longest) longest = elapsed;
	}

	test_check (longest < test_milliseconds (SERVER_TAIL_PLACE_MOST), "a short route waited for the slow clients");

	unsigned int complete = 0;
	for (unsigned int index = 0; index < SERVER_TAIL_CLIENTS; index++) {
		test_check_int_eq (pthread_join (readers[index].thread, NULL), 0, NULL);
		complete += readers[index].complete;

		http2_client_close (&readers[index].client);
	}

	test_check_unsigned_eq (complete, SERVER_TAIL_CLIENTS, NULL);

	free (readers);
	server_test_stop (server);

}

// the idle connections of HTTP/2 never keep a new client out
static void test_server_idle_full (void) {

	server_test_io_threads = 1;
	server_test_max_connections = SERVER_IDLE_CONNECTIONS;
	ServerTest *server = server_test_start (NULL);

	Http2TestClient clients[SERVER_IDLE_CONNECTIONS];
	Http2TestResponse response;
	for (unsigned int index = 0; index < SERVER_IDLE_CONNECTIONS; index++) {
		http2_client_connect (&clients[index], server->port);
		http2_client_get (&clients[index], 1, "/http2/ok", &response);
		server_test_check_ok (&response);
		http2_client_response_end (&response);
	}

	test_check_true (server_test_stats (server).n_active_connections == SERVER_IDLE_CONNECTIONS);

	const double start = test_wait_now ();

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	http2_client_get (&other, 1, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check (
		server_tail_elapsed (start) < test_milliseconds (SERVER_TAIL_PLACE_MOST), "a new client waited for the idle ones"
	);

	// only the one that had been idle the longest gave its place
	test_check_true (http2_client_wait_end (&clients[0], HTTP2_TEST_CLIENT_TIMEOUT));
	http2_client_get (&clients[1], 3, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_IDLE_CONNECTIONS; index++) http2_client_close (&clients[index]);
	server_test_stop (server);

}

// the one that has been idle the longest does not give its place while its client still reads its response:
// the next one of the list gives it
static void test_server_idle_reads (void) {

	server_test_io_threads = 1;
	server_test_max_connections = SERVER_IDLE_READS_CONNECTIONS;
	ServerTest *server = server_test_start (NULL);

	Http2TestClient reader;
	server_tail_request (&reader, server->port, SERVER_TAIL_SMALL_BUFFER);
	server_tail_read_part (&reader, SERVER_TAIL_LEFT);

	Http2TestClient idle;
	Http2TestResponse response;
	http2_client_connect (&idle, server->port);
	http2_client_get (&idle, 1, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	http2_client_get (&other, 1, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	test_check_true (http2_client_wait_end (&idle, HTTP2_TEST_CLIENT_TIMEOUT));

	// the rest of the response of the first one, with its end
	size_t received = 0;
	bool ended = false;
	Http2TestFrame frame;
	while (!ended && http2_client_next (&reader, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
			received += frame.header.length;
			ended = (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);
		}

		http2_client_frame_delete (&frame);
	}

	test_check (ended && received, "the end of the response was lost");

	http2_client_close (&reader);
	http2_client_close (&idle);
	http2_client_close (&other);
	server_test_stop (server);

}

// a client that said that it is leaving has its connection ended with its last stream
static void test_server_idle_leaves (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_connect (&client, server->port);
	http2_client_get (&client, 1, "/http2/ok", &response);
	server_test_check_ok (&response);
	http2_client_response_end (&response);

	u8 goaway[HTTP2_FRAME_GOAWAY_MIN_SIZE];
	http2_frame_word_write (goaway, 0);
	http2_frame_word_write (goaway + HTTP2_FRAME_WORD_SIZE, HTTP2_ERROR_NO_ERROR);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_GOAWAY, 0, 0, goaway, HTTP2_FRAME_GOAWAY_MIN_SIZE);

	http2_client_expect_goaway (&client, HTTP2_ERROR_NO_ERROR);

	const Http2Stats stats = server_test_stats (server);
	test_check_true (stats.n_connection_errors == 0);

	http2_client_close (&client);
	server_test_stop (server);

}

static void server_tests_tail (void) {

	test_run (test_server_tail_stop);
	test_run (test_server_tail_stop_unread);
	test_run (test_server_tail_idle);
	test_run (test_server_tail_sends);
	test_run (test_server_tail_error);
	test_run (test_server_tail_unread);
	test_run (test_server_tail_read);
	test_run (test_server_tail_full);
	test_run (test_server_tail_many);
	test_run (test_server_idle_full);
	test_run (test_server_idle_reads);
	test_run (test_server_idle_leaves);

}

#pragma endregion

// the cuts of the streams alone, for the matrix of test/disconnect.sh
void http2_tests_disconnect (void) {

	(void) printf ("\nTesting HTTP/2 disconnections...\n");

	(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

	test_run (test_server_close_pool);
	test_run (test_server_close_parked);
	test_run (test_server_close_parked_alone);
	test_run (test_server_close_deferred);
	test_run (test_server_cuts);

	(void) alarm (0);

	(void) printf ("Done!\n");

}

void http2_tests_server (void) {

	(void) printf ("\nTesting HTTP/2 server...\n");

	(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

	test_run (test_server_connect);
	test_run (test_server_preface_split);
	test_run (test_server_text);

	test_run (test_server_first_frame);
	test_run (test_server_settings_values);
	test_run (test_server_window_update);
	test_run (test_server_idle_update);
	test_run (test_server_idle_reset);
	test_run (test_server_continuation);
	test_run (test_server_frame_types);

	test_run (test_server_settings_timeout);
	test_run (test_server_ping_flood);
	test_run (test_server_request_malformed);
	test_run (test_server_malformed_flood);
	test_run (test_server_reset_flood);
	test_run (test_server_empty_flood);
	test_run (test_server_dropped_flood);
	test_run (test_server_dropped_blocks);
	test_run (test_server_goaway_flood);
	test_run (test_server_settings_repeated);
	test_run (test_server_answers_read);
	test_run (test_server_answers_unread);
	test_run (test_server_answers_slow);
	test_run (test_server_priority_open);
	test_run (test_server_settings_wait);
	test_run (test_server_frame_limit);
	test_run (test_server_block_slow);
	test_run (test_server_frame_slow);
	test_run (test_server_frame_pieces);
	test_run (test_server_data_slow);
	test_run (test_server_data_orphan);
	test_run (test_server_block_flood);
	test_run (test_server_small_updates);
	test_run (test_server_updates_flood);

	test_run (test_server_get);
	test_run (test_server_get_pool);
	test_run (test_server_head);
	test_run (test_server_not_found);
	test_run (test_server_same_heads);
	test_run (test_server_large);
	test_run (test_server_large_pool);
	test_run (test_server_readers);
	test_run (test_server_concurrent_pool);
	test_run (test_server_empty);
	test_run (test_server_no_body);
	test_run (test_server_pieces);
	test_run (test_server_pieces_aborted);
	test_run (test_server_file);
	test_run (test_server_file_range);
	test_run (test_server_file_short);
	test_run (test_server_videos);
	test_run (test_server_file_closed);

	test_run (test_server_echo);
	test_run (test_server_echo_pool);
	test_run (test_server_body_window);
	test_run (test_server_body_padded);
	test_run (test_server_verdict_answered);
	test_run (test_server_body_verdict);
	test_run (test_server_trailers);
	test_run (test_server_closed_frames);
	test_run (test_server_body_length);
	test_run (test_server_trailers_short);
	test_run (test_server_trailers_reset);
	test_run (test_server_held_frames);
	test_run (test_server_update_zero);
	test_run (test_server_update_repeated);
	test_run (test_server_update_overflow);
	test_run (test_server_streams_reused);
	test_run (test_server_max_streams);
	test_run (test_server_refused_frames);
	test_run (test_server_client_leaves);
	test_run (test_server_expect);
	test_run (test_server_expect_pool);
	test_run (test_server_buffered_limit);
	test_run (test_server_buffered_hold);
	test_run (test_server_form_limit);
	test_run (test_server_long_header);
	test_run (test_server_own_length);
	test_run (test_server_own_headers);
	test_run (test_server_form_hold);
	test_run (test_server_buffered_release);
	test_run (test_server_buffered_idle);
	test_run (test_server_buffered_late);

	test_run (test_server_reset_pool);
	test_run (test_server_limits);
	test_run (test_server_close_pool);
	test_run (test_server_reset_read);
	test_run (test_server_window_negative);
	test_run (test_server_window_open);
	test_run (test_server_window_settings);
	test_run (test_server_window_timeout);
	test_run (test_server_table_empty);
	test_run (test_server_idle_slow);

	test_run (test_server_close_parked);
	test_run (test_server_close_parked_alone);
	test_run (test_server_close_deferred);
	test_run (test_server_cuts);
	test_run (test_server_expired_deferred);
	test_run (test_server_drain_second_pass);
	test_run (test_server_stream_counters);
	test_run (test_server_failed_unread);
	test_run (test_server_failed_streams);
	test_run (test_server_failed_drain);
	test_run (test_server_failed_drain_short);
	test_run (test_server_stop_unread);
	test_run (test_server_stop_waits);
	test_run (test_server_stop_file);
	test_run (test_server_stop_slow_window);
	test_run (test_server_stop_slow_socket);
	test_run (test_server_stop_endless);
	test_run (test_server_stop_endless_slow);
	test_run (test_server_stop_endless_head);
	test_run (test_server_connection_requests);
	test_run (test_server_settle_shared);
	test_run (test_server_send_timeout);
	test_run (test_server_send_slow);
	test_run (test_server_order);
	test_run (test_server_order_header);
	test_run (test_server_order_closed_stream);
	test_run (test_server_order_updates);
	test_run (test_server_order_updates_many);
	test_run (test_server_order_threads);
	test_run (test_server_pressure_silent);
	test_run (test_server_pressure_pool);
	test_run (test_server_pressure_healthy);
	test_run (test_server_pressure_drip);
	test_run (test_server_pressure_drip_paces);
	test_run (test_server_pressure_drip_connection);
	test_run (test_server_pressure_drip_enough);
	test_run (test_server_pressure_drip_one);
	test_run (test_server_pressure_pause);
	test_run (test_server_pressure_buffered);
	test_run (test_server_pressure_window);
	test_run (test_server_pressure_late);
	test_run (test_server_pressure_own);
	test_run (test_server_pressure_far);
	test_run (test_server_renew);
	test_run (test_server_renew_off);
	test_run (test_server_renew_socket);
	test_run (test_server_renew_socket_off);
	test_run (test_server_renew_slow);
	test_run (test_server_renew_piece);
	test_run (test_server_renew_own);
	test_run (test_server_pressure_places);
	test_run (test_server_pressure_paid_others);
	test_run (test_server_pressure_paid_between);
	test_run (test_server_pressure_paid_shares);
	test_run (test_server_turns);
	test_run (test_server_files_unread);
	test_run (test_server_files_relief);
	test_run (test_server_files_canceled);
	test_run (test_server_files_waiting);

	test_run (test_server_stop);
	test_run (test_server_stop_flight);
	test_run (test_server_stop_authenticating);
	test_run (test_server_stop_verdict);
	test_run (test_server_stop_parked);
	test_run (test_server_stop_read);
	test_run (test_server_drain_parked);
	test_run (test_server_pool_shared);
	test_run (test_server_stop_mixed);

	server_tests_tail ();

	(void) alarm (0);

	(void) printf ("Done!\n");

}
