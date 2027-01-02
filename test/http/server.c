#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/tcp.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <linux/sockios.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerver/types/string.h>

#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include "cerver/events/internal.h"
#include <cerver/network/network.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/health.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/headers/fields.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/threads/thpool.h>

#include "../far.h"
#include "../fork.h"
#include "../test.h"
#include "http.h"

// runs a real web cerver in a thread and talks to it with raw sockets,
// to test the receive loop, the overload policies, the drain and the shutdown

// bugs that this suite pinned:
// - a client that sent a byte every few secs kept a thread forever (slowloris)
// - a client that never read its response blocked a thread in send () forever
// - a full thpool created detached threads without any limit
// - cerver_shutdown () did not wake up accept (), and an interrupted accept ()
//   stopped the cerver without draining its connections
// - cerver_teardown () released the routes while the threads still used them
// - the queued connections were freed without closing their fds at teardown
// - sock_set_blocking () was inverted and SO_REUSEADDR also set SO_REUSEPORT
// - the first of two HTTP cervers in a process released the common responses
//   and the pools of the other, and the multi-parts pool was never released
// - a handler that returned without a response closed the connection without one
// - a full non blocking socket buffer was retried a few times in a hot loop,
//   so a response, a file or a video arrived truncated
// - a file or a video opened as fd 0 was not sent
// - the limited and the timed out requests were counted under a mutex and read without it
// - every HTTP cerver of a process sent the default headers of the first one that started
// coverage holes:
// - a drain that times out keeps the cerver memory on purpose (see thpool.c)

#define SERVER_TEST_PORT_BASE				(1 << 13)
#define SERVER_TEST_ADDRESS					"127.0.0.1"

#define SERVER_TEST_RESPONSE_SIZE			(1 << 12)

#define SERVER_TEST_CONNECT_RETRIES			(1 << 8)
// 2^22 ns
#define SERVER_TEST_CONNECT_INTERVAL		4194304L
// 2^25 ns
#define SERVER_TEST_SHORT_SLEEP				33554432L
// 2^28 ns
#define SERVER_TEST_SLOW_SLEEP				268435456L

#define SERVER_TEST_RECEIVE_TIMEOUT			16
#define SERVER_TEST_POLL_TIMEOUT			256

#define SERVER_TEST_HEADERS_TIMEOUT			1
#define SERVER_TEST_REQUEST_TIMEOUT			2
#define SERVER_TEST_SEND_TIMEOUT			1
#define SERVER_TEST_DRAIN_TIMEOUT			8
#define SERVER_TEST_SLOW_BODY_SIZE			8

// the clients that go on sending after they were rejected
#define SERVER_TEST_REJECTED_CLIENTS		2
#define SERVER_TEST_REJECTED_SECONDS		(HTTP_RECEIVE_DRAIN_TIMEOUT * 5 * test_time_scale ())
#define SERVER_TEST_REJECTED_LIMIT			(HTTP_RECEIVE_DRAIN_TIMEOUT * 3 * test_time_scale ())
// the pieces of a body that ends before that time
#define SERVER_TEST_REJECTED_PIECES			(1 << 3)

// the big responses that a handler sends to a client that does not read,
// and the secs that it keeps working after them
#define SERVER_TEST_TWICE_RESPONSES			2
#define SERVER_TEST_TWICE_HOLD				2

// the requests that are rejected by the max body size while another thread reads their counter
#define SERVER_TEST_LIMITED_REQUESTS		(1 << 3)
#define SERVER_TEST_LIMITED_BODY_SIZE		4
// 2^20 ns
#define SERVER_TEST_READER_INTERVAL			1048576L

// a response that does not fit in the socket buffers
#define SERVER_TEST_BIG_RESPONSE_SIZE		(1 << 24)

// a response that the client reads completely
#define SERVER_TEST_LARGE_RESPONSE_SIZE		(1 << 22)
#define SERVER_TEST_LARGE_ALPHABET			26

#define SERVER_TEST_FILES_LIMIT				(1 << 5)
#define SERVER_TEST_FILES_CONNECTIONS		(1 << 6)

// the connections that a cerver with that limit can never hold
#define SERVER_TEST_FILES_EXTRA				(SERVER_TEST_FILES_CONNECTIONS - SERVER_TEST_FILES_LIMIT)

// a cerver that ran out of fds recovers once it closed what it could not handle,
// that takes longer in a loaded machine, so its first request is tried again until then
#define SERVER_TEST_RECOVER_SECONDS			16

#define SERVER_TEST_PRELOAD_VARIABLE		"LD_PRELOAD"
#define SERVER_TEST_VALGRIND_PRELOAD		"vgpreload"

// generous, so the suite also passes under valgrind
#define SERVER_TEST_JOIN_TIMEOUT			32

#define SERVER_TEST_HUGE_BODY_SIZE			((size_t) 100 << 20)
#define SERVER_TEST_HUGE_SLOW_BODY_SIZE		((size_t) 16 << 20)
#define SERVER_TEST_HUGE_BLOCK_SIZE			(SERVER_TEST_LARGE_ALPHABET * 4096)

#define SERVER_TEST_POLL_REQUESTS			(1 << 4)
#define SERVER_TEST_RESETS					(1 << 3)

// more than what the buffers of the two sockets take
#define SERVER_TEST_BODY_SIZE				((size_t) 1 << 23)
#define SERVER_TEST_BODY_PIECE				((size_t) 1 << 16)
#define SERVER_TEST_BODY_HEAD_SIZE			(1 << 12)

// more headers than HTTP_CERVER_DEFAULT_MAX_HEADERS
#define SERVER_TEST_BODY_HEADER				"X-Test: a\r\n"
#define SERVER_TEST_BODY_HEADERS			200

// a rejected client that sends a byte each time, and the ones that an event loop waits for one, in seconds
#define SERVER_TEST_DRAIN_INTERVAL			4
#define SERVER_TEST_DRAIN_IDLE				5
#define SERVER_TEST_DRAIN_TOTAL				30
#define SERVER_TEST_DRAIN_MARGIN			(3 * test_time_scale ())

// rejected clients that do not send anything, and more than the ones that wait at once (HTTP_REJECTED_CONNECTIONS)
#define SERVER_TEST_SILENT_CLIENTS			8
#define SERVER_TEST_FULL_CLIENTS			(256 + 8)

// the most secs until a connection is kept or answered
#define SERVER_TEST_KEPT_WAIT				(1 << 3)

// the cerver whose idle connections end together: its threads, one for each one of them (a connection is not kept while
// another one waits for a thread) and the ones of the rejected clients, the milliseconds that it keeps them, and the
// ones that end between two bytes of a rejected client
#define SERVER_TEST_IDLE_THREADS			(SERVER_TEST_FULL_CLIENTS + 4)
#define SERVER_TEST_IDLE_TIMEOUT			2000
#define SERVER_TEST_IDLE_PART				32

// the idle connections, one for each thread & the ones that come after them
#define SERVER_TEST_KEPT_CLIENTS			4
#define SERVER_TEST_KEPT_ROUNDS				(1 << 4)

// the threads whose requests are rejected while the cerver ends, and the connections that each one keeps
#define SERVER_TEST_REJECTERS				4
#define SERVER_TEST_REJECTER_CONNECTIONS	16

// the cervers that start and end, each one with a rejected client
#define SERVER_TEST_REJECTED_CERVERS		32

#define SERVER_TEST_ALARM					256

#define SERVER_TEST_MILLISECONDS_PER_SECOND	1000

// a small receive window fills the socket buffer of the cerver right away
#define SERVER_TEST_SMALL_RECEIVE_BUFFER	(1 << 12)

// 2^27 ns, the client starts reading after many sends found the socket buffer full
#define SERVER_TEST_READER_DELAY			134217728L

// a poll () rounds its timeout to milliseconds, so the deadline can end a bit earlier
#define SERVER_TEST_SEND_TIMEOUT_MARGIN		(1 << 7)

// secs of the SO_SNDTIMEO of the connections, longer than the deadline of their responses
#define SERVER_TEST_LONG_SEND_TIMEOUT		4

// milliseconds of all the sends of a response, and how much later it can end (also under valgrind)
#define SERVER_TEST_RESPONSE_SEND_TIMEOUT	500
#define SERVER_TEST_STREAM_WRITES			4

// a client that does not read while the cerver stops: its send timeout ends after the drain and its grace
#define SERVER_TEST_UNREAD_DRAIN_TIMEOUT	1
#define SERVER_TEST_UNREAD_SEND_TIMEOUT		(30 * (unsigned int) test_time_scale ())
#define SERVER_TEST_UNREAD_LATE_SLEEP		2
#define SERVER_TEST_UNREAD_READ_SLEEP		2
#define SERVER_TEST_UNREAD_READ_SIZE		(1 << 18)
// 2^29 ns between the pieces of a response that never ends
#define SERVER_TEST_ENDLESS_INTERVAL		536870912L

// a response just before the last second of the drain (seconds and nanoseconds after its timeout),
// and the seconds from it to the end of the cerver: less than the ones that it waits for a client at any other time
#define SERVER_TEST_BEFORE_SECONDS			2
#define SERVER_TEST_BEFORE_INTERVAL			900000000L
#define SERVER_TEST_BEFORE_LIMIT			0.8

#define SERVER_TEST_LAST_CHUNK				"0\r\n\r\n"
#define SERVER_TEST_LAST_CHUNK_LENGTH		5

// the milliseconds between the bytes of a body that is sent slowly
#define SERVER_TEST_UPLOAD_INTERVAL			128
#define SERVER_TEST_STREAM_PIECE			(1 << 16)
#define SERVER_TEST_RESPONSE_SEND_TOLERANCE	(1 << 8)

// a negative wait keeps the default of the cerver
#define SERVER_TEST_DEFAULT_WAIT_TIMEOUT	(-1)

// secs that a request of a cerver with event loops waits for a place in the thpool
#define SERVER_TEST_WAIT_TIMEOUT			1
// the loops count whole milliseconds, so a wait can end this many secs before
#define SERVER_TEST_WAIT_PRECISION			0.001

// the name of a thread, with its end
#define SERVER_TEST_THREAD_NAME_SIZE		16

// the names of the threads of a thpool start with it, the ones of the event loops do not
#define SERVER_TEST_POOL_THREAD_PREFIX		"thpool"

// the requests that a cerver with two event loops gets: both loops accept some of them
#define SERVER_TEST_LOOPS_REQUESTS			(1 << 6)

// what the handler that reads a body by pieces asks for each time, and the bytes of the largest body
#define SERVER_TEST_PIECE_SIZE				1000
#define SERVER_TEST_PIECES_BODY_SIZE		(1 << 20)
#define SERVER_TEST_PIECES_TEXT_SIZE		(1 << 7)

// the bytes of the size of a chunk that a client sends one by one, and the milliseconds between them:
// all of them take four times the timeout of a request
#define SERVER_TEST_PIECES_DRIPS			(1 << 5)
#define SERVER_TEST_PIECES_DRIP				(1 << 7)

// the clients that leave before the end of their body, more than the threads of the server
#define SERVER_TEST_PIECES_CLIENTS			(1 << 5)

#define SERVER_TEST_UPLOADS_PATH			"/tmp/cerver-server-uploads"
#define SERVER_TEST_UPLOADS_MODE			0755

#define SERVER_TEST_FILENAME_SIZE			256
#define SERVER_TEST_FILE_TEMPLATE			"/tmp/cerver-server-XXXXXX.mp4"
#define SERVER_TEST_FILE_SUFFIX_LENGTH		4
#define SERVER_TEST_FILE_SIZE				(1 << 22)

// the last bytes of the file that a suffix range asks for: they start at a position
// that is a multiple of the alphabet of the file, so they are checked like a whole body
#define SERVER_TEST_SUFFIX_SIZE				52010
#define SERVER_TEST_RANGE_SIZE				100

static const char *ok_request = {
	"GET /ok HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

// a cerver that keeps its connections ends this one after its response, the client does not wait for its own timeout
static const char *last_request = {
	"GET /ok HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Connection: close\r\n"
	"\r\n"
};

static const char *block_request = {
	"GET /block HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *big_request = {
	"GET /big HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *parts_request = {
	"GET /parts HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *pause_request = {
	"GET /pause HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *nap_request = {
	"GET /nap HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *file_request = {
	"GET /file HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *held_request = {
	"GET /held HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *busy_request = {
	"GET /busy HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *large_request = {
	"GET /group/large HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *slow_headers_request = {
	"GET /ok HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"X-Slow: abcdefghijklmnopqrstuvwxyz\r\n"
	"\r\n"
};

static const char *slow_body_headers = {
	"POST /echo HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: text/plain\r\n"
	"Content-Length: 8\r\n"
	"\r\n"
};

static const char *slow_body = { "12345678" };

static const char *rejected_request = { "NOT A REQUEST\r\n\r\n" };
static const char *status_bad_request = { "HTTP/1.1 400" };

// its body is over HTTP_CERVER_DEFAULT_MAX_BODY_SIZE
static const char *oversized_request = {
	"POST /echo HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Length: 1073741824\r\n"
	"\r\n"
};

static const char *unread_request = {
	"POST /pieces/unread HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Length: 1048576\r\n"
	"\r\n"
};

static const char *twice_request = {
	"GET /twice HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *compiled_request = {
	"GET /compiled HTTP/1.1\r\nHost: localhost\r\n\r\n"
};

static const char *compiled_own_request = {
	"GET /compiled-own HTTP/1.1\r\nHost: localhost\r\n\r\n"
};

// the methods that create a response & send it
#define SERVER_TEST_SHORTCUTS		11

static const char *created_request = {
	"GET /created HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

// the default Cache-Control of each cerver of a process, and the line of each one in its responses
#define SERVER_TEST_DEFAULT_HEADERS_CERVERS	3

static const char *server_test_default_headers[SERVER_TEST_DEFAULT_HEADERS_CERVERS] = {
	"first-cerver", "second-cerver", "third-cerver"
};

static const char *server_test_default_lines[SERVER_TEST_DEFAULT_HEADERS_CERVERS] = {
	"\r\nCache-Control: first-cerver\r\n",
	"\r\nCache-Control: second-cerver\r\n",
	"\r\nCache-Control: third-cerver\r\n"
};

// a body bigger than SERVER_TEST_LIMITED_BODY_SIZE
static const char *limited_request = {
	"POST /echo HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: text/plain\r\n"
	"Content-Length: 8\r\n"
	"\r\n"
	"12345678"
};

// a literal, so the compiler checks its arguments
#define SERVER_TEST_HUGE_REQUEST_FORMAT		\
	"POST /huge HTTP/1.1\r\n"				\
	"Host: localhost\r\n"					\
	"Content-Length: %zu\r\n"				\
	"\r\n"

static const char *unanswered_request = {
	"GET /unanswered HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *gone_request = {
	"GET /gone HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *nonblocking_large_request = {
	"GET /nonblocking/large HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *nonblocking_big_request = {
	"GET /nonblocking/big HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *nonblocking_file_request = {
	"GET /nonblocking/file HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *nonblocking_video_request = {
	"GET /nonblocking/video HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=0-\r\n"
	"\r\n"
};

// the last SERVER_TEST_SUFFIX_SIZE bytes of the video
static const char *nonblocking_suffix_request = {
	"GET /nonblocking/video HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=-52010\r\n"
	"\r\n"
};

// RFC 9110: without a Range the whole video with 200
static const char *video_whole_request = {
	"GET /nonblocking/video HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

// the last byte of a range is included, SERVER_TEST_RANGE_SIZE bytes
static const char *video_range_request = {
	"GET /nonblocking/video HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=0-99\r\n"
	"\r\n"
};

// a last byte before the first one is not a range, the whole video
static const char *video_invalid_range_request = {
	"GET /nonblocking/video HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=9-1\r\n"
	"\r\n"
};

// a range that starts after the end of the video, 416
static const char *video_unsatisfiable_request = {
	"GET /nonblocking/video HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=1099511627776-\r\n"
	"\r\n"
};

static const char *deadline_big_request = {
	"GET /deadline/big HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *deadline_video_request = {
	"GET /deadline/video HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=0-\r\n"
	"\r\n"
};

static const char *deadline_stream_request = {
	"GET /deadline/stream HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

// its response starts when the teardown already waited for a while
static const char *deadline_late_request = {
	"GET /deadline/late HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *deadline_endless_request = {
	"GET /deadline/endless HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

// the end of its connection is the end of its body
static const char *deadline_endless_old_request = {
	"GET /deadline/endless HTTP/1.0\r\n"
	"\r\n"
};

// its body never ends
static const char *slow_upload_request = {
	"POST /echo HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: application/json\r\n"
	"Content-Length: 4096\r\n"
	"\r\n"
};

// its pieces are never sent
static const char *deadline_endless_head_request = {
	"HEAD /deadline/endless HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *deadline_late_file_request = {
	"GET /deadline/late/file HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *zero_file_request = {
	"GET /zero/file HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *zero_video_request = {
	"GET /zero/video HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=0-\r\n"
	"\r\n"
};

static const char *end_request = { "GET /end HTTP/1.1\r\nHost: localhost\r\n\r\n" };

// the second request waits behind the one that ends its connection
static const char *end_pipelined_request = {
	"GET /sent/end HTTP/1.1\r\nHost: localhost\r\n\r\n" "GET /behind HTTP/1.1\r\nHost: localhost\r\n\r\n"
};
static const char *block_end_request = { "GET /block/end HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static const char *block_sent_request = { "GET /block/sent HTTP/1.1\r\nHost: localhost\r\n\r\n" };

static const char *null_device = { "/dev/null" };

static const char *unanswered_metric = { "cerver_http_requests_unanswered_total 1\n" };

static const char *status_ok = { "HTTP/1.1 200" };
static const char *status_partial_content = { "HTTP/1.1 206" };
static const char *status_range_not_satisfiable = { "HTTP/1.1 416" };
static const char *status_server_error = { "HTTP/1.1 500" };
static const char *status_payload_too_large = { "HTTP/1.1 413" };
static const char *status_request_timeout = { "HTTP/1.1 408" };
static const char *status_service_unavailable = { "HTTP/1.1 503" };
// the seconds change with each 503 of a request that the cerver can not run
static const char *retry_after_header = { "Retry-After: " };
static const char *content_length_header = { "Content-Length: " };
static const char *headers_end = { "\r\n\r\n" };

static unsigned int server_test_port = SERVER_TEST_PORT_BASE;

#pragma region gate

// keeps the /block requests working until it is opened
static pthread_mutex_t gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool gate_open = false;
static unsigned int gate_waiting = 0;

static void server_test_gate_reset (void) {

	(void) pthread_mutex_lock (&gate_mutex);
	gate_open = false;
	gate_waiting = 0;
	(void) pthread_mutex_unlock (&gate_mutex);

}

static void server_test_gate_open (void) {

	(void) pthread_mutex_lock (&gate_mutex);
	gate_open = true;
	(void) pthread_mutex_unlock (&gate_mutex);

}

static unsigned int server_test_gate_waiting (void) {

	(void) pthread_mutex_lock (&gate_mutex);
	unsigned int waiting = gate_waiting;
	(void) pthread_mutex_unlock (&gate_mutex);

	return waiting;

}

static void server_test_sleep (const long nanoseconds) {

	struct timespec interval = { 0, nanoseconds };
	(void) nanosleep (&interval, NULL);

}

// waits until the /block requests are working
static void server_test_gate_wait_for (const unsigned int waiting) {

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while (server_test_gate_waiting () < waiting) {
		test_check (test_wait_now () < deadline, "a /block request was never handled");

		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

}

#pragma endregion

#pragma region routes

// GET /ok
static void server_test_ok_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_send (oki_doki, http_receive);

}

// GET /created, a response that is compiled when it is sent, with the default headers of its cerver
static void server_test_created_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_create_and_send (HTTP_STATUS_OK, NULL, 0, http_receive);

}

static void server_test_block_wait (void) {

	(void) pthread_mutex_lock (&gate_mutex);
	gate_waiting += 1;
	test_wait_until_with (gate_open, test_wait_pause_unlocked (&gate_mutex));
	(void) pthread_mutex_unlock (&gate_mutex);

}

// GET /block
static void server_test_block_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_block_wait ();

	(void) http_response_send (oki_doki, http_receive);

}

// GET /end, the handler ends the connection of its request
static void server_test_end_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	Connection *connection = http_receive->cr->connection;
	connection_end (connection);

	// an event loop closes it after the handler
	const bool closed = (connection->socket->sock_fd < 0);
	test_check_true (closed == (http_receive->cr->cerver->handler_type != CERVER_HANDLER_TYPE_EVENTS));

}

// GET /sent/end, the handler ends the connection after its response
static void server_test_sent_end_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_send (oki_doki, http_receive);

	connection_end (http_receive->cr->connection);

}

static unsigned int server_test_behind = 0;

// GET /behind
static void server_test_behind_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

	test_counter_add (&server_test_behind);

}

// the connection of the request of GET /block/end, that waits for the gate
static Connection *server_test_blocked = NULL;

// GET /block/end
static void server_test_block_end_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	__atomic_store_n (&server_test_blocked, http_receive->cr->connection, __ATOMIC_RELEASE);

	server_test_block_handler (http_receive, request);

}

// GET /block/sent, its handler waits for the gate after its response
static void server_test_block_sent_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	__atomic_store_n (&server_test_blocked, http_receive->cr->connection, __ATOMIC_RELEASE);

	(void) http_response_send (oki_doki, http_receive);

	(void) pthread_mutex_lock (&gate_mutex);
	gate_waiting += 1;
	test_wait_until_with (gate_open, test_wait_pause_unlocked (&gate_mutex));
	(void) pthread_mutex_unlock (&gate_mutex);

}

static char *big_response = NULL;
static unsigned int big_started = 0;
static unsigned int big_sent = 0;
static unsigned int big_failed = 0;

// the requests whose responses were deferred, for the threads of the test that send them; the ones that were
// deferred, the responses that failed, and the ones that were sent
#define SERVER_TEST_HELD_REQUESTS				3
static const HttpReceive *held_receives[SERVER_TEST_HELD_REQUESTS] = { NULL, NULL, NULL };
static unsigned int held_started = 0;
static unsigned int held_failed = 0;
static unsigned int held_sent = 0;

// GET /held: its response is deferred, a thread of the test sends it
static void server_test_held_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (http_receive), 0, NULL);

	const unsigned int idx = __atomic_fetch_add (&held_started, 1, __ATOMIC_SEQ_CST);
	if (idx < SERVER_TEST_HELD_REQUESTS) __atomic_store_n (&held_receives[idx], http_receive, __ATOMIC_SEQ_CST);

}

// a thread of the application, that is not one of any pool: it sends the big response of a request that was
// deferred, and completes it
static void *server_test_held_thread (void *idx_ptr) {

	const unsigned int idx = (unsigned int) (uintptr_t) idx_ptr;

	const HttpReceive *http_receive = NULL;
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while (!http_receive && (test_wait_now () < deadline)) {
		http_receive = __atomic_exchange_n (&held_receives[idx], NULL, __ATOMIC_SEQ_CST);
		if (!http_receive) server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	if (http_receive) {
		if (http_response_render_text (http_receive, HTTP_STATUS_OK, big_response, SERVER_TEST_BIG_RESPONSE_SIZE)) {
			(void) __atomic_add_fetch (&held_failed, 1, __ATOMIC_SEQ_CST);
		}

		else {
			(void) __atomic_add_fetch (&held_sent, 1, __ATOMIC_SEQ_CST);
		}

		(void) http_receive_complete (http_receive);
	}

	return NULL;

}

// the handlers that are busy, and whether they still are
static unsigned int busy_started = 0;
static bool busy_on = false;

// GET /busy: its handler works, without a client to wait for, until the test lets it end
static void server_test_busy_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) __atomic_add_fetch (&busy_started, 1, __ATOMIC_SEQ_CST);

	// as long as the waits of a test, that take longer when its times are scaled
	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());
	while (__atomic_load_n (&busy_on, __ATOMIC_SEQ_CST) && (test_wait_now () < deadline)) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	(void) http_response_send (oki_doki, http_receive);

}

static const char *big_pieces_request = {
	"GET /big-pieces HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

// the bytes of each piece of the big response by pieces, and the milliseconds that its handler takes between two
static size_t big_pieces_size = 0;
static unsigned int big_pieces_pause = 0;


// the pool of the route of that response: 0 for the one of the cerver, 1 for a pool of its own, 2 for that pool with
// the route of the handlers that are busy in it too; and its threads
static unsigned int big_pieces_pool = 0;
static const char *big_pieces_pool_name = { "pieces" };
#define SERVER_TEST_BIG_PIECES_THREADS			4

// the big response as a stream, by pieces of the size that its test chose, from the thread that calls
static void server_test_big_pieces_send (const HttpReceive *http_receive) {

	const size_t size = __atomic_load_n (&big_pieces_size, __ATOMIC_SEQ_CST);

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);

	u8 result = (response && size) ? http_response_stream_begin (http_receive, response) : 1;
	http_response_delete (response);

	const size_t total = SERVER_TEST_BIG_RESPONSE_SIZE;

	for (size_t sent = 0; !result && (sent < total); sent += size) {
		const size_t left = total - sent;

		result = http_response_stream_write (http_receive, big_response + sent, (left < size) ? left : size);

		// what its handler takes between two pieces is not time of its client
		const unsigned int pause = __atomic_load_n (&big_pieces_pause, __ATOMIC_SEQ_CST);
		if (!result && pause && (left > size)) (void) usleep ((useconds_t) pause * 1000);
	}

	if (!result) result = http_response_stream_end (http_receive);

	if (result) (void) __atomic_add_fetch (&big_failed, 1, __ATOMIC_SEQ_CST);
	else (void) __atomic_add_fetch (&big_sent, 1, __ATOMIC_SEQ_CST);

}

// GET /big-pieces: its handler sends it
static void server_test_big_pieces_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) __atomic_add_fetch (&big_started, 1, __ATOMIC_SEQ_CST);

	server_test_big_pieces_send (http_receive);

}

static const char *big_pieces_held_request = {
	"GET /big-pieces-held HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

// the request whose stream a thread of the test sends
static const HttpReceive *big_pieces_held = NULL;

// GET /big-pieces-held: its response is deferred, and a thread of the application sends it
static void server_test_big_pieces_held_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (http_receive), 0, NULL);

	__atomic_store_n (&big_pieces_held, http_receive, __ATOMIC_SEQ_CST);

	(void) __atomic_add_fetch (&big_started, 1, __ATOMIC_SEQ_CST);

}

// a thread of the application, that is not one of any pool: it sends the stream of the request that was deferred,
// and completes it
static void *server_test_big_pieces_thread (void *unused) {

	(void) unused;

	const HttpReceive *http_receive = NULL;
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while (!http_receive && (test_wait_now () < deadline)) {
		http_receive = __atomic_exchange_n (&big_pieces_held, NULL, __ATOMIC_SEQ_CST);
		if (!http_receive) (void) usleep (4000);
	}

	if (http_receive) {
		server_test_big_pieces_send (http_receive);

		(void) http_receive_complete (http_receive);
	}

	return NULL;

}

// GET /big, the client never reads it
static void server_test_big_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) __atomic_add_fetch (&big_started, 1, __ATOMIC_SEQ_CST);

	if (http_response_render_text (
		http_receive, HTTP_STATUS_OK, big_response, SERVER_TEST_BIG_RESPONSE_SIZE
	)) {
		(void) __atomic_add_fetch (&big_failed, 1, __ATOMIC_SEQ_CST);
	}

	else {
		(void) __atomic_add_fetch (&big_sent, 1, __ATOMIC_SEQ_CST);
	}

}

static unsigned int twice_failed = 0;
static unsigned int twice_done = 0;

// GET /twice, two big responses to a client that does not read: the first one reaches its send timeout and
// ends the connection, the second one fails, and the handler keeps working for a while after them
static void server_test_twice_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	for (unsigned int i = 0; i < SERVER_TEST_TWICE_RESPONSES; i++) {
		if (http_response_render_text (
			http_receive, HTTP_STATUS_OK, big_response, SERVER_TEST_BIG_RESPONSE_SIZE
		)) {
			(void) __atomic_add_fetch (&twice_failed, 1, __ATOMIC_SEQ_CST);
		}
	}

	(void) sleep (SERVER_TEST_TWICE_HOLD);

	(void) __atomic_add_fetch (&twice_done, 1, __ATOMIC_SEQ_CST);

}

// POST /echo
static void server_test_echo_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const String *body = http_request_get_body (request);

	if (body && (body->len == SERVER_TEST_SLOW_BODY_SIZE)) {
		(void) http_response_send (oki_doki, http_receive);
	}

	else {
		(void) http_response_send (bad_request_error, http_receive);
	}

}

// the huge body repeats a block whose size is a multiple of the alphabet,
// so it is written and checked a block at a time (a byte at a time is too slow with TSan)
static char server_test_huge_block[SERVER_TEST_HUGE_BLOCK_SIZE];

static size_t server_test_huge_size = SERVER_TEST_HUGE_BODY_SIZE;

static void server_test_huge_block_create (void) {

	for (size_t idx = 0; idx < SERVER_TEST_HUGE_BLOCK_SIZE; idx++) {
		server_test_huge_block[idx] = (char) ('a' + (idx % SERVER_TEST_LARGE_ALPHABET));
	}

}

// writes or checks size bytes of the body, starting at a block boundary
static size_t server_test_huge_part (const size_t position) {

	const size_t left = server_test_huge_size - position;

	return (left < SERVER_TEST_HUGE_BLOCK_SIZE) ? left : SERVER_TEST_HUGE_BLOCK_SIZE;

}

// POST /huge checks every byte of the body
static void server_test_huge_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const String *body = http_request_get_body (request);

	bool intact = body && (body->len == server_test_huge_size);
	for (size_t position = 0; intact && (position < server_test_huge_size); position += SERVER_TEST_HUGE_BLOCK_SIZE) {
		intact = !memcmp (body->str + position, server_test_huge_block, server_test_huge_part (position));
	}

	(void) http_response_send (intact ? oki_doki : bad_request_error, http_receive);

}

// GET /unanswered returns without sending a response
static void server_test_unanswered_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

}

static unsigned int gone_answered = 0;

// GET /gone answers after its client has closed the connection
static void server_test_gone_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) pthread_mutex_lock (&gate_mutex);
	gate_waiting += 1;
	test_wait_until_with (gate_open, test_wait_pause_unlocked (&gate_mutex));
	(void) pthread_mutex_unlock (&gate_mutex);

	(void) http_response_send (oki_doki, http_receive);

	(void) __atomic_add_fetch (&gone_answered, 1, __ATOMIC_SEQ_CST);

}

// the result of the last response sent by a handler with a non blocking socket
static unsigned int nonblocking_done = 0;
static unsigned int nonblocking_failed = 0;
static unsigned long nonblocking_milliseconds = 0;

static char server_test_file[SERVER_TEST_FILENAME_SIZE] = { 0 };

static double server_test_now (void);

// the handler's socket stops blocking, so a full socket buffer answers send () with EAGAIN
static double server_test_nonblocking_start (const HttpReceive *http_receive) {

	(void) sock_set_blocking (http_receive->cr->connection->socket->sock_fd, false);

	return server_test_now ();

}

static void server_test_nonblocking_end (const double start, const u8 result) {

	const double milliseconds = (server_test_now () - start) * SERVER_TEST_MILLISECONDS_PER_SECOND;

	__atomic_store_n (&nonblocking_milliseconds, (unsigned long) milliseconds, __ATOMIC_SEQ_CST);
	__atomic_store_n (&nonblocking_failed, (unsigned int) (result != 0), __ATOMIC_SEQ_CST);
	(void) __atomic_add_fetch (&nonblocking_done, 1, __ATOMIC_SEQ_CST);

}

static u8 server_test_large_send (const HttpReceive *http_receive);

// GET /nonblocking/large
static void server_test_nonblocking_large_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const double start = server_test_nonblocking_start (http_receive);

	server_test_nonblocking_end (start, server_test_large_send (http_receive));

}

// GET /nonblocking/big, the client never reads it
static void server_test_nonblocking_big_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const double start = server_test_nonblocking_start (http_receive);

	server_test_nonblocking_end (
		start,
		http_response_render_text (http_receive, HTTP_STATUS_OK, big_response, SERVER_TEST_BIG_RESPONSE_SIZE)
	);

}

static void server_test_wait_count (const unsigned int *count, const unsigned int expected);

// the client of the last stream read until the end of its connection
static unsigned int stream_read = 0;

// writes a stream until one of its sends fails, its client does not read
static void server_test_stream_fail (const HttpReceive *http_receive) {

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_ptr (response);
	test_check_unsigned_eq (http_response_stream_begin (http_receive, response), 0, NULL);
	http_response_delete (response);

	unsigned int writes = 0;
	while (
		(writes < SERVER_TEST_STREAM_WRITES)
		&& !http_response_stream_write (http_receive, big_response, SERVER_TEST_BIG_RESPONSE_SIZE)
	) writes += 1;

	test_check (writes < SERVER_TEST_STREAM_WRITES, "no write of the stream failed");

}

// GET /stream/failed, the handler only returns after the send that failed
static void server_test_stream_failed_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_stream_fail (http_receive);

	(void) __atomic_add_fetch (&nonblocking_done, 1, __ATOMIC_SEQ_CST);

}

// GET /stream/aborted, the handler aborts the stream after the send that failed, when its client already read
static void server_test_stream_aborted_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_stream_fail (http_receive);

	(void) __atomic_add_fetch (&nonblocking_done, 1, __ATOMIC_SEQ_CST);
	server_test_wait_count (&stream_read, 1);

	test_check_unsigned_eq (http_response_stream_abort (http_receive), 0, NULL);

}

// GET /nonblocking/file
static void server_test_nonblocking_file_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const double start = server_test_nonblocking_start (http_receive);

	server_test_nonblocking_end (start, http_response_send_file (http_receive, HTTP_STATUS_OK, server_test_file));

}

// the stream of pieces starts with a big one, the handlers that reached its last piece, the test lets it go, and
// the ones that ended and that failed
static bool parts_first = false;
static unsigned int parts_ready = 0;
static bool parts_go = false;
static unsigned int parts_ended = 0;
static unsigned int parts_failed = 0;

#define SERVER_TEST_PARTS						200
#define SERVER_TEST_PART_SIZE					((size_t) 1 << 14)
#define SERVER_TEST_PART_FIRST					((size_t) 1 << 20)
#define SERVER_TEST_PART_INTERVAL				20000000L
#define SERVER_TEST_PARTS_POLL					10000000L
#define SERVER_TEST_PARTS_POLLS				3000

// GET /parts, a stream: a big piece, when the test asks for it; many small ones, one after the other; and a big one
// when the test lets it go
static void server_test_parts_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_ptr (response);

	u8 result = http_response_stream_begin (http_receive, response);
	http_response_delete (response);

	if (!result && __atomic_load_n (&parts_first, __ATOMIC_SEQ_CST)) {
		result = http_response_stream_write (http_receive, big_response, SERVER_TEST_PART_FIRST);
	}

	for (unsigned int idx = 0; !result && (idx < SERVER_TEST_PARTS); idx++) {
		result = http_response_stream_write (http_receive, big_response, SERVER_TEST_PART_SIZE);
		server_test_sleep (SERVER_TEST_PART_INTERVAL);
	}

	(void) __atomic_add_fetch (&parts_ready, 1, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; !__atomic_load_n (&parts_go, __ATOMIC_SEQ_CST) && (idx < SERVER_TEST_PARTS_POLLS); idx++) {
		server_test_sleep (SERVER_TEST_PARTS_POLL);
	}

	if (!result) result = http_response_stream_write (http_receive, big_response, SERVER_TEST_BIG_RESPONSE_SIZE);
	if (!result) result = http_response_stream_end (http_receive);

	if (result) (void) __atomic_add_fetch (&parts_failed, 1, __ATOMIC_SEQ_CST);
	(void) __atomic_add_fetch (&parts_ended, 1, __ATOMIC_SEQ_CST);

}

// the handlers of the stream with a pause that sent its first piece, the test lets it go on, and the ones that
// ended and that failed
static unsigned int pause_ready = 0;
static bool pause_go = false;
static unsigned int pause_ended = 0;
static unsigned int pause_failed = 0;

// the first piece of the stream with a pause: little for the time of the pause, and more than its socket takes at
// once with the buffer to send that its handler gives it
#define SERVER_TEST_PAUSE_FIRST					((size_t) 1 << 15)
#define SERVER_TEST_PAUSE_BUFFER				(1 << 13)

// a first piece that fits in the buffers of its socket, so no thread waits for it, and that is more than a client
// with a small buffer takes of it: the piece after the pause waits for a client that confirms nothing
#define SERVER_TEST_PAUSE_FITS					((size_t) 12288)
static bool pause_fits = false;

// a start that its client takes as it is written: each part is written once the kernel of the client confirmed the one
// before, so no thread waits for its client in it
#define SERVER_TEST_PAUSE_START_PARTS			64
#define SERVER_TEST_PAUSE_START_PART			((size_t) 1 << 16)
#define SERVER_TEST_PAUSE_START_POLLS			5000
#define SERVER_TEST_PAUSE_START_POLL			1000000L
#define SERVER_TEST_PAUSE_START_REST			10000000L
static bool pause_starts = false;

// the bytes before that start, whose thread waits for its client
static size_t pause_waits = 0;
#define SERVER_TEST_PAUSE_LARGE				(1 << 20)

static u8 server_test_pause_start (const HttpReceive *http_receive) {

	const int fd = http_receive_get_sock_fd (http_receive);

	u8 result = 0;
	for (unsigned int part = 0; !result && (part < SERVER_TEST_PAUSE_START_PARTS); part++) {
		result = http_response_stream_write (http_receive, big_response, SERVER_TEST_PAUSE_START_PART);

		int queued = 1;
		for (unsigned int idx = 0; (queued > 0) && (idx < SERVER_TEST_PAUSE_START_POLLS); idx++) {
			test_check_int_eq (ioctl (fd, SIOCOUTQ, &queued), 0, NULL);
			if (queued > 0) server_test_sleep (SERVER_TEST_PAUSE_START_POLL);
		}

		test_check_int_eq (queued, 0, "a client did not take the start of its response");

		// all of it takes longer than the time that is not of the client between two waits
		server_test_sleep (SERVER_TEST_PAUSE_START_REST);
	}

	return result;

}

// GET /pause, a stream: a first piece, nothing until the test lets it go on, as a handler that works on what comes
// next, and a big piece
static void server_test_pause_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_ptr (response);

	u8 result = http_response_stream_begin (http_receive, response);
	http_response_delete (response);

	const bool fits = __atomic_load_n (&pause_fits, __ATOMIC_SEQ_CST);

	const bool start = __atomic_load_n (&pause_starts, __ATOMIC_SEQ_CST);

	// its thread waits for its client in its first piece, with few bytes: the time of the pause is what is tested
	if (!fits && !start) {
		const int size = SERVER_TEST_PAUSE_BUFFER;
		(void) setsockopt (http_receive_get_sock_fd (http_receive), SOL_SOCKET, SO_SNDBUF, &size, sizeof (int));
	}

	// with a small buffer its thread waits for its client in them, and with a large one it does not in what follows
	const size_t waits = __atomic_load_n (&pause_waits, __ATOMIC_SEQ_CST);
	if (!result && start && waits) {
		const int fd = http_receive_get_sock_fd (http_receive);

		int size = SERVER_TEST_PAUSE_BUFFER;
		(void) setsockopt (fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (int));

		result = http_response_stream_write (http_receive, big_response, waits);

		size = SERVER_TEST_PAUSE_LARGE;
		(void) setsockopt (fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (int));
	}

	if (!result && start) result = server_test_pause_start (http_receive);

	else if (!result) {
		result = http_response_stream_write (
			http_receive, big_response, fits ? SERVER_TEST_PAUSE_FITS : SERVER_TEST_PAUSE_FIRST
		);
	}

	(void) __atomic_add_fetch (&pause_ready, 1, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; !__atomic_load_n (&pause_go, __ATOMIC_SEQ_CST) && (idx < SERVER_TEST_PARTS_POLLS); idx++) {
		server_test_sleep (SERVER_TEST_PARTS_POLL);
	}

	if (!result) result = http_response_stream_write (http_receive, big_response, SERVER_TEST_BIG_RESPONSE_SIZE);
	if (!result) result = http_response_stream_end (http_receive);

	if (result) (void) __atomic_add_fetch (&pause_failed, 1, __ATOMIC_SEQ_CST);
	(void) __atomic_add_fetch (&pause_ended, 1, __ATOMIC_SEQ_CST);

}

// GET /nap, a handler that takes a second
static void server_test_nap_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) sleep (1);

	(void) http_response_send (oki_doki, http_receive);

}

// GET /file
static void server_test_file_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_send_file (http_receive, HTTP_STATUS_OK, server_test_file);

}

// GET /zero/file, in a child process, closes its stdin so the file is opened as fd 0
static void server_test_zero_file_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) close (STDIN_FILENO);

	(void) http_response_send_file (http_receive, HTTP_STATUS_OK, server_test_file);

}

// GET /zero/video, in a child process, closes its stdin so the video is opened as fd 0
static void server_test_zero_video_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) close (STDIN_FILENO);

	(void) http_response_handle_video (http_receive, server_test_file);

}

// GET /nonblocking/video
static void server_test_nonblocking_video_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const double start = server_test_nonblocking_start (http_receive);

	server_test_nonblocking_end (start, http_response_handle_video (http_receive, server_test_file));

}

// GET /deadline/big, in the blocking socket of the connection, the client never reads it
static void server_test_deadline_big_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const double start = server_test_now ();

	server_test_nonblocking_end (
		start,
		http_response_render_text (http_receive, HTTP_STATUS_OK, big_response, SERVER_TEST_BIG_RESPONSE_SIZE)
	);

}

// GET /deadline/stream, each piece has its own deadline
static void server_test_deadline_stream_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const double start = server_test_now ();

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_ptr (response);

	u8 result = http_response_stream_begin (http_receive, response);
	for (size_t sent = 0; !result && (sent < SERVER_TEST_BIG_RESPONSE_SIZE); sent += SERVER_TEST_STREAM_PIECE) {
		result = http_response_stream_write (http_receive, big_response, SERVER_TEST_STREAM_PIECE);
	}

	http_response_delete (response);

	server_test_nonblocking_end (start, result);

}

// the failed responses of the cerver when the endless one ended
static unsigned int endless_failed_responses = 0;

// GET /deadline/endless, a response that only ends when a piece can not be sent
static void server_test_deadline_endless_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const double start = server_test_now ();

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_ptr (response);

	u8 result = http_response_stream_begin (http_receive, response);
	const double limit = test_wait_limit ();
	while (!result) {
		test_wait_check (limit, "the end of the stream that nobody reads");

		result = http_response_stream_write (http_receive, "event", sizeof ("event") - 1);
		if (!result) server_test_sleep (SERVER_TEST_ENDLESS_INTERVAL);
	}

	http_response_delete (response);

	const size_t n_failed = CERVER_STATS_GET (http_receive->http_cerver->n_failed_responses);
	__atomic_store_n (&endless_failed_responses, (unsigned int) n_failed, __ATOMIC_SEQ_CST);

	server_test_nonblocking_end (start, result);

}

// GET /deadline/late, the test opens the gate when the cerver is stopping
static void server_test_deadline_late_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	server_test_block_wait ();

	server_test_deadline_big_handler (http_receive, request);

}

// GET /deadline/late/file, a file that fits in the socket
static void server_test_deadline_late_file_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_block_wait ();

	const double start = server_test_now ();

	server_test_nonblocking_end (
		start, http_response_send_file (http_receive, HTTP_STATUS_OK, "./test/web/public/index.html")
	);

}

// GET /deadline/video, its header and its file are sent with the same deadline
static void server_test_deadline_video_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const double start = server_test_now ();

	server_test_nonblocking_end (start, http_response_handle_video (http_receive, server_test_file));

}

#pragma endregion

#pragma region server

typedef struct ServerTestOptions {

	u16 threads;
	unsigned int queue_size;

	CerverOverloadPolicy overload_policy;

	CerverDrainPolicy drain_policy;
	u32 drain_timeout;

	u32 send_timeout;

	unsigned int headers_timeout;
	unsigned int request_timeout;

	CerverHandlerType handler_type;

	// milliseconds of all the sends of a response, 0 uses send_timeout
	unsigned int response_send_timeout;

	// the value of the default Cache-Control header of the responses of the cerver, NULL for none
	const char *default_header;

	// the max body size of its requests, 0 keeps the default
	size_t max_body_size;

	// the files of its requests stay when they are done
	bool keep_uploads;

	// what only a cerver with event loops uses:
	// the secs that a request waits for a place in the thpool, a negative value keeps the default
	int overload_wait_timeout;

	// its I/O threads and its limit of connections, 0 keeps the defaults
	unsigned int io_threads;
	unsigned int max_connections;

	// the connections are kept for more requests
	bool keep_alive;

	// it also has a health listener, in a port of the kernel
	bool health;

	// the milliseconds that an idle connection is kept, 0 keeps the default
	unsigned int keep_alive_timeout;

	// the milliseconds that a request can wait for a thread, 0 for no time
	u32 queue_timeout;

	// a pool whose threads wait for clients that do not read ends one of their responses, false keeps the default
	bool send_relief;

	// the tests of the send deadline that is renewed: the milliseconds of a send timeout that counts as the default
	// one, that nobody chose, 0 for none; the renewal is off; the most milliseconds of all the sends of a response, 0
	// keeps the default; and the bytes per second that a client has to take, 0 keeps the default
	unsigned int renewed_send_timeout;
	// the send timeout of the cerver, that server_test_cerver_create () always sets, counts as one that nobody chose
	bool send_timeout_unchosen;
	bool send_progress_off;
	unsigned int send_max;
	u64 send_min_rate;

} ServerTestOptions;

typedef struct ServerTest {

	Cerver *cerver;
	u16 port;

	pthread_t thread;
	u8 start_result;
	bool started;

} ServerTest;

// how the cervers of the tests that run now handle their connections,
// every test runs with a thread for each connection and with event loops
static CerverHandlerType server_test_handler_type = CERVER_HANDLER_TYPE_THREADS;

static ServerTestOptions server_test_options_default (void) {

	ServerTestOptions options = {
		1, 1,
		CERVER_OVERLOAD_POLICY_WAIT,
		CERVER_DRAIN_POLICY_RUN, SERVER_TEST_DRAIN_TIMEOUT,
		CERVER_DEFAULT_SEND_TIMEOUT,
		HTTP_CERVER_DEFAULT_HEADERS_TIMEOUT, HTTP_CERVER_DEFAULT_REQUEST_TIMEOUT,
		server_test_handler_type,
		0,
		NULL, 0,
		false,
		SERVER_TEST_DEFAULT_WAIT_TIMEOUT, 0, 0,
		false,
		false,
		0,
		0,
		false,
		0, false, false, 0, 0
	};

	return options;

}

static void *server_test_thread (void *server_ptr) {

	ServerTest *server = (ServerTest *) server_ptr;

	server->start_result = cerver_start (server->cerver);

	return NULL;

}

// a byte of the large response, so a part sent twice or skipped is found
static char server_test_large_byte (const size_t position) {

	return (char) ('a' + (position % SERVER_TEST_LARGE_ALPHABET));

}

// sends a response bigger than the socket buffer, in many partial writes
// returns 0 on success, 1 on error
static u8 server_test_large_send (const HttpReceive *http_receive) {

	u8 retval = 1;

	char *body = (char *) malloc (SERVER_TEST_LARGE_RESPONSE_SIZE);
	if (body) {
		for (size_t idx = 0; idx < SERVER_TEST_LARGE_RESPONSE_SIZE; idx++) {
			body[idx] = server_test_large_byte (idx);
		}

		// the response is never compiled, so it is sent from its header and its data
		HttpResponse *response = http_response_create (HTTP_STATUS_OK, body, SERVER_TEST_LARGE_RESPONSE_SIZE);
		if (response) {
			(void) http_response_add_content_length_header (response, SERVER_TEST_LARGE_RESPONSE_SIZE);
			retval = http_response_send (response, http_receive);
			http_response_delete (response);
		}

		free (body);
	}

	return retval;

}

// GET /group/large
static void server_test_large_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) server_test_large_send (http_receive);

}

// the name of the thread that ran the last custom authentication and the last handler of /secure,
// written by the threads of the cerver and read by the test
static pthread_mutex_t server_test_names_mutex = PTHREAD_MUTEX_INITIALIZER;
static char server_test_authentication_thread[SERVER_TEST_THREAD_NAME_SIZE] = { 0 };
static char server_test_handler_thread[SERVER_TEST_THREAD_NAME_SIZE] = { 0 };

// keeps the name of the thread that calls it
static void server_test_thread_name_take (char *destination) {

	(void) pthread_mutex_lock (&server_test_names_mutex);
	(void) prctl (PR_GET_NAME, destination);
	(void) pthread_mutex_unlock (&server_test_names_mutex);

}

static void server_test_thread_name_clear (char *name) {

	(void) pthread_mutex_lock (&server_test_names_mutex);
	name[0] = '\0';
	(void) pthread_mutex_unlock (&server_test_names_mutex);

}

static bool server_test_thread_name_is_empty (const char *name) {

	(void) pthread_mutex_lock (&server_test_names_mutex);
	const bool empty = (name[0] == '\0');
	(void) pthread_mutex_unlock (&server_test_names_mutex);

	return empty;

}

// returns whether the thread that was kept is one of a thpool
static bool server_test_thread_name_is_pool (const char *name) {

	(void) pthread_mutex_lock (&server_test_names_mutex);
	const bool is_pool = !strncmp (name, SERVER_TEST_POOL_THREAD_PREFIX, strlen (SERVER_TEST_POOL_THREAD_PREFIX));
	(void) pthread_mutex_unlock (&server_test_names_mutex);

	return is_pool;

}

static const char *server_test_valid_authorization = { "Bearer server-test" };

// the custom authentication of /secure: a method of the application that can wait
static unsigned int server_test_authentication (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;

	server_test_thread_name_take (server_test_authentication_thread);

	const String *authorization = http_request_get_header (request, HTTP_HEADER_AUTHORIZATION);

	return (authorization && !strcmp (authorization->str, server_test_valid_authorization)) ? 0 : 1;

}

// GET /secure/ok
static void server_test_secure_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_thread_name_take (server_test_handler_thread);

	(void) http_response_send (oki_doki, http_receive);

}

// POST /upload, the files of its request are deleted when it ends
static void server_test_upload_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_send (oki_doki, http_receive);

}

// reads the body of its request by pieces and answers what it read: its bytes, their sum, the errno that ended it
// and whether the request has the trailer that the clients send
static void server_test_pieces_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	char piece[SERVER_TEST_PIECE_SIZE];

	size_t total = 0;
	unsigned long sum = 0;

	ssize_t bytes = 0;
	while ((bytes = http_request_body_read ((HttpRequest *) request, piece, sizeof (piece))) > 0) {
		total += (size_t) bytes;

		for (ssize_t idx = 0; idx < bytes; idx++) sum += (unsigned char) piece[idx];
	}

	const int error = (bytes < 0) ? errno : 0;

	size_t length = 0;
	const bool trailer = http_request_get_trailer (request, "X-Checksum", &length) ? true : false;

	char text[SERVER_TEST_PIECES_TEXT_SIZE];
	(void) snprintf (
		text, sizeof (text), "read %zu sum %lu error %d trailer %d end", total, sum, error, trailer ? 1 : 0
	);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, text, strlen (text));

}

// POST /pieces/unread, answers without reading the body of its request
static void server_test_unread_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_send (oki_doki, http_receive);

}

// POST /pieces/late, answers in the last second of the drain of its cerver, without reading the body of its request
static void server_test_late_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_wait_until (__atomic_load_n (&http_receive->cr->cerver->drain_expired, __ATOMIC_SEQ_CST));

	server_test_sleep (SERVER_TEST_ENDLESS_INTERVAL);

	(void) http_response_send (oki_doki, http_receive);

}

// when the response of the route before was sent
static double server_late_response = 0;

// POST /pieces/before, answers just before the last second of the drain of its cerver, without reading that body
static void server_test_before_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_wait_until (__atomic_load_n (&http_receive->http_cerver->drain_expired, __ATOMIC_SEQ_CST));

	(void) sleep (SERVER_TEST_BEFORE_SECONDS);
	server_test_sleep (SERVER_TEST_BEFORE_INTERVAL);

	server_late_response = server_test_now ();

	(void) http_response_send (oki_doki, http_receive);

}

// a connection that is kept: the thread of the pool answers its first request, whose client is slow; the response of
// the second one is deferred, a thread of the test starts it as a stream, and the handler of another request, in the
// same thread of the pool, sends a large piece of it
#define SERVER_TEST_KEPT_FIRST_SIZE				((size_t) 1 << 17)
#define SERVER_TEST_KEPT_PIECE_SIZE				((size_t) 1 << 22)
#define SERVER_TEST_KEPT_SMALL_BUFFER			8192
#define SERVER_TEST_KEPT_BUFFER					(1 << 17)

static const HttpReceive *kept_first = NULL;
static const HttpReceive *kept_stream = NULL;
static unsigned int kept_started = 0;
static unsigned int kept_done = 0;
static unsigned int kept_failed = 0;

static void server_test_kept_buffer (const HttpReceive *http_receive, const int size) {

	(void) setsockopt (http_receive->cr->connection->socket->sock_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (int));

}

// GET /kept/first: little of its response is left for the kernel when its last wait ends
static void server_test_kept_first_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	__atomic_store_n (&kept_first, http_receive, __ATOMIC_SEQ_CST);

	server_test_kept_buffer (http_receive, SERVER_TEST_KEPT_SMALL_BUFFER);

	if (http_response_render_text (http_receive, HTTP_STATUS_OK, big_response, SERVER_TEST_KEPT_FIRST_SIZE)) {
		(void) __atomic_add_fetch (&kept_failed, 1, __ATOMIC_SEQ_CST);
	}

}

// GET /kept/stream: its response is deferred
static void server_test_kept_stream_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_kept_buffer (http_receive, SERVER_TEST_KEPT_BUFFER);

	test_check_unsigned_eq (http_receive_defer (http_receive), 0, NULL);

	__atomic_store_n (&kept_stream, http_receive, __ATOMIC_SEQ_CST);

}

// GET /kept/piece: a piece of the stream of the other request
static void server_test_kept_piece_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) __atomic_add_fetch (&kept_started, 1, __ATOMIC_SEQ_CST);

	const HttpReceive *stream = __atomic_load_n (&kept_stream, __ATOMIC_SEQ_CST);
	if (http_response_stream_write (stream, big_response, SERVER_TEST_KEPT_PIECE_SIZE)) {
		(void) __atomic_add_fetch (&kept_failed, 1, __ATOMIC_SEQ_CST);
	}

	(void) __atomic_add_fetch (&kept_done, 1, __ATOMIC_SEQ_CST);

	(void) http_response_send (oki_doki, http_receive);

}

static void server_test_pieces_routes (HttpCerver *http_cerver) {

	HttpGroup *pieces = http_cerver_group_create (http_cerver, "pieces");
	http_group_set_body_streaming (pieces, true);

	HttpEndpoint *sum = http_group_post (pieces, "sum", server_test_pieces_handler);
	test_check_ptr (sum);
	http_endpoint_set_max_body_size (sum, SERVER_TEST_PIECES_BODY_SIZE);

	HttpEndpoint *limited = http_group_post (pieces, "limited", server_test_pieces_handler);
	test_check_ptr (limited);
	http_endpoint_set_max_body_size (limited, SERVER_TEST_LIMITED_BODY_SIZE);

	HttpEndpoint *unread = http_group_post (pieces, "unread", server_test_unread_handler);
	test_check_ptr (unread);
	http_endpoint_set_max_body_size (unread, SERVER_TEST_PIECES_BODY_SIZE);

	HttpEndpoint *late = http_group_post (pieces, "late", server_test_late_handler);
	test_check_ptr (late);
	http_endpoint_set_max_body_size (late, SERVER_TEST_PIECES_BODY_SIZE);

	HttpEndpoint *before = http_group_post (pieces, "before", server_test_before_handler);
	test_check_ptr (before);
	http_endpoint_set_max_body_size (before, SERVER_TEST_PIECES_BODY_SIZE);

	HttpEndpoint *secure = http_group_post (pieces, "secure", server_test_pieces_handler);
	test_check_ptr (secure);
	http_endpoint_set_auth (secure, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (secure, server_test_authentication);

}

// a response that was compiled before the cerver that sends it was known
static void server_test_compiled_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_json_key_value (HTTP_STATUS_OK, "oki", "doki");
	test_check_ptr (response);
	test_check_ptr (response->res);

	(void) http_response_send (response, http_receive);
	http_response_delete (response);

}

// a response that was compiled with its own value of the default header
static void server_test_compiled_own_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_ptr (response);
	test_check_unsigned_eq (http_response_header_set (response, HTTP_HEADER_CACHE_CONTROL, "max-age=64"), 0, NULL);
	test_check_unsigned_eq (http_response_add_content_length_header (response, 0), 0, NULL);
	test_check_unsigned_eq (http_response_compile (response), 0, NULL);

	(void) http_response_send (response, http_receive);
	http_response_delete (response);

}

// each method that creates a response & sends it, by its number
static void server_test_shortcut_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const char *json = "{ \"oki\": \"doki\" }";
	const size_t json_len = strlen (json);

	const String *number = http_request_get_param (request, "number");
	test_check_ptr (number);

	u8 result = 1;
	switch (atoi (number->str)) {
		case 0: result = http_response_create_and_send (HTTP_STATUS_OK, json, json_len, http_receive); break;
		case 1: result = http_response_render_text (http_receive, HTTP_STATUS_OK, "oki", 3); break;
		case 2: result = http_response_render_json (http_receive, HTTP_STATUS_OK, json, json_len); break;
		case 3: result = http_response_json_int_value_send (http_receive, HTTP_STATUS_OK, "oki", 1); break;
		case 4: result = http_response_json_large_int_value_send (http_receive, HTTP_STATUS_OK, "oki", 1); break;
		case 5: result = http_response_json_real_value_send (http_receive, HTTP_STATUS_OK, "oki", 1.5); break;
		case 6: result = http_response_json_bool_value_send (http_receive, HTTP_STATUS_OK, "oki", true); break;
		case 7: result = http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "oki"); break;
		case 8: result = http_response_json_key_value_send (http_receive, HTTP_STATUS_OK, "oki", "doki"); break;
		case 9: result = http_response_json_custom_send (http_receive, HTTP_STATUS_OK, json); break;
		case 10: result = http_response_json_custom_reference_send (http_receive, HTTP_STATUS_OK, json, json_len); break;
		default: break;
	}

	test_check_unsigned_eq (result, 0, NULL);

}

static void server_test_routes (HttpCerver *http_cerver) {

	server_test_pieces_routes (http_cerver);

	HttpRoute *ok_route = http_route_create (REQUEST_METHOD_GET, "ok", server_test_ok_handler);
	http_cerver_route_register (http_cerver, ok_route);

	HttpGroup *secure = http_cerver_group_create (http_cerver, "secure");
	http_group_set_auth (secure, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_group_set_authentication_handler (secure, server_test_authentication);
	test_check_ptr (http_group_get (secure, "ok", server_test_secure_handler));
	test_check_ptr (http_group_post (secure, "echo", server_test_echo_handler));

	HttpGroup *files = http_cerver_group_create (http_cerver, "files");
	HttpEndpoint *upload = http_group_post (files, "upload", server_test_upload_handler);
	test_check_ptr (upload);
	http_endpoint_set_modifier (upload, HTTP_ROUTE_MODIFIER_MULTI_PART);

	http_cerver_set_uploads_path (http_cerver, SERVER_TEST_UPLOADS_PATH);
	http_cerver_set_default_uploads_filename_generator (http_cerver);
	http_cerver_set_uploads_delete_when_done (http_cerver, true);

	HttpRoute *created_route = http_route_create (REQUEST_METHOD_GET, "created", server_test_created_handler);
	http_cerver_route_register (http_cerver, created_route);

	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "compiled", server_test_compiled_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "compiled-own", server_test_compiled_own_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "shortcut/:number", server_test_shortcut_handler));

	HttpRoute *twice_route = http_route_create (REQUEST_METHOD_GET, "twice", server_test_twice_handler);
	http_cerver_route_register (http_cerver, twice_route);

	HttpRoute *block_route = http_route_create (REQUEST_METHOD_GET, "block", server_test_block_handler);
	http_cerver_route_register (http_cerver, block_route);

	HttpRoute *end_route = http_route_create (REQUEST_METHOD_GET, "end", server_test_end_handler);
	http_cerver_route_register (http_cerver, end_route);

	HttpRoute *sent_end_route = http_route_create (REQUEST_METHOD_GET, "sent/end", server_test_sent_end_handler);
	http_cerver_route_register (http_cerver, sent_end_route);

	HttpRoute *behind_route = http_route_create (REQUEST_METHOD_GET, "behind", server_test_behind_handler);
	http_cerver_route_register (http_cerver, behind_route);

	HttpRoute *block_end_route = http_route_create (REQUEST_METHOD_GET, "block/end", server_test_block_end_handler);
	http_cerver_route_register (http_cerver, block_end_route);

	HttpRoute *block_sent_route = http_route_create (REQUEST_METHOD_GET, "block/sent", server_test_block_sent_handler);
	http_cerver_route_register (http_cerver, block_sent_route);

	HttpRoute *big_route = http_route_create (REQUEST_METHOD_GET, "big", server_test_big_handler);
	http_cerver_route_register (http_cerver, big_route);

	// a test can give the stream by pieces a pool of its own, with event loops
	const unsigned int pieces_pool = __atomic_load_n (&big_pieces_pool, __ATOMIC_SEQ_CST);
	if (pieces_pool) {
		test_check_ptr (http_cerver_pool_create (http_cerver, big_pieces_pool_name, SERVER_TEST_BIG_PIECES_THREADS));
	}

	HttpRoute *big_pieces_route = http_route_create (REQUEST_METHOD_GET, "big-pieces", server_test_big_pieces_handler);
	if (pieces_pool) http_route_set_pool (big_pieces_route, big_pieces_pool_name);
	http_cerver_route_register (http_cerver, big_pieces_route);

	HttpRoute *big_pieces_held_route = http_route_create (
		REQUEST_METHOD_GET, "big-pieces-held", server_test_big_pieces_held_handler
	);
	http_cerver_route_register (http_cerver, big_pieces_held_route);

	HttpRoute *held_route = http_route_create (REQUEST_METHOD_GET, "held", server_test_held_handler);
	http_cerver_route_register (http_cerver, held_route);

	HttpRoute *busy_route = http_route_create (REQUEST_METHOD_GET, "busy", server_test_busy_handler);
	if (pieces_pool > 1) http_route_set_pool (busy_route, big_pieces_pool_name);
	http_cerver_route_register (http_cerver, busy_route);

	HttpRoute *file_route = http_route_create (REQUEST_METHOD_GET, "file", server_test_file_handler);
	http_cerver_route_register (http_cerver, file_route);

	HttpRoute *parts_route = http_route_create (REQUEST_METHOD_GET, "parts", server_test_parts_handler);
	http_cerver_route_register (http_cerver, parts_route);

	HttpRoute *pause_route = http_route_create (REQUEST_METHOD_GET, "pause", server_test_pause_handler);
	http_cerver_route_register (http_cerver, pause_route);

	HttpRoute *nap_route = http_route_create (REQUEST_METHOD_GET, "nap", server_test_nap_handler);
	http_cerver_route_register (http_cerver, nap_route);

	HttpRoute *echo_route = http_route_create (REQUEST_METHOD_POST, "echo", server_test_echo_handler);
	http_cerver_route_register (http_cerver, echo_route);

	HttpRoute *huge_route = http_route_create (REQUEST_METHOD_POST, "huge", server_test_huge_handler);
	http_cerver_route_register (http_cerver, huge_route);

	HttpGroup *group = http_cerver_group_create (http_cerver, "group");
	test_check_ptr (http_group_get (group, "large", server_test_large_handler));

	HttpRoute *unanswered_route = http_route_create (REQUEST_METHOD_GET, "unanswered", server_test_unanswered_handler);
	http_cerver_route_register (http_cerver, unanswered_route);

	HttpRoute *gone_route = http_route_create (REQUEST_METHOD_GET, "gone", server_test_gone_handler);
	http_cerver_route_register (http_cerver, gone_route);

	HttpGroup *nonblocking = http_cerver_group_create (http_cerver, "nonblocking");
	test_check_ptr (http_group_get (nonblocking, "large", server_test_nonblocking_large_handler));
	test_check_ptr (http_group_get (nonblocking, "big", server_test_nonblocking_big_handler));
	test_check_ptr (http_group_get (nonblocking, "file", server_test_nonblocking_file_handler));
	test_check_ptr (http_group_get (nonblocking, "video", server_test_nonblocking_video_handler));

	HttpGroup *kept = http_cerver_group_create (http_cerver, "kept");
	test_check_ptr (http_group_get (kept, "first", server_test_kept_first_handler));
	test_check_ptr (http_group_get (kept, "stream", server_test_kept_stream_handler));
	test_check_ptr (http_group_get (kept, "piece", server_test_kept_piece_handler));

	HttpGroup *stream = http_cerver_group_create (http_cerver, "stream");
	test_check_ptr (http_group_get (stream, "failed", server_test_stream_failed_handler));
	test_check_ptr (http_group_get (stream, "aborted", server_test_stream_aborted_handler));

	HttpGroup *deadline = http_cerver_group_create (http_cerver, "deadline");
	test_check_ptr (http_group_get (deadline, "big", server_test_deadline_big_handler));
	test_check_ptr (http_group_get (deadline, "video", server_test_deadline_video_handler));
	test_check_ptr (http_group_get (deadline, "stream", server_test_deadline_stream_handler));
	test_check_ptr (http_group_get (deadline, "endless", server_test_deadline_endless_handler));
	test_check_ptr (http_group_get (deadline, "late", server_test_deadline_late_handler));
	test_check_ptr (http_group_get (deadline, "late/file", server_test_deadline_late_file_handler));

	HttpGroup *zero = http_cerver_group_create (http_cerver, "zero");
	test_check_ptr (http_group_get (zero, "file", server_test_zero_file_handler));
	test_check_ptr (http_group_get (zero, "video", server_test_zero_video_handler));

}

static Cerver *server_test_cerver_create (
	const u16 port, const ServerTestOptions *options
) {

	Cerver *cerver = cerver_create_web ("server-test", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, options->handler_type);
	cerver_set_reusable_address_flags (cerver, true);

	cerver_set_thpool_n_threads (cerver, options->threads);
	cerver_set_thpool_queue_size (cerver, options->queue_size);
	cerver_set_overload_policy (cerver, options->overload_policy);
	cerver_set_drain_policy (cerver, options->drain_policy);
	cerver_set_drain_timeout (cerver, options->drain_timeout);
	cerver_set_send_timeout (cerver, options->send_timeout);

	if (options->overload_wait_timeout >= 0) {
		cerver_set_overload_wait_timeout (cerver, (u32) options->overload_wait_timeout);
	}

	cerver_set_io_threads (cerver, options->io_threads);
	cerver_set_max_connections (cerver, options->max_connections);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_headers_timeout (http_cerver, options->headers_timeout);
	http_cerver_set_request_timeout (http_cerver, options->request_timeout);
	http_cerver_set_send_timeout_milliseconds (http_cerver, options->response_send_timeout);

	if (options->send_relief) http_cerver_set_send_pressure_relief (http_cerver, true);

	if (options->max_body_size) http_cerver_set_max_body_size (http_cerver, options->max_body_size);

	if (options->queue_timeout) http_cerver_set_queue_timeout (http_cerver, options->queue_timeout);

	if (options->default_header) {
		test_check_unsigned_eq (
			http_cerver_add_responses_header (http_cerver, HTTP_HEADER_CACHE_CONTROL, options->default_header), 0, NULL
		);
	}

	// the clients of these tests read each response until the cerver closes its connection,
	// the connections that are kept have their own tests (keepalive.c)
	http_cerver_set_keep_alive (http_cerver, options->keep_alive);

	// the send deadline is only renewed with the send timeout that nobody chose, 32 seconds: a test can not wait for
	// some of them, so it writes a short one in the fields, and takes back that it was set, as
	// cerver_set_send_timeout () above did; no function of the library does this, on purpose
	if (options->renewed_send_timeout) {
		http_cerver->send_timeout = test_milliseconds (options->renewed_send_timeout);
		http_cerver->send_timeout_set = false;
		cerver->send_timeout_set = false;
	}

	if (options->send_timeout_unchosen) cerver->send_timeout_set = false;

	if (options->send_progress_off) http_cerver_set_send_progress (http_cerver, false);
	if (options->send_max) http_cerver_set_send_max_milliseconds (http_cerver, test_milliseconds (options->send_max));
	if (options->send_min_rate) http_cerver_set_send_pressure_min_rate (http_cerver, options->send_min_rate);
	http_cerver_set_keep_alive_timeout_milliseconds (http_cerver, options->keep_alive_timeout);

	if (options->health) {
		test_check_unsigned_eq (http_cerver_set_health_listener (http_cerver, NULL, 0), 0, NULL);
	}

	server_test_routes (http_cerver);

	if (options->keep_uploads) http_cerver_set_uploads_delete_when_done (http_cerver, false);

	return cerver;

}

static int server_test_connect_once (const u16 port) {

	int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, "socket () failed");

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	(void) inet_pton (AF_INET, SERVER_TEST_ADDRESS, &address.sin_addr);

	if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
		(void) close (fd);
		fd = -1;
	}

	return fd;

}

static int server_test_connect (const u16 port) {

	int fd = -1;
	for (unsigned int i = 0; (i < SERVER_TEST_CONNECT_RETRIES) && (fd < 0); i++) {
		fd = server_test_connect_once (port);
		if (fd < 0) server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	test_check (fd > -1, "failed to connect to the test cerver");

	(void) sock_set_timeout (fd, SERVER_TEST_RECEIVE_TIMEOUT);

	return fd;

}

static void server_test_send (const int fd, const char *data);

static size_t server_test_read (const int fd, char *response);

static void server_test_send_all (const int fd, const char *data, const size_t size);

static void server_test_wait_idle (Cerver *cerver);

static ServerTest *server_test_start (const ServerTestOptions *options) {

	ServerTest *server = (ServerTest *) calloc (1, sizeof (ServerTest));
	test_check_ptr (server);

	server->port = (u16) server_test_port++;
	server->cerver = server_test_cerver_create (server->port, options);

	test_check_int_eq (pthread_create (&server->thread, NULL, server_test_thread, server), 0, NULL);
	server->started = true;

	// waits until the cerver is listening and has handled a complete request
	int fd = server_test_connect (server->port);
	server_test_send (fd, last_request);
	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	// a test that waits for a busy thread does not find the one of that request
	server_test_wait_idle (server->cerver);

	return server;

}

// cerver_start () must return in time after it was asked to stop
static void server_test_join (ServerTest *server) {

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += SERVER_TEST_JOIN_TIMEOUT;

	const int result = pthread_timedjoin_np (server->thread, NULL, &deadline);
	if (result) (void) fprintf (stderr, "the cerver in port %u did not stop\n", (unsigned int) server->port);
	test_check_int_eq (result, 0, NULL);
	server->started = false;

}

static void server_test_stop (ServerTest *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	server_test_join (server);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

#pragma endregion

#pragma region client

static void server_test_send (const int fd, const char *data) {

	const size_t length = strlen (data);
	test_check (send (fd, data, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

}

// reads the whole response until the cerver closes the connection
static size_t server_test_read (const int fd, char *response) {

	size_t total = 0;
	ssize_t received = 0;
	while (
		(total < (SERVER_TEST_RESPONSE_SIZE - 1))
		&& ((received = recv (fd, response + total, SERVER_TEST_RESPONSE_SIZE - 1 - total, 0)) > 0)
	) {
		total += (size_t) received;
	}

	response[total] = '\0';

	return total;

}

static bool server_test_starts_with (const char *response, const char *prefix) {

	return !strncmp (response, prefix, strlen (prefix));

}

static void server_test_expect (const int fd, const char *status) {

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);

	if (!server_test_starts_with (response, status)) {
		(void) fprintf (stderr, "expected %s - received: %s\n", status, response);
	}

	test_check (server_test_starts_with (response, status), "unexpected response status");

}

// sends a request in a new connection and checks its response
static void server_test_request (const u16 port, const char *request, const char *status) {

	int fd = server_test_connect (port);
	server_test_send (fd, request);
	server_test_expect (fd, status);
	(void) close (fd);

}

// sends the request in a new connection until its response has the status,
// a connection that the cerver closes without an answer is tried again
// returns true if the status arrived before the deadline
static bool server_test_request_until (
	const u16 port, const char *request, const char *status, const unsigned int seconds
) {

	bool answered = false;

	const double deadline = test_wait_now () + (double) seconds;
	while (!answered && (test_wait_now () < deadline)) {
		int fd = server_test_connect (port);

		// the cerver can close the connection before the request is sent
		(void) send (fd, request, strlen (request), MSG_NOSIGNAL);

		char response[SERVER_TEST_RESPONSE_SIZE];
		(void) server_test_read (fd, response);
		(void) close (fd);

		answered = server_test_starts_with (response, status);
		if (!answered) server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	return answered;

}

// returns true if the cerver has sent something to the connection
static bool server_test_has_response (const int fd) {

	struct pollfd poll_fd = { fd, POLLIN, 0 };

	return (poll (&poll_fd, 1, SERVER_TEST_POLL_TIMEOUT) > 0);

}

static double server_test_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) now.tv_sec + ((double) now.tv_nsec / 1e9);

}

#pragma endregion

#pragma region deadlines

static void server_test_connection_ends (const CerverHandlerType handler_type) {

	ServerTestOptions options = server_test_options_default ();
	options.handler_type = handler_type;
	ServerTest *server = server_test_start (&options);

	char response[SERVER_TEST_RESPONSE_SIZE];

	// by its own handler
	int fd = server_test_connect (server->port);
	server_test_send (fd, end_request);
	test_check_unsigned_eq (server_test_read (fd, response), 0, NULL);
	(void) close (fd);

	// by another thread while the request is handled: the client sees it at once, and the handler keeps its connection
	server_test_gate_reset ();
	fd = server_test_connect (server->port);
	server_test_send (fd, block_end_request);
	server_test_gate_wait_for (1);

	Connection *connection = __atomic_load_n (&server_test_blocked, __ATOMIC_ACQUIRE);
	connection_end (connection);
	connection_end (connection);
	test_check (connection->socket->sock_fd > -1, "only the thread of the request closes it");
	test_check_unsigned_eq (server_test_read (fd, response), 0, NULL);

	server_test_gate_open ();
	(void) close (fd);

	server_test_request (server->port, ok_request, status_ok);

	server_test_stop (server);

}

// a request that waits behind the one that ended its connection after its response is not handled
static void server_test_connection_ends_behind (const CerverHandlerType handler_type) {

	ServerTestOptions options = server_test_options_default ();
	options.handler_type = handler_type;
	options.keep_alive = true;
	ServerTest *server = server_test_start (&options);

	const int fd = server_test_connect (server->port);
	server_test_send (fd, end_pipelined_request);

	char response[SERVER_TEST_RESPONSE_SIZE];
	test_check (server_test_read (fd, response) > 0, "no response before the end");
	test_check (server_test_starts_with (response, status_ok), "unexpected response status");
	(void) close (fd);

	// the cerver waits for its connections
	server_test_stop (server);

	test_check_unsigned_eq (
		__atomic_load_n (&server_test_behind, __ATOMIC_SEQ_CST), 0, "the request behind was handled"
	);

}

static void test_server_connection_ends (void) {

	server_test_connection_ends (CERVER_HANDLER_TYPE_THREADS);
	server_test_connection_ends (CERVER_HANDLER_TYPE_POLL);
	server_test_connection_ends (CERVER_HANDLER_TYPE_EVENTS);

	server_test_connection_ends_behind (CERVER_HANDLER_TYPE_THREADS);
	server_test_connection_ends_behind (CERVER_HANDLER_TYPE_POLL);
	server_test_connection_ends_behind (CERVER_HANDLER_TYPE_EVENTS);

}

static void test_server_ok (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	server_test_request (server->port, ok_request, status_ok);

	server_test_stop (server);

}

// reads the whole response in a buffer of its exact maximum size
static size_t server_test_read_large (const int fd, char *response, const size_t size) {

	size_t total = 0;
	ssize_t received = 0;
	while ((total < size) && ((received = recv (fd, response + total, size - total, 0)) > 0)) {
		total += (size_t) received;
	}

	return total;

}

// sends a request in a new connection and checks a part of its response
static void server_test_request_contains (const u16 port, const char *request, const char *text) {

	int fd = server_test_connect (port);
	server_test_send (fd, request);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	if (!strstr (response, text)) (void) fprintf (stderr, "expected %s - received: %s\n", text, response);
	test_check_ptr (strstr (response, text));

}

static const char *server_test_pieces_chunked = {
	"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
	"2\r\nsh\r\n3\r\nort\r\n0\r\nX-Checksum: abc123\r\n\r\n"
};

// the handler reads the body of a request of HTTP/1.1 by pieces, with a length and with chunks
static void test_server_pieces (void) {

	const ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	server_test_request_contains (
		server->port,
		"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nshort",
		"read 5 sum 560 error 0 trailer 0 end"
	);

	server_test_request_contains (server->port, server_test_pieces_chunked, "read 5 sum 560 error 0 trailer 1 end");

	// chunks that are not valid
	server_test_request_contains (
		server->port,
		"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nsh\r\nzz\r\n",
		"error 74 trailer 0 end"
	);

	server_test_stop (server);

}

// what follows a body that was read by pieces is the next request of its connection
static void test_server_pieces_kept (void) {

	ServerTestOptions options = server_test_options_default ();
	options.keep_alive = true;
	ServerTest *server = server_test_start (&options);

	int fd = server_test_connect (server->port);
	server_test_send (fd, server_test_pieces_chunked);
	server_test_send (
		fd,
		"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nshort"
		"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n\r\nsh"
		"GET /ok HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
	);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	const char *next = strstr (response, "read 5 sum 560 error 0 trailer 1 end");
	test_check_ptr (next);
	next = strstr (next, "read 5 sum 560 error 0 trailer 0 end");
	test_check_ptr (next);
	next = strstr (next, "read 2 sum 219 error 0 trailer 0 end");
	test_check_ptr (next);
	test_check_ptr (strstr (next, "HTTP/1.1 200"));

	server_test_stop (server);

}

// a body larger than every buffer, that arrives while its handler reads it
static void test_server_pieces_large (void) {

	const ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	char *body = (char *) malloc (SERVER_TEST_PIECES_BODY_SIZE);
	test_check_ptr (body);
	(void) memset (body, 'a', SERVER_TEST_PIECES_BODY_SIZE);

	char request[SERVER_TEST_RESPONSE_SIZE];
	(void) snprintf (
		request, sizeof (request),
		"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nContent-Length: %d\r\n\r\n", SERVER_TEST_PIECES_BODY_SIZE
	);

	int fd = server_test_connect (server->port);
	server_test_send (fd, request);
	server_test_send_all (fd, body, SERVER_TEST_PIECES_BODY_SIZE / 2);
	server_test_sleep (SERVER_TEST_SHORT_SLEEP);
	server_test_send_all (fd, body, SERVER_TEST_PIECES_BODY_SIZE / 2);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	char expected[SERVER_TEST_PIECES_TEXT_SIZE];
	(void) snprintf (
		expected, sizeof (expected), "read %d sum %lu error 0",
		SERVER_TEST_PIECES_BODY_SIZE, (unsigned long) SERVER_TEST_PIECES_BODY_SIZE * 'a'
	);
	test_check_ptr (strstr (response, expected));

	free (body);

	server_test_stop (server);

}

// the client sends the body only once it was told to continue
static void test_server_pieces_continue (void) {

	const ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	int fd = server_test_connect (server->port);
	server_test_send (
		fd, "POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nExpect: 100-continue\r\nContent-Length: 5\r\n\r\n"
	);

	char interim[SERVER_TEST_RESPONSE_SIZE] = { 0 };
	test_check (recv (fd, interim, sizeof (interim) - 1, 0) > 0, "no 100 Continue");
	test_check (server_test_starts_with (interim, "HTTP/1.1 100"), "unexpected interim response");

	server_test_send (fd, "short");

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	test_check_ptr (strstr (response, "read 5 sum 560 error 0"));
	(void) close (fd);

	server_test_stop (server);

}

// a method of the application authenticates the request before its handler reads the body
static void test_server_pieces_authentication (void) {

	const ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	server_test_request_contains (
		server->port,
		"POST /pieces/secure HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer server-test\r\n"
		"Content-Length: 5\r\n\r\nshort",
		"read 5 sum 560 error 0 trailer 0 end"
	);

	server_test_request (
		server->port,
		"POST /pieces/secure HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nshort", "HTTP/1.1 401"
	);

	server_test_stop (server);

}

// a chunked body over the limit of its endpoint ends for its handler
static void test_server_pieces_limited (void) {

	const ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	server_test_request_contains (
		server->port,
		"POST /pieces/limited HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nshort\r\n0\r\n\r\n",
		"error 27 trailer 0 end"
	);

	server_test_stop (server);

}

// the client gets the whole response of a handler that did not read its body, and its connection ends:
// what is left of the body is not a request
static void test_server_pieces_unfinished (void) {

	ServerTestOptions options = server_test_options_default ();
	options.keep_alive = true;
	ServerTest *server = server_test_start (&options);

	char request[SERVER_TEST_RESPONSE_SIZE];
	(void) snprintf (
		request, sizeof (request),
		"POST /pieces/unread HTTP/1.1\r\nHost: localhost\r\nContent-Length: %d\r\n\r\nshort", SERVER_TEST_PIECES_BODY_SIZE
	);

	int fd = server_test_connect (server->port);
	server_test_send (fd, request);
	server_test_sleep (SERVER_TEST_SHORT_SLEEP);
	server_test_send (fd, "GET /ok HTTP/1.1\r\nHost: localhost\r\n\r\n");

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	test_check (server_test_starts_with (response, "HTTP/1.1 200"), "the response did not arrive");
	test_check_null_ptr (strstr (response + 1, "HTTP/1.1"));

	// the thread of the handler is free
	server_test_request (server->port, last_request, "HTTP/1.1 200");

	server_test_stop (server);

}

// the bytes of a client that are not of its body do not give more time to the read of its handler
static void test_server_pieces_drip (void) {

	ServerTestOptions options = server_test_options_default ();
	options.request_timeout = SERVER_TEST_HEADERS_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	const int fd = server_test_connect (server->port);
	server_test_send (
		fd, "POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nshort\r\n"
	);

	struct pollfd descriptor = { fd, POLLIN, 0 };

	bool answered = false;
	for (unsigned int index = 0; (index < SERVER_TEST_PIECES_DRIPS) && !answered; index++) {
		server_test_send (fd, "0");

		answered = (poll (&descriptor, 1, SERVER_TEST_PIECES_DRIP) > 0);
	}

	test_check_true (answered);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	test_check_ptr (strstr (response, "read 5 sum 560 error 110"));

	server_test_stop (server);

}

// clients that leave before the end of their body give back the threads of their handlers
static void test_server_pieces_gone (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	int fds[SERVER_TEST_PIECES_CLIENTS];
	for (unsigned int index = 0; index < SERVER_TEST_PIECES_CLIENTS; index++) {
		fds[index] = server_test_connect (server->port);
		server_test_send (fds[index], "POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nContent-Length: 50\r\n\r\nshort");
	}

	server_test_sleep (SERVER_TEST_SHORT_SLEEP);

	for (unsigned int index = 0; index < SERVER_TEST_PIECES_CLIENTS; index++) (void) close (fds[index]);

	server_test_request (server->port, ok_request, "HTTP/1.1 200");

	server_test_stop (server);

}

// a client that does not send its body ends the read of the handler, not its thread
static void test_server_pieces_timeout (void) {

	ServerTestOptions options = server_test_options_default ();
	options.request_timeout = SERVER_TEST_HEADERS_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	server_test_request_contains (
		server->port,
		"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nContent-Length: 50\r\n\r\nshort", "read 5 sum 560 error 110"
	);

	server_test_stop (server);

}

// a routes registration error stops the cerver before it listens
static void test_server_routes_error (void) {

	ServerTestOptions options = server_test_options_default ();
	const u16 port = (u16) server_test_port++;

	Cerver *cerver = server_test_cerver_create (port, &options);
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	HttpGroup *group = http_cerver_group_create (http_cerver, "broken");
	test_check_ptr (http_group_get (group, "items", server_test_ok_handler));
	test_check_ptr (http_group_get (group, "items", server_test_ok_handler));

	test_check_unsigned_ne (cerver_start (cerver), 0);
	test_check_unsigned_eq (http_cerver_routes_errors_count (http_cerver), 1, NULL);
	test_check_ptr (strstr (http_cerver_routes_error (http_cerver), "already registered"));

	// nothing listens in its port
	test_check_int_eq (server_test_connect_once (port), -1, NULL);

	(void) cerver_teardown (cerver);

}

// every byte of a response bigger than the socket buffer arrives once and in order
static void test_server_large_response (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	const size_t size = SERVER_TEST_LARGE_RESPONSE_SIZE + SERVER_TEST_RESPONSE_SIZE;
	char *response = (char *) malloc (size);
	test_check_ptr (response);

	int fd = server_test_connect (server->port);
	server_test_send (fd, large_request);
	const size_t total = server_test_read_large (fd, response, size);
	(void) close (fd);

	test_check (server_test_starts_with (response, status_ok), "the large response is not 200");

	const char *end = strstr (response, headers_end);
	test_check_ptr (end);

	const char *body = end + strlen (headers_end);
	const size_t body_len = total - (size_t) (body - response);
	test_check_unsigned_eq (body_len, SERVER_TEST_LARGE_RESPONSE_SIZE, NULL);

	bool intact = true;
	for (size_t idx = 0; intact && (idx < body_len); idx++) {
		intact = (body[idx] == server_test_large_byte (idx));
	}

	test_check (intact, "the large response arrived with wrong bytes");

	free (response);

	server_test_stop (server);

}

// the POLL handler serves the same requests as the THREADS one,
// a web cerver handles its requests in its thpool with both types,
// only the cervers of the protocol of cerver create it just with CERVER_HANDLER_TYPE_THREADS
static void test_server_poll (void) {

	ServerTestOptions options = server_test_options_default ();
	options.handler_type = CERVER_HANDLER_TYPE_POLL;

	ServerTest *server = server_test_start (&options);

	test_check_ptr (server->cerver->thpool);

	for (unsigned int i = 0; i < SERVER_TEST_POLL_REQUESTS; i++) {
		server_test_request (server->port, ok_request, status_ok);
	}

	server_test_stop (server);

}

// the client resets the connection while a large response is being sent:
// the cerver does not die from SIGPIPE, releases the connection and keeps serving
static void test_server_reset_during_response (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	char response[SERVER_TEST_RESPONSE_SIZE];
	const struct linger reset = { 1, 0 };

	for (unsigned int i = 0; i < SERVER_TEST_RESETS; i++) {
		int fd = server_test_connect (server->port);
		server_test_send (fd, large_request);

		test_check (recv (fd, response, SERVER_TEST_RESPONSE_SIZE, 0) > 0, "the large response did not start");

		// a close with a zero linger sends a RST
		(void) setsockopt (fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (struct linger));
		(void) close (fd);
	}

	server_test_request (server->port, ok_request, status_ok);

	server_test_stop (server);

}

static void server_test_send_all (const int fd, const char *data, const size_t size) {

	size_t total = 0;
	while (total < size) {
		const ssize_t sent = send (fd, data + total, size - total, MSG_NOSIGNAL);
		test_check (sent > 0, "failed to send the huge body");
		total += (size_t) sent;
	}

}

static void server_test_huge_headers (const int fd) {

	char headers[SERVER_TEST_RESPONSE_SIZE];
	(void) snprintf (headers, SERVER_TEST_RESPONSE_SIZE, SERVER_TEST_HUGE_REQUEST_FORMAT, server_test_huge_size);

	server_test_send (fd, headers);

}

// TSan and valgrind make every byte of the body slow, so they send a smaller one
static size_t server_test_huge_body_size (void) {

	#if defined(__SANITIZE_THREAD__)
	return SERVER_TEST_HUGE_SLOW_BODY_SIZE;
	#else
	const char *preload = getenv (SERVER_TEST_PRELOAD_VARIABLE);
	return (preload && strstr (preload, SERVER_TEST_VALGRIND_PRELOAD)) ?
		SERVER_TEST_HUGE_SLOW_BODY_SIZE : SERVER_TEST_HUGE_BODY_SIZE;
	#endif

}

// a body of 100 MB arrives complete with the default limit,
// and a lower limit rejects it with 413 from its Content-Length, before the body is sent
static void test_server_huge_body (void) {

	server_test_huge_size = server_test_huge_body_size ();

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	server_test_huge_block_create ();

	char *body = (char *) malloc (server_test_huge_size);
	test_check_ptr (body);
	for (size_t position = 0; position < server_test_huge_size; position += SERVER_TEST_HUGE_BLOCK_SIZE) {
		(void) memcpy (body + position, server_test_huge_block, server_test_huge_part (position));
	}

	int fd = server_test_connect (server->port);
	server_test_huge_headers (fd);
	server_test_send_all (fd, body, server_test_huge_size);
	server_test_expect (fd, status_ok);
	(void) close (fd);

	server_test_stop (server);

	// half of the body
	options.max_body_size = server_test_huge_size >> 1;
	server = server_test_start (&options);

	fd = server_test_connect (server->port);
	server_test_huge_headers (fd);
	server_test_expect (fd, status_payload_too_large);
	(void) close (fd);

	free (body);

	server_test_stop (server);

}

// a client that sends its headers one byte at a time never finishes them in time
static void test_server_slowloris (void) {

	ServerTestOptions options = server_test_options_default ();
	options.headers_timeout = SERVER_TEST_HEADERS_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	const double start = server_test_now ();

	int fd = server_test_connect (server->port);

	// every byte arrives before the recv () timeout, but the headers deadline expires
	const size_t length = strlen (slow_headers_request);
	for (size_t i = 0; (i < length) && !server_test_has_response (fd); i++) {
		(void) send (fd, slow_headers_request + i, 1, MSG_NOSIGNAL);
		server_test_sleep (SERVER_TEST_SLOW_SLEEP);
	}

	server_test_expect (fd, status_request_timeout);
	(void) close (fd);

	// answered with the headers deadline, not the recv () timeout
	test_check ((server_test_now () - start) < CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT, "the slowloris was not stopped in time");

	// the thread is free for the next request
	server_test_request (server->port, ok_request, status_ok);

	server_test_stop (server);

}

// a connection that never sends anything is closed without a response
static void test_server_idle (void) {

	ServerTestOptions options = server_test_options_default ();
	options.headers_timeout = SERVER_TEST_HEADERS_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	int fd = server_test_connect (server->port);

	char response[SERVER_TEST_RESPONSE_SIZE];
	test_check (server_test_read (fd, response) == 0, "an idle connection received a response");
	(void) close (fd);

	server_test_stop (server);

}

static void server_test_send_slow_body (const int fd) {

	server_test_send (fd, slow_body_headers);

	const size_t length = strlen (slow_body);
	for (size_t i = 0; (i < length) && !server_test_has_response (fd); i++) {
		server_test_sleep (SERVER_TEST_SLOW_SLEEP);
		(void) send (fd, slow_body + i, 1, MSG_NOSIGNAL);
	}

}

// the headers deadline does not apply to a body that keeps making progress
static void test_server_slow_body (void) {

	ServerTestOptions options = server_test_options_default ();
	options.headers_timeout = SERVER_TEST_HEADERS_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	int fd = server_test_connect (server->port);
	server_test_send_slow_body (fd);
	server_test_expect (fd, status_ok);
	(void) close (fd);

	server_test_stop (server);

}

typedef struct ServerTestRejected {

	int fds[SERVER_TEST_REJECTED_CLIENTS];
	unsigned int closed;

} ServerTestRejected;

// sends for a while, or until the cerver closes the connections
static void *server_test_rejected_thread (void *rejected_ptr) {

	ServerTestRejected *rejected = (ServerTestRejected *) rejected_ptr;

	bool open[SERVER_TEST_REJECTED_CLIENTS] = { true, true };

	const double start = server_test_now ();
	while (
		(rejected->closed < SERVER_TEST_REJECTED_CLIENTS)
		&& ((server_test_now () - start) < SERVER_TEST_REJECTED_SECONDS)
	) {
		for (unsigned int idx = 0; idx < SERVER_TEST_REJECTED_CLIENTS; idx++) {
			if (open[idx] && (send (rejected->fds[idx], slow_body, 1, MSG_NOSIGNAL) < 0)) {
				open[idx] = false;
				rejected->closed += 1;
			}
		}

		server_test_sleep (SERVER_TEST_SHORT_SLEEP);
	}

	return NULL;

}

// the cerver goes on answering while it reads the rest of the rejected requests, as many as its threads
static void server_test_check_rejected (const char *request) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = SERVER_TEST_REJECTED_CLIENTS;
	ServerTest *server = server_test_start (&options);

	ServerTestRejected rejected;
	(void) memset (&rejected, 0, sizeof (ServerTestRejected));
	for (unsigned int idx = 0; idx < SERVER_TEST_REJECTED_CLIENTS; idx++) {
		rejected.fds[idx] = server_test_connect (server->port);
		server_test_send (rejected.fds[idx], request);
	}

	pthread_t thread_id = 0;
	test_check_int_eq (pthread_create (&thread_id, NULL, server_test_rejected_thread, &rejected), 0, NULL);
	server_test_sleep (SERVER_TEST_SHORT_SLEEP);

	const double start = server_test_now ();
	server_test_request (server->port, ok_request, status_ok);
	test_check ((server_test_now () - start) < SERVER_TEST_REJECTED_LIMIT, "the request was not answered in time");

	test_check_int_eq (pthread_join (thread_id, NULL), 0, NULL);

	for (unsigned int idx = 0; idx < SERVER_TEST_REJECTED_CLIENTS; idx++) (void) close (rejected.fds[idx]);

	server_test_stop (server);

}

static void test_server_rejected_slow (void) {

	server_test_check_rejected (rejected_request);

}

// a body over the limit is rejected from its headers, and its client goes on sending it
static void test_server_rejected_large (void) {

	server_test_check_rejected (oversized_request);

}

// a handler that reads its body by pieces answered without reading it
static void test_server_pieces_unread (void) {

	server_test_check_rejected (unread_request);

}

// a client that goes on sending its body for a moment after it was rejected reads its complete response
static void test_server_rejected_upload (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	const int fd = server_test_connect (server->port);
	server_test_send (fd, rejected_request);

	for (unsigned int piece = 0; piece < SERVER_TEST_REJECTED_PIECES; piece++) {
		server_test_sleep (SERVER_TEST_SHORT_SLEEP);
		server_test_send (fd, slow_body);
	}

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	test_check (server_test_starts_with (response, status_bad_request), "unexpected response status");

	// the response is complete: all the bytes of its body arrived
	const char *length = strstr (response, content_length_header);
	const char *body = strstr (response, headers_end);
	test_check_ptr (length);
	test_check_ptr (body);
	test_check_unsigned_eq (
		strlen (body + strlen (headers_end)), strtoul (length + strlen (content_length_header), NULL, 10), NULL
	);

	(void) close (fd);

	server_test_stop (server);

}

// sends a whole body like a proxy does, without looking for the response before its end
// returns false when the cerver closed the connection before
static bool server_test_send_body (const int fd, size_t size) {

	char *piece = (char *) calloc (1, SERVER_TEST_BODY_PIECE);
	test_check_ptr (piece);

	bool sent = true;
	while (sent && size) {
		const size_t length = (size < SERVER_TEST_BODY_PIECE) ? size : SERVER_TEST_BODY_PIECE;
		const ssize_t result = send (fd, piece, length, MSG_NOSIGNAL);

		sent = (result > 0);
		if (sent) size -= (size_t) result;
	}

	free (piece);

	return sent;

}

static void server_test_check_body (
	const u16 port, const char *path, const char *headers, const size_t size, const char *status
) {

	const int fd = server_test_connect (port);

	char head[SERVER_TEST_BODY_HEAD_SIZE] = { 0 };
	(void) snprintf (
		head, sizeof (head),
		"POST %s HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\n%sContent-Length: %zu\r\n\r\n",
		path, headers, size
	);
	server_test_send (fd, head);

	const bool sent = server_test_send_body (fd, size);
	if (!sent) (void) fprintf (stderr, "the body of %s was cut\n", path);
	test_check (sent, "the cerver closed the connection while its client sent the body");

	char response[SERVER_TEST_RESPONSE_SIZE] = { 0 };
	(void) server_test_read (fd, response);
	test_check (server_test_starts_with (response, status), "unexpected response status");
	test_check_ptr (strstr (response, HTTP_RESPONSE_CONNECTION_CLOSE_HEADER));

	(void) close (fd);

}

// opens a connection that the cerver keeps after its response, that stays without being read: a thread that gives back
// its idle connection in that moment closes the new one after its response, so it can take more than one
static int server_test_connect_kept (const ServerTest *server) {

	int fd = -1;

	const double deadline = test_wait_now () + (double) SERVER_TEST_KEPT_WAIT;
	while (fd < 0) {
		test_check (test_wait_now () < deadline, "no connection was kept");

		fd = server_test_connect (server->port);
		server_test_send (fd, ok_request);
		while (!server_test_has_response (fd) && (test_wait_now () < deadline)) server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);

		char response[SERVER_TEST_RESPONSE_SIZE] = { 0 };
		(void) recv (fd, response, SERVER_TEST_RESPONSE_SIZE - 1, MSG_PEEK | MSG_DONTWAIT);
		if (!server_test_starts_with (response, status_ok) || strstr (response, "Connection: close")) {
			(void) close (fd);
			fd = -1;
		}
	}

	return fd;

}

// reads one response of a connection that is kept, with one recv (): the ones of these tests are small
static void server_test_kept_response (const int fd, char *response) {

	const double deadline = test_wait_now () + (double) SERVER_TEST_KEPT_WAIT;
	while (!server_test_has_response (fd)) {
		test_check (test_wait_now () < deadline, "a request waited for the threads of the idle connections");
	}

	const ssize_t received = recv (fd, response, SERVER_TEST_RESPONSE_SIZE - 1, 0);
	test_check (received > 0, "a connection that is kept was closed");
	response[received] = '\0';

	test_check (server_test_starts_with (response, status_ok), "unexpected response status");

}

// the threads that wait with an idle connection take the ones of a full queue: nobody waits for the idle ones, and each
// idle one keeps its place and is answered once
static void test_server_idle_threads (void) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = SERVER_TEST_KEPT_CLIENTS;
	options.queue_size = 1;
	options.keep_alive = true;
	ServerTest *server = server_test_start (&options);

	int fds[SERVER_TEST_KEPT_CLIENTS];
	char response[SERVER_TEST_RESPONSE_SIZE];
	for (unsigned int idx = 0; idx < SERVER_TEST_KEPT_CLIENTS; idx++) {
		fds[idx] = server_test_connect_kept (server);
		server_test_kept_response (fds[idx], response);
	}

	// one connection fills the queue
	for (unsigned int idx = 0; idx < SERVER_TEST_KEPT_ROUNDS; idx++) {
		const int fd = server_test_connect (server->port);
		server_test_send (fd, ok_request);
		server_test_kept_response (fd, response);
		(void) close (fd);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_KEPT_CLIENTS; idx++) {
		test_check (!server_test_has_response (fds[idx]), "an idle connection was closed or answered");
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_KEPT_CLIENTS; idx++) {
		server_test_send (fds[idx], ok_request);
		server_test_kept_response (fds[idx], response);
	}

	// the stop does not wait for the idle connections
	const double start = test_wait_now ();
	server_test_stop (server);
	test_check ((test_wait_now () - start) < (double) SERVER_TEST_KEPT_WAIT, "the stop waited for the idle connections");

	for (unsigned int idx = 0; idx < SERVER_TEST_KEPT_CLIENTS; idx++) (void) close (fds[idx]);

}

// the idle connections that wait in a queue smaller than the threads do not take its places: while a request holds a
// thread, the next one is still answered by the other ones
static void test_server_idle_threads_busy (void) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = SERVER_TEST_KEPT_CLIENTS;
	options.queue_size = 1;
	options.keep_alive = true;
	ServerTest *server = server_test_start (&options);

	server_test_gate_reset ();

	int fds[SERVER_TEST_KEPT_CLIENTS];
	char response[SERVER_TEST_RESPONSE_SIZE];
	for (unsigned int idx = 0; idx < SERVER_TEST_KEPT_CLIENTS; idx++) {
		fds[idx] = server_test_connect_kept (server);
		server_test_kept_response (fds[idx], response);
	}

	const int blocked = server_test_connect (server->port);
	server_test_send (blocked, block_request);
	server_test_gate_wait_for (1);

	for (unsigned int idx = 0; idx < SERVER_TEST_KEPT_CLIENTS; idx++) {
		const int fd = server_test_connect (server->port);
		server_test_send (fd, ok_request);
		server_test_kept_response (fd, response);
		(void) close (fd);
	}

	test_check (!server_test_has_response (blocked), "the request did not hold its thread");

	server_test_gate_open ();
	server_test_kept_response (blocked, response);
	(void) close (blocked);

	for (unsigned int idx = 0; idx < SERVER_TEST_KEPT_CLIENTS; idx++) {
		server_test_send (fds[idx], ok_request);
		server_test_kept_response (fds[idx], response);
		(void) close (fds[idx]);
	}

	server_test_stop (server);

}

// a client that sends its whole body before it reads finds the response of a request that was rejected with its
// headers: its body is over the limit, or its authentication failed
static void test_server_rejected_body (void) {

	ServerTestOptions options = server_test_options_default ();
	options.max_body_size = SERVER_TEST_BODY_SIZE;
	options.keep_alive = true;
	ServerTest *server = server_test_start (&options);

	static const char *expects[] = { "", "Expect: 100-continue\r\n" };
	for (unsigned int idx = 0; idx < (sizeof (expects) / sizeof (expects[0])); idx++) {
		server_test_check_body (server->port, "/echo", expects[idx], SERVER_TEST_BODY_SIZE + 1, status_payload_too_large);
		server_test_check_body (server->port, "/secure/echo", expects[idx], SERVER_TEST_BODY_SIZE, "HTTP/1.1 401");
	}

	char headers[SERVER_TEST_BODY_HEADERS * sizeof (SERVER_TEST_BODY_HEADER)] = { 0 };
	for (unsigned int idx = 0; idx < SERVER_TEST_BODY_HEADERS; idx++) (void) strcat (headers, SERVER_TEST_BODY_HEADER);
	server_test_check_body (server->port, "/echo", headers, SERVER_TEST_BODY_SIZE, "HTTP/1.1 431");

	server_test_stop (server);

}

// rejects a request whose client goes on without closing its connection
static int server_test_rejected_client (const ServerTest *server) {

	const int fd = server_test_connect (server->port);
	server_test_send (fd, rejected_request);

	test_wait_until (server_test_has_response (fd));

	return fd;

}

static bool server_test_sends_no_more (const int fd) {

	return send (fd, slow_body, 1, MSG_NOSIGNAL) < 0;

}

// the clients of the requests that were rejected do not take the threads of the other ones, although they are more than
// the threads, they do not send anything and they do not close their connections
static void test_server_rejected_silent (void) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = 1;
	ServerTest *server = server_test_start (&options);

	int fds[SERVER_TEST_SILENT_CLIENTS];
	const double start = server_test_now ();
	for (unsigned int idx = 0; idx < SERVER_TEST_SILENT_CLIENTS; idx++) {
		fds[idx] = server_test_connect (server->port);
		server_test_send (fds[idx], rejected_request);
	}

	server_test_request (server->port, ok_request, status_ok);
	test_check (
		(server_test_now () - start) < (HTTP_RECEIVE_DRAIN_TIMEOUT * test_time_scale ()), "the rejected clients kept the thread"
	);

	for (unsigned int idx = 0; idx < SERVER_TEST_SILENT_CLIENTS; idx++) (void) close (fds[idx]);

	server_test_stop (server);

}

// a rejected client that does not send anything is closed first, one that sends a byte now and then is closed at the end
static void test_server_rejected_timeouts (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	const int silent = server_test_rejected_client (server);
	const int slow = server_test_rejected_client (server);

	const double start = server_test_now ();

	// the silent one finds the end of its connection as a reset, one that sends would keep it open
	while ((server_test_now () - start) < (SERVER_TEST_DRAIN_IDLE + SERVER_TEST_DRAIN_MARGIN)) {
		(void) sleep (1);
		test_check (!server_test_sends_no_more (slow), "a client that still sent was closed like a silent one");
	}

	// the first byte after the close is answered with a reset
	(void) server_test_sends_no_more (silent);
	server_test_sleep (SERVER_TEST_SHORT_SLEEP);
	test_check (server_test_sends_no_more (silent), "a silent client was not closed");

	bool closed = false;
	double seconds = 0;
	while (!closed && (seconds < (SERVER_TEST_DRAIN_TOTAL * 2))) {
		(void) sleep (SERVER_TEST_DRAIN_INTERVAL);
		closed = server_test_sends_no_more (slow);
		seconds = server_test_now () - start;
	}

	test_check (closed, "a slow client was never closed");
	test_check (seconds >= (SERVER_TEST_DRAIN_TOTAL - 1), "a slow client was closed before its time");
	test_check (
		seconds <= (SERVER_TEST_DRAIN_TOTAL + (SERVER_TEST_DRAIN_INTERVAL * 2) + SERVER_TEST_DRAIN_MARGIN),
		"a slow client was closed after its time"
	);

	(void) close (slow);
	(void) close (silent);

	server_test_stop (server);

}

// more rejected clients than the ones that can wait: the oldest ones are closed, the other ones are still answered, and a
// cerver that ends does not wait all their time for them
static void test_server_rejected_full (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	int *fds = (int *) calloc (SERVER_TEST_FULL_CLIENTS, sizeof (int));
	test_check_ptr (fds);
	for (unsigned int idx = 0; idx < SERVER_TEST_FULL_CLIENTS; idx++) fds[idx] = server_test_rejected_client (server);

	server_test_request (server->port, ok_request, status_ok);

	(void) server_test_sends_no_more (fds[0]);
	server_test_sleep (SERVER_TEST_SHORT_SLEEP);
	test_check (server_test_sends_no_more (fds[0]), "the oldest client was not closed");

	(void) server_test_sends_no_more (fds[SERVER_TEST_FULL_CLIENTS - 1]);
	server_test_sleep (SERVER_TEST_SHORT_SLEEP);
	test_check (!server_test_sends_no_more (fds[SERVER_TEST_FULL_CLIENTS - 1]), "the last client was closed");

	const double start = server_test_now ();
	server_test_stop (server);
	test_check ((server_test_now () - start) < SERVER_TEST_DRAIN_MARGIN, "the cerver waited for the rejected clients");

	for (unsigned int idx = 0; idx < SERVER_TEST_FULL_CLIENTS; idx++) (void) close (fds[idx]);
	free (fds);

}

// more idle connections than the ones that can wait end at once: they do not take the place of a rejected client
// that still sends, and a new rejected client takes the place of one of them
static void test_server_rejected_idle (void) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = SERVER_TEST_IDLE_THREADS;
	options.queue_size = SERVER_TEST_FULL_CLIENTS;
	options.keep_alive = true;
	options.keep_alive_timeout = SERVER_TEST_IDLE_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	int *fds = (int *) calloc (SERVER_TEST_FULL_CLIENTS, sizeof (int));
	test_check_ptr (fds);
	// one after the other, so they do not end all at the same time: the thread that waits for them takes a few at once
	for (unsigned int idx = 0; idx < SERVER_TEST_FULL_CLIENTS; idx++) {
		fds[idx] = server_test_connect_kept (server);
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	const int first = server_test_rejected_client (server);

	// each one reads its response, that kept the connection, until the cerver ends it
	for (unsigned int idx = 0; idx < SERVER_TEST_FULL_CLIENTS; idx++) {
		char response[SERVER_TEST_RESPONSE_SIZE];
		(void) server_test_read (fds[idx], response);
		test_check (server_test_starts_with (response, status_ok), "unexpected response status");
		test_check (!strstr (response, "Connection: close"), "a connection was not kept");

		if (!(idx % SERVER_TEST_IDLE_PART)) {
			test_check (!server_test_sends_no_more (first), "an idle connection took the place of a rejected client");
		}
	}

	const int second = server_test_rejected_client (server);

	// the byte after the close is answered with a reset
	(void) server_test_sends_no_more (first);
	(void) server_test_sends_no_more (second);
	server_test_sleep (SERVER_TEST_SHORT_SLEEP);
	test_check (!server_test_sends_no_more (first), "the first rejected client was closed");
	test_check (!server_test_sends_no_more (second), "the last rejected client was closed");

	(void) close (second);
	(void) close (first);
	for (unsigned int idx = 0; idx < SERVER_TEST_FULL_CLIENTS; idx++) (void) close (fds[idx]);
	free (fds);

	server_test_stop (server);

}

typedef struct ServerTestRejecter {

	u16 port;
	pthread_t thread_id;

	// written by the test with __atomic
	bool stop;

} ServerTestRejecter;

// its requests are rejected until the test ends, the last ones can find that the cerver does not listen
static void *server_test_rejecter_thread (void *rejecter_ptr) {

	ServerTestRejecter *rejecter = (ServerTestRejecter *) rejecter_ptr;

	int fds[SERVER_TEST_REJECTER_CONNECTIONS];
	for (unsigned int idx = 0; idx < SERVER_TEST_REJECTER_CONNECTIONS; idx++) fds[idx] = -1;

	for (unsigned int idx = 0; !__atomic_load_n (&rejecter->stop, __ATOMIC_ACQUIRE); idx = (idx + 1) % SERVER_TEST_REJECTER_CONNECTIONS) {
		if (fds[idx] > -1) (void) close (fds[idx]);

		fds[idx] = server_test_connect_once (rejecter->port);
		if (fds[idx] > -1) (void) send (fds[idx], rejected_request, strlen (rejected_request), MSG_NOSIGNAL);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_REJECTER_CONNECTIONS; idx++) {
		if (fds[idx] > -1) (void) close (fds[idx]);
	}

	return NULL;

}

// the cerver ends while its threads still give the connections of rejected requests to the one that waits for them
static void test_server_rejected_stop (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	ServerTestRejecter rejecters[SERVER_TEST_REJECTERS];
	for (unsigned int idx = 0; idx < SERVER_TEST_REJECTERS; idx++) {
		rejecters[idx].port = server->port;
		rejecters[idx].stop = false;
		test_check_int_eq (
			pthread_create (&rejecters[idx].thread_id, NULL, server_test_rejecter_thread, &rejecters[idx]), 0, NULL
		);
	}

	server_test_sleep (SERVER_TEST_SHORT_SLEEP);

	const double start = server_test_now ();
	server_test_stop (server);
	test_check ((server_test_now () - start) < SERVER_TEST_REJECTED_SECONDS, "the cerver did not end in time");

	for (unsigned int idx = 0; idx < SERVER_TEST_REJECTERS; idx++) {
		__atomic_store_n (&rejecters[idx].stop, true, __ATOMIC_RELEASE);
		test_check_int_eq (pthread_join (rejecters[idx].thread_id, NULL), 0, NULL);
	}

}

// the threads of the process
static unsigned int server_test_count_threads (void) {

	unsigned int count = 0;

	DIR *tasks = opendir ("/proc/self/task");
	test_check_ptr (tasks);
	for (const struct dirent *entry = readdir (tasks); entry; entry = readdir (tasks)) count += (entry->d_name[0] != '.');
	(void) closedir (tasks);

	return count;

}

// the thread that waits for the rejected clients ends with its cerver
static void test_server_rejected_again (void) {

	const unsigned int before = server_test_count_threads ();

	for (unsigned int idx = 0; idx < SERVER_TEST_REJECTED_CERVERS; idx++) {
		ServerTestOptions options = server_test_options_default ();
		ServerTest *server = server_test_start (&options);

		const int fd = server_test_rejected_client (server);
		(void) close (fd);

		server_test_stop (server);
	}

	// a thread that was joined can be there for a moment
	const double start = server_test_now ();
	while ((server_test_count_threads () > before) && ((server_test_now () - start) < SERVER_TEST_DRAIN_MARGIN)) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	test_check (server_test_count_threads () <= before, "a cerver left a thread");

}

// without more fds the thread of the rejected clients can not start: the thread of the request waits for its client
static void test_server_rejected_no_fds (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	const int fd = server_test_connect (server->port);
	server_test_send (fd, "GET ");
	test_wait_until (thpool_get_num_threads_working (server->cerver->thpool));

	// the lowest free one, so the fds that are open still work
	const int next = dup (fd);
	test_check (next > -1, "dup () failed");
	(void) close (next);

	struct rlimit limit;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);
	const struct rlimit none = { (rlim_t) next, limit.rlim_max };
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &none), 0, NULL);

	server_test_send (fd, "/ REQUEST\r\n\r\n");
	server_test_expect (fd, status_bad_request);

	// it is closed in the time of a thread
	const double start = server_test_now ();
	while (!server_test_sends_no_more (fd) && ((server_test_now () - start) < SERVER_TEST_REJECTED_SECONDS)) {
		server_test_sleep (SERVER_TEST_SHORT_SLEEP);
	}
	test_check ((server_test_now () - start) < SERVER_TEST_REJECTED_LIMIT, "the client was not closed in time");

	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	(void) close (fd);

	server_test_request (server->port, ok_request, status_ok);

	server_test_stop (server);

}

// the total deadline stops a body that is too slow
static void test_server_request_timeout (void) {

	ServerTestOptions options = server_test_options_default ();
	options.request_timeout = SERVER_TEST_REQUEST_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	int fd = server_test_connect (server->port);
	server_test_send_slow_body (fd);
	server_test_expect (fd, status_request_timeout);
	(void) close (fd);

	// read without the mutex of the cerver, like the stats and the metrics do
	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq ((unsigned int) CERVER_STATS_GET (http_cerver->n_timeout_requests), 1, NULL);

	server_test_stop (server);

}

typedef struct ServerTestCountersReader {

	HttpCerver *http_cerver;
	bool running;

} ServerTestCountersReader;

// reads the counters of the rejected requests while the cerver counts them, like the stats and the metrics
static void *server_test_counters_reader (void *reader_ptr) {

	ServerTestCountersReader *reader = (ServerTestCountersReader *) reader_ptr;

	while (__atomic_load_n (&reader->running, __ATOMIC_SEQ_CST)) {
		(void) CERVER_STATS_GET (reader->http_cerver->n_limited_requests);
		(void) CERVER_STATS_GET (reader->http_cerver->n_timeout_requests);

		server_test_sleep (SERVER_TEST_READER_INTERVAL);
	}

	return NULL;

}

// the limited requests are counted atomically, so their readers do not need the mutex of the cerver
// (it was incremented under the mutex and read without it: a race that TSan reports)
static void test_server_counters (void) {

	ServerTestOptions options = server_test_options_default ();
	options.max_body_size = SERVER_TEST_LIMITED_BODY_SIZE;
	ServerTest *server = server_test_start (&options);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;

	ServerTestCountersReader reader = { http_cerver, true };

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_counters_reader, &reader), 0, NULL);

	for (unsigned int i = 0; i < SERVER_TEST_LIMITED_REQUESTS; i++) {
		server_test_request (server->port, limited_request, status_payload_too_large);
	}

	__atomic_store_n (&reader.running, false, __ATOMIC_SEQ_CST);
	(void) pthread_join (thread, NULL);

	test_check_unsigned_eq (
		(unsigned int) CERVER_STATS_GET (http_cerver->n_limited_requests), SERVER_TEST_LIMITED_REQUESTS, NULL
	);

	server_test_stop (server);

}

// a client that never reads its response does not block the thread forever
static void test_server_send_timeout (void) {

	ServerTestOptions options = server_test_options_default ();
	options.send_timeout = SERVER_TEST_SEND_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	// the test runs once for each way of handling the connections
	__atomic_store_n (&big_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_started, 0, __ATOMIC_SEQ_CST);

	int slow_reader = server_test_connect (server->port);
	server_test_send (slow_reader, big_request);

	// its handler has the only thread before the next request is sent: the event loops give the thread
	// to the request that is complete first, not to the connection that was accepted first
	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the only thread is free again after the send timeout
	server_test_request (server->port, ok_request, status_ok);

	test_check (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST) == 1, "the big response did not fail");

	(void) close (slow_reader);

	server_test_stop (server);

	free (big_response);
	big_response = NULL;

}

// reads what the cerver sent until it ends the connection
// returns the secs that it took
static double server_test_drain (const int fd) {

	const double start = test_wait_now ();

	char buffer[SERVER_TEST_RESPONSE_SIZE];
	while (recv (fd, buffer, SERVER_TEST_RESPONSE_SIZE, 0) > 0);

	return test_wait_now () - start;

}

// a response that reaches its send timeout ends its connection right away: its client sees the end without
// waiting for the handler, and the next response of the same request fails
static void test_server_send_timeout_ends (void) {

	ServerTestOptions options = server_test_options_default ();
	options.send_timeout = SERVER_TEST_SEND_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	// the test runs once for each way of handling the connections
	__atomic_store_n (&twice_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&twice_done, 0, __ATOMIC_SEQ_CST);

	int slow_reader = server_test_connect (server->port);
	server_test_send (slow_reader, twice_request);

	test_check_unsigned_eq (
		test_wait_counter (&twice_failed, SERVER_TEST_TWICE_RESPONSES, SERVER_TEST_JOIN_TIMEOUT),
		SERVER_TEST_TWICE_RESPONSES, "the two responses did not fail"
	);

	// the handler still works, the connection already ended (it was closed only when the handler returned)
	test_check (
		server_test_drain (slow_reader) < ((double) SERVER_TEST_TWICE_HOLD / 2),
		"the connection did not end when its response reached its send timeout"
	);

	test_check_unsigned_eq (
		test_wait_counter (&twice_done, 1, SERVER_TEST_JOIN_TIMEOUT), 1, "the handler of the two responses did not end"
	);

	(void) close (slow_reader);

	server_test_stop (server);

	free (big_response);
	big_response = NULL;

}

// the clients that ask for a big response and do not read it keep the threads of the pool that send them. With
// as many of them as the pool has threads nothing else is handled until their send timeout, unless the cerver
// relieves the pool: under pressure, the responses of the clients that do not read end before their send timeout
#define SERVER_TEST_PRESSURE_THREADS			4
#define SERVER_TEST_PRESSURE_QUEUE				16

// a send timeout that no test waits for, and the secs in which a request is answered once its pool is relieved
#define SERVER_TEST_PRESSURE_SEND_TIMEOUT		30

// the one of a client that takes its whole response inside it: a machine that is many times slower, as under valgrind,
// needs that many times more
#define SERVER_TEST_PRESSURE_READS_TIMEOUT		(SERVER_TEST_PRESSURE_SEND_TIMEOUT * test_time_scale ())

#define SERVER_TEST_PRESSURE_SOON				8.0

// the send timeout of a cerver that does not relieve its pools, and the least that a request waits behind it
#define SERVER_TEST_PRESSURE_SHORT_TIMEOUT		3
#define SERVER_TEST_PRESSURE_SHORT_LEAST		2.0

// the buffer to receive of a client that does not read, and of one that reads fast
#define SERVER_TEST_PRESSURE_BUFFER				4096
#define SERVER_TEST_PRESSURE_FAST_BUFFER		(1 << 18)

// longer than the time before a response can be judged, in milliseconds
#define SERVER_TEST_PRESSURE_QUIET				2500

// a client that reads: the bytes that it takes each time, and its pause, that are more than 8 KiB per second
#define SERVER_TEST_PRESSURE_READ_SIZE			16384
#define SERVER_TEST_PRESSURE_READ_PAUSE			100000000L
#define SERVER_TEST_PRESSURE_EAGER_PAUSE		1000000L

// a client that reads fast: what it takes each time, the bytes after which it stops once, and for how long
#define SERVER_TEST_PRESSURE_FAST_SIZE			((size_t) 1 << 18)
#define SERVER_TEST_PRESSURE_FAST_STOPS_AT		((size_t) 1 << 22)
#define SERVER_TEST_PRESSURE_STOP_PARTS			8

// its file, with more bytes left when it stops than the buffers of a connection take
#define SERVER_TEST_PRESSURE_FILE_SIZE			((size_t) 3 << 23)

// the HTTP cervers of a process that are told apart, the threads that ask for what one of them was told while others
// are told something and are deleted, and how many times that happens
#define SERVER_TEST_PRESSURE_PLACES				32
#define SERVER_TEST_PRESSURE_ASKERS				4
#define SERVER_TEST_PRESSURE_TOLD				4096
#define SERVER_TEST_PRESSURE_RATE				((u64) 1 << 20)

// the time in which a response that waits is judged, and more
static void server_test_pressure_quiet (void) {

	struct timespec interval = { SERVER_TEST_PRESSURE_QUIET / 1000, (SERVER_TEST_PRESSURE_QUIET % 1000) * 1000000L };
	while (nanosleep (&interval, &interval) && (errno == EINTR));

}

// a client that connects from an address of the loopback, with a buffer to receive, and sends a request
static int server_test_pressure_connect (const u16 port, const char *address, const char *request, const int size) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, "socket () failed");

	// without a size, the buffer of any program
	if (size) (void) setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	struct sockaddr_in source;
	(void) memset (&source, 0, sizeof (struct sockaddr_in));
	source.sin_family = AF_INET;
	(void) inet_pton (AF_INET, address, &source.sin_addr);
	test_check_int_eq (bind (fd, (const struct sockaddr *) &source, sizeof (struct sockaddr_in)), 0, address);

	struct sockaddr_in target;
	(void) memset (&target, 0, sizeof (struct sockaddr_in));
	target.sin_family = AF_INET;
	target.sin_port = htons (port);
	(void) inet_pton (AF_INET, "127.0.0.1", &target.sin_addr);
	test_check_int_eq (
		connect (fd, (const struct sockaddr *) &target, sizeof (struct sockaddr_in)), 0,
		"failed to connect to the test cerver"
	);

	server_test_send (fd, request);

	return fd;

}

// one that asks for the big response, that it does not read
static int server_test_pressure_client (const u16 port, const char *address) {

	return server_test_pressure_connect (port, address, big_request, SERVER_TEST_PRESSURE_BUFFER);

}

// the relief is off by default: a test that asks for no cuts would pass without it
static ServerTest *server_test_pressure_start_relieved (const ServerTestOptions *options) {

	ServerTest *server = server_test_start (options);

	test_check_true (http_cerver_get_send_pressure_relief ((const HttpCerver *) server->cerver->cerver_data));

	return server;

}

static ServerTest *server_test_pressure_start_with (const u16 threads, const u32 send_timeout, const bool relief) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = threads;
	options.queue_size = SERVER_TEST_PRESSURE_QUEUE;
	options.send_timeout = send_timeout;
	options.send_relief = relief;

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	__atomic_store_n (&big_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_sent, 0, __ATOMIC_SEQ_CST);

	return relief ? server_test_pressure_start_relieved (&options) : server_test_start (&options);

}

static ServerTest *server_test_pressure_start (const u16 threads, const u32 send_timeout) {

	return server_test_pressure_start_with (threads, send_timeout, true);

}

static void server_test_pressure_stop (ServerTest *server) {

	server_test_stop (server);

	free (big_response);
	big_response = NULL;

}

static u64 server_test_pressure_cuts (const ServerTest *server) {

	return http_cerver_get_send_pressure_cuts ((const HttpCerver *) server->cerver->cerver_data);

}

// the secs that a short request takes
static double server_test_pressure_request (const ServerTest *server) {

	const double start = test_wait_now ();

	server_test_request (server->port, ok_request, status_ok);

	return test_wait_now () - start;

}

// every thread of a pool waits for a client that does not read, each one from its own address: nothing ends while
// no request waits for a thread, and a request that arrives is answered long before the send timeout
static void test_server_pressure_relief (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	test_check_true (http_cerver_get_send_pressure_relief ((const HttpCerver *) server->cerver->cerver_data));

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	int clients[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		clients[idx] = server_test_pressure_client (server->port, addresses[idx]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	// without a request that waits, a client that does not read has its whole send timeout
	server_test_pressure_quiet ();
	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a response ended without pressure");
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 0, NULL);

	test_check (
		server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON,
		"a request waited for the send timeout of the clients that do not read"
	);

	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");
	test_check (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST) >= 1, "no response failed");

	// and the ones after it do not wait either
	test_check (server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON, NULL);

	// a response that ended is counted for a cerver that was told nothing, that still has what every cerver starts with
	HttpCerver *untold = http_cerver_new ();
	const HttpCerver *relieved = (const HttpCerver *) server->cerver->cerver_data;
	test_check_true (http_cerver_get_send_pressure_relief (relieved));
	test_check (
		http_cerver_get_send_pressure_min_rate (relieved) == http_cerver_get_send_pressure_min_rate (untold), NULL
	);
	http_cerver_delete (untold);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// what a cerver was told is of that cerver, it can be changed, and it goes away with it
static void test_server_pressure_settings (void) {

	HttpCerver *told = http_cerver_new ();
	HttpCerver *other = http_cerver_new ();

	const bool relief = http_cerver_get_send_pressure_relief (other);
	const u64 min_rate = http_cerver_get_send_pressure_min_rate (other);
	test_check (min_rate > 0, NULL);

	// one of them does not change the other one, nor what else it was told
	http_cerver_set_send_pressure_relief (told, !relief);
	test_check (http_cerver_get_send_pressure_relief (told) == !relief, NULL);
	test_check (http_cerver_get_send_pressure_min_rate (told) == min_rate, NULL);

	http_cerver_set_send_pressure_min_rate (told, SERVER_TEST_PRESSURE_RATE);
	test_check (http_cerver_get_send_pressure_relief (told) == !relief, NULL);
	test_check (http_cerver_get_send_pressure_min_rate (told) == SERVER_TEST_PRESSURE_RATE, NULL);

	test_check (http_cerver_get_send_pressure_relief (other) == relief, NULL);
	test_check (http_cerver_get_send_pressure_min_rate (other) == min_rate, NULL);

	http_cerver_set_send_pressure_min_rate (other, SERVER_TEST_PRESSURE_RATE + 1);
	test_check (http_cerver_get_send_pressure_min_rate (told) == SERVER_TEST_PRESSURE_RATE, NULL);
	test_check (http_cerver_get_send_pressure_min_rate (other) == (SERVER_TEST_PRESSURE_RATE + 1), NULL);

	// and back, 0 is what it started with
	http_cerver_set_send_pressure_relief (told, relief);
	http_cerver_set_send_pressure_min_rate (told, 0);
	test_check (http_cerver_get_send_pressure_relief (told) == relief, NULL);
	test_check (http_cerver_get_send_pressure_min_rate (told) == min_rate, NULL);

	// the next cerver can have the place and the address of one that was deleted, and nothing of what it was told
	http_cerver_set_send_pressure_relief (told, !relief);
	http_cerver_set_send_pressure_min_rate (told, SERVER_TEST_PRESSURE_RATE);
	http_cerver_delete (told);

	told = http_cerver_new ();
	test_check (http_cerver_get_send_pressure_relief (told) == relief, NULL);
	test_check (http_cerver_get_send_pressure_min_rate (told) == min_rate, NULL);
	test_check_unsigned_eq ((unsigned int) http_cerver_get_send_pressure_cuts (told), 0, NULL);

	http_cerver_set_send_pressure_relief (told, !relief);
	test_check (http_cerver_get_send_pressure_min_rate (told) == min_rate, "a cerver has the rate of the one before it");
	test_check (http_cerver_get_send_pressure_min_rate (other) == (SERVER_TEST_PRESSURE_RATE + 1), NULL);

	// the same for the relief, with a cerver that is only told its rate
	http_cerver_delete (told);

	told = http_cerver_new ();
	http_cerver_set_send_pressure_min_rate (told, SERVER_TEST_PRESSURE_RATE);
	test_check (http_cerver_get_send_pressure_relief (told) == relief, "a cerver has the relief of the one before it");

	// without a cerver there is nothing to tell
	http_cerver_set_send_pressure_relief (NULL, true);
	http_cerver_set_send_pressure_min_rate (NULL, SERVER_TEST_PRESSURE_RATE);
	test_check_false (http_cerver_get_send_pressure_relief (NULL));
	test_check (!http_cerver_get_send_pressure_min_rate (NULL), NULL);
	test_check (!http_cerver_get_send_pressure_cuts (NULL), NULL);

	http_cerver_delete (told);
	http_cerver_delete (other);

}

// with every place taken, one more cerver keeps what it started with until one of the others is deleted
static void test_server_pressure_settings_places (void) {

	HttpCerver *cervers[SERVER_TEST_PRESSURE_PLACES + 1];
	for (unsigned int idx = 0; idx <= SERVER_TEST_PRESSURE_PLACES; idx++) cervers[idx] = http_cerver_new ();

	HttpCerver *last = cervers[SERVER_TEST_PRESSURE_PLACES];
	const bool relief = http_cerver_get_send_pressure_relief (last);
	const u64 min_rate = http_cerver_get_send_pressure_min_rate (last);

	for (unsigned int idx = 0; idx <= SERVER_TEST_PRESSURE_PLACES; idx++) {
		http_cerver_set_send_pressure_relief (cervers[idx], !relief);
		http_cerver_set_send_pressure_min_rate (cervers[idx], SERVER_TEST_PRESSURE_RATE + idx);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_PLACES; idx++) {
		test_check (http_cerver_get_send_pressure_relief (cervers[idx]) == !relief, NULL);
		test_check (http_cerver_get_send_pressure_min_rate (cervers[idx]) == (SERVER_TEST_PRESSURE_RATE + idx), NULL);
	}

	test_check (http_cerver_get_send_pressure_relief (last) == relief, NULL);
	test_check (http_cerver_get_send_pressure_min_rate (last) == min_rate, NULL);

	http_cerver_delete (cervers[0]);
	http_cerver_set_send_pressure_relief (last, !relief);
	test_check (http_cerver_get_send_pressure_relief (last) == !relief, "the place of a deleted cerver was not free");
	test_check (http_cerver_get_send_pressure_min_rate (last) == min_rate, NULL);

	for (unsigned int idx = 1; idx <= SERVER_TEST_PRESSURE_PLACES; idx++) http_cerver_delete (cervers[idx]);

}

typedef struct ServerTestPressureAsker {

	const HttpCerver *told;
	const HttpCerver *untold;

	bool relief;
	u64 min_rate;

	unsigned int *ends;
	unsigned int asked;
	unsigned int wrong;

} ServerTestPressureAsker;

static void *server_test_pressure_asker (void *asker_ptr) {

	ServerTestPressureAsker *asker = (ServerTestPressureAsker *) asker_ptr;

	do {
		// the one that was told has one of its two rates, and never the one of another cerver
		const u64 rate = http_cerver_get_send_pressure_min_rate (asker->told);
		if ((rate != SERVER_TEST_PRESSURE_RATE) && (rate != (SERVER_TEST_PRESSURE_RATE << 1))) asker->wrong += 1;
		if (http_cerver_get_send_pressure_relief (asker->told) == asker->relief) asker->wrong += 1;

		if (http_cerver_get_send_pressure_min_rate (asker->untold) != asker->min_rate) asker->wrong += 1;
		if (http_cerver_get_send_pressure_relief (asker->untold) != asker->relief) asker->wrong += 1;

		asker->asked += 1;

		// valgrind runs one thread at a time: the one that ends the askers has to get its turn
		(void) sched_yield ();
	} while (!__atomic_load_n (asker->ends, __ATOMIC_ACQUIRE));

	return NULL;

}

// the threads of a cerver ask while it is told something else and while other cervers take places and leave them
static void test_server_pressure_settings_threads (void) {

	HttpCerver *first = http_cerver_new ();
	HttpCerver *told = http_cerver_new ();
	HttpCerver *untold = http_cerver_new ();

	const bool relief = http_cerver_get_send_pressure_relief (untold);
	const u64 min_rate = http_cerver_get_send_pressure_min_rate (untold);

	// the one that is told is behind a place that is taken and left
	http_cerver_set_send_pressure_relief (first, relief);
	http_cerver_set_send_pressure_relief (told, !relief);
	http_cerver_set_send_pressure_min_rate (told, SERVER_TEST_PRESSURE_RATE);
	http_cerver_delete (first);

	unsigned int ends = 0;
	pthread_t threads[SERVER_TEST_PRESSURE_ASKERS];
	ServerTestPressureAsker askers[SERVER_TEST_PRESSURE_ASKERS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_ASKERS; idx++) {
		askers[idx] = (ServerTestPressureAsker) { told, untold, relief, min_rate, &ends, 0, 0 };
		test_check_int_eq (pthread_create (&threads[idx], NULL, server_test_pressure_asker, &askers[idx]), 0, NULL);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_TOLD; idx++) {
		HttpCerver *other = http_cerver_new ();
		http_cerver_set_send_pressure_relief (other, (idx & 1) ? relief : !relief);
		http_cerver_set_send_pressure_min_rate (other, SERVER_TEST_PRESSURE_RATE + 1 + (idx & 1));
		http_cerver_set_send_pressure_min_rate (told, SERVER_TEST_PRESSURE_RATE << (idx & 1));
		http_cerver_delete (other);
	}

	__atomic_store_n (&ends, 1, __ATOMIC_RELEASE);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_ASKERS; idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
		test_check (askers[idx].asked > 0, NULL);
		test_check_unsigned_eq (askers[idx].wrong, 0, "a thread got what its cerver was not told");
	}

	http_cerver_delete (told);
	http_cerver_delete (untold);

}

// the cervers that take their places at the same time in the next test, and how many times it is done
#define SERVER_TEST_PRESSURE_TAKERS				16
#define SERVER_TEST_PRESSURE_TAKES				512

typedef struct ServerTestPressureTaken {

	HttpCerver *cervers[SERVER_TEST_PRESSURE_TAKERS];

	bool relief;
	u64 min_rate;

	unsigned int asking;
	unsigned int ends;
	unsigned int wrong;

} ServerTestPressureTaken;

static void *server_test_pressure_taken_asker (void *taken_ptr) {

	ServerTestPressureTaken *taken = (ServerTestPressureTaken *) taken_ptr;

	unsigned int wrong = 0;

	(void) __atomic_add_fetch (&taken->asking, 1, __ATOMIC_ACQ_REL);

	do {
		for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_TAKERS; idx++) {
			if (http_cerver_get_send_pressure_min_rate (taken->cervers[idx]) != taken->min_rate) wrong += 1;
			if (http_cerver_get_send_pressure_relief (taken->cervers[idx]) != taken->relief) wrong += 1;
		}

		// valgrind runs one thread at a time: the one that ends the askers has to get its turn
		(void) sched_yield ();
	} while (!__atomic_load_n (&taken->ends, __ATOMIC_ACQUIRE));

	(void) __atomic_add_fetch (&taken->wrong, wrong, __ATOMIC_ACQ_REL);

	return NULL;

}

// a cerver takes a place while its threads ask, as with the first response that ends to free a thread: they never get
// what the deleted cerver that had the place before was told
static void test_server_pressure_settings_taken (void) {

	ServerTestPressureTaken taken;
	(void) memset (&taken, 0, sizeof (ServerTestPressureTaken));

	HttpCerver *untold = http_cerver_new ();
	taken.relief = http_cerver_get_send_pressure_relief (untold);
	taken.min_rate = http_cerver_get_send_pressure_min_rate (untold);
	http_cerver_delete (untold);

	for (unsigned int take = 0; take < SERVER_TEST_PRESSURE_TAKES; take++) {
		for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_TAKERS; idx++) {
			taken.cervers[idx] = http_cerver_new ();
			http_cerver_set_send_pressure_relief (taken.cervers[idx], !taken.relief);
			http_cerver_set_send_pressure_min_rate (taken.cervers[idx], SERVER_TEST_PRESSURE_RATE);
		}

		for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_TAKERS; idx++) {
			http_cerver_delete (taken.cervers[idx]);
			taken.cervers[idx] = http_cerver_new ();
		}

		taken.asking = 0;
		taken.ends = 0;

		pthread_t threads[SERVER_TEST_PRESSURE_ASKERS];
		for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_ASKERS; idx++) {
			test_check_int_eq (pthread_create (&threads[idx], NULL, server_test_pressure_taken_asker, &taken), 0, NULL);
		}

		(void) test_wait_counter (&taken.asking, SERVER_TEST_PRESSURE_ASKERS, TEST_WAIT_SECONDS);

		for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_TAKERS; idx++) {
			http_cerver_set_send_pressure_relief (taken.cervers[idx], taken.relief);
		}

		__atomic_store_n (&taken.ends, 1, __ATOMIC_RELEASE);

		for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_ASKERS; idx++) {
			test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
		}

		for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_TAKERS; idx++) http_cerver_delete (taken.cervers[idx]);
	}

	test_check_unsigned_eq (taken.wrong, 0, "a thread got what the cerver before was told");

}

// a cerver that was told nothing does not relieve its pools: the request waits for a send timeout, as in the 2.3
static void test_server_pressure_off (void) {

	ServerTest *server = server_test_pressure_start_with (
		SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SHORT_TIMEOUT, false
	);

	test_check_false (http_cerver_get_send_pressure_relief ((const HttpCerver *) server->cerver->cerver_data));

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	int clients[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		clients[idx] = server_test_pressure_client (server->port, addresses[idx]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	test_check (
		server_test_pressure_request (server) > SERVER_TEST_PRESSURE_SHORT_LEAST,
		"a request did not wait for the send timeout in a cerver without relief"
	);

	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, NULL);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// the address of its client is never a reason to end a response: behind a proxy, and behind the same operator, all
// the clients share one. The ones of an address that fill a pool stay while no request waits for a thread
static void test_server_pressure_address (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	int clients[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		clients[idx] = server_test_pressure_client (server->port, "127.0.0.2");
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	server_test_pressure_quiet ();
	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "responses ended for the address of their clients");

	// a request that waits is the reason
	test_check (server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON, NULL);
	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

typedef struct ServerTestPressureReader {

	int fd;
	bool stop;
	bool ended;
	size_t read;

	// the bytes that it takes each time, SERVER_TEST_PRESSURE_READ_SIZE without it
	size_t piece;

	// the bytes after which it stops once for a while, and that it did
	size_t stops_at;
	bool stopped;

	// the bytes of its whole response, at least: SERVER_TEST_BIG_RESPONSE_SIZE without it
	size_t whole;

	// the tenths of a second that it stops for, SERVER_TEST_PRESSURE_STOP_PARTS without them, and the ones that it
	// waits before it reads for the first time
	unsigned int stop_parts;
	unsigned int delay_parts;

	// it reads again after a millisecond, and not after a tenth of a second
	bool eager;

	// the most milliseconds between two of its turns, whether it took something in them or not: a machine without
	// time for it makes it as slow as a client that does not read
	unsigned int late;

} ServerTestPressureReader;

// a client that reads slowly, but more than the minimum
static void *server_test_pressure_reader (void *reader_ptr) {

	ServerTestPressureReader *reader = (ServerTestPressureReader *) reader_ptr;

	const size_t piece = reader->piece ? reader->piece : SERVER_TEST_PRESSURE_READ_SIZE;

	char *buffer = (char *) malloc (piece);
	test_check_ptr (buffer);

	for (unsigned int idx = 0; idx < reader->delay_parts; idx++) server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);

	double turn = test_wait_now ();
	while (!__atomic_load_n (&reader->stop, __ATOMIC_SEQ_CST)) {
		const double now = test_wait_now ();
		const unsigned int late = (unsigned int) ((now - turn) * 1000);
		if (late > __atomic_load_n (&reader->late, __ATOMIC_SEQ_CST)) __atomic_store_n (&reader->late, late, __ATOMIC_SEQ_CST);
		turn = now;

		const ssize_t bytes = recv (reader->fd, buffer, piece, MSG_DONTWAIT);
		if (bytes > 0) reader->read += (size_t) bytes;
		else if (!bytes || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) {
			__atomic_store_n (&reader->ended, true, __ATOMIC_SEQ_CST);
			break;
		}

		if (reader->stops_at && (reader->read >= reader->stops_at) && !__atomic_load_n (&reader->stopped, __ATOMIC_SEQ_CST)) {
			__atomic_store_n (&reader->stopped, true, __ATOMIC_SEQ_CST);

			const unsigned int parts = reader->stop_parts ? reader->stop_parts : SERVER_TEST_PRESSURE_STOP_PARTS;
			for (unsigned int idx = 0; idx < parts; idx++) server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);
		}

		server_test_sleep (reader->eager ? SERVER_TEST_PRESSURE_EAGER_PAUSE : SERVER_TEST_PRESSURE_READ_PAUSE);
	}

	free (buffer);

	return NULL;

}

// the cerver of the reader that takes the rest of its response, and when its handler went on: what a reader that
// did not get all of it says of them
static const ServerTest *reader_server = NULL;
static double reader_went = 0;

// the client that read slowly takes the rest of its response at once: it has it whole. A response that was ended
// to free its thread is cut, however much of it was still on its way to its client when it ended
static void server_test_pressure_reader_finish (ServerTestPressureReader *reader, const pthread_t thread) {

	__atomic_store_n (&reader->stop, true, __ATOMIC_SEQ_CST);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	(void) sock_set_timeout (reader->fd, SERVER_TEST_RECEIVE_TIMEOUT);

	char *buffer = (char *) malloc (SERVER_TEST_PRESSURE_READ_SIZE);
	test_check_ptr (buffer);

	const size_t whole = reader->whole ? reader->whole : SERVER_TEST_BIG_RESPONSE_SIZE;

	ssize_t bytes = 1;
	int failure = 0;
	while ((bytes > 0) && (reader->read < whole)) {
		bytes = recv (reader->fd, buffer, SERVER_TEST_PRESSURE_READ_SIZE, 0);
		if (bytes > 0) reader->read += (size_t) bytes;
		else failure = errno;
	}

	free (buffer);

	// what ended it: the end of its connection (0), its reset, or nothing to read in all the time of a receive
	if (reader->read < whole) {
		(void) fprintf (
			stderr, "READER took %zu of %zu bytes: its last recv () returned %zd, errno %d (%s); the pieces that failed %u\n",
			reader->read, whole, bytes, bytes ? failure : 0, bytes ? strerror (failure) : "its connection ended",
			__atomic_load_n (&pause_failed, __ATOMIC_SEQ_CST)
		);

		if (reader_server) {
			(void) fprintf (
				stderr, "READER ended %.2f s after its handler went on, with %u cuts of the relief\n",
				test_wait_now () - reader_went, (unsigned int) server_test_pressure_cuts (reader_server)
			);
		}
	}

	reader_server = NULL;

	test_check (reader->read >= whole, "the response of the client that reads was cut");

}

// under pressure, the response of the client that reads goes on, and the ones of the clients that do not read end
static void test_server_pressure_reader (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	ServerTestPressureReader reader = { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
	reader.fd = server_test_pressure_client (server->port, "127.0.0.2");

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_reader, &reader), 0, NULL);

	int clients[SERVER_TEST_PRESSURE_THREADS - 1];
	clients[0] = server_test_pressure_client (server->port, "127.0.0.3");
	clients[1] = server_test_pressure_client (server->port, "127.0.0.4");
	clients[2] = server_test_pressure_client (server->port, "127.0.0.5");

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	// some requests in a row: each one finds every thread waiting again only if a client that does not read is left
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		test_check (server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON, NULL);
	}

	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");

	server_test_pressure_quiet ();

	server_test_pressure_reader_finish (&reader, thread);

	(void) close (reader.fd);
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// all the clients come from one address, as behind a proxy: the one that reads slowly gets its whole response, and
// the ones that do not read are the ones that end
static void test_server_pressure_shared (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	ServerTestPressureReader reader = { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
	reader.fd = server_test_pressure_client (server->port, "127.0.0.2");

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_reader, &reader), 0, NULL);

	int clients[SERVER_TEST_PRESSURE_THREADS - 1];
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		clients[idx] = server_test_pressure_client (server->port, "127.0.0.2");
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		test_check (server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON, NULL);
	}

	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");

	server_test_pressure_quiet ();

	server_test_pressure_reader_finish (&reader, thread);

	(void) close (reader.fd);
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// a client that takes a file fast and stops for less than a second, when the other threads wait for clients that
// do not read and a request waits: it is not the one that ends, and its file arrives whole
static void test_server_pressure_fast (void) {

	(void) strncpy (server_test_file, SERVER_TEST_FILE_TEMPLATE, SERVER_TEST_FILENAME_SIZE - 1);

	const int file = mkstemps (server_test_file, SERVER_TEST_FILE_SUFFIX_LENGTH);
	test_check (file > -1, "mkstemps () failed");
	test_check_int_eq (ftruncate (file, (off_t) SERVER_TEST_PRESSURE_FILE_SIZE), 0, NULL);
	(void) close (file);

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	ServerTestPressureReader reader = { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
	reader.piece = SERVER_TEST_PRESSURE_FAST_SIZE;
	reader.stops_at = SERVER_TEST_PRESSURE_FAST_STOPS_AT;
	reader.whole = SERVER_TEST_PRESSURE_FILE_SIZE;

	reader.fd = server_test_connect (server->port);
	server_test_send (reader.fd, file_request);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_reader, &reader), 0, NULL);

	// the others have waited for more than a second when it stops
	int clients[SERVER_TEST_PRESSURE_THREADS - 1];
	clients[0] = server_test_pressure_client (server->port, "127.0.0.3");
	clients[1] = server_test_pressure_client (server->port, "127.0.0.4");
	clients[2] = server_test_pressure_client (server->port, "127.0.0.5");

	double waited = 0;
	while (!__atomic_load_n (&reader.stopped, __ATOMIC_SEQ_CST) && (waited < TEST_WAIT_SECONDS)) {
		server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);
		waited += 0.1;
	}

	test_check_true (__atomic_load_n (&reader.stopped, __ATOMIC_SEQ_CST));
	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a response ended without pressure");

	test_check (server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON, NULL);
	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");

	server_test_pressure_reader_finish (&reader, thread);

	(void) close (reader.fd);
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

	(void) unlink (server_test_file);

}

#define SERVER_TEST_PRESSURE_NAPS				12
#define SERVER_TEST_PRESSURE_STREAM_SIZE		((size_t) 1 << 16)
#define SERVER_TEST_PRESSURE_STREAM_STOP		30

// the client of a stream of many pieces takes them as they come for some seconds, and stops for three when a big
// one arrives, with the other threads waiting for slow clients and more requests waiting than the pool has threads.
// Its buffer is small, so its kernel takes almost nothing for it while it is stopped. What it took of the pieces
// before counts: its stream is not the one that ends, and it arrives whole. With a larger first piece its thread
// waited before; without it, its first wait is the one in which its client stops
static void server_test_pressure_stream (const bool first) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	__atomic_store_n (&parts_first, first, __ATOMIC_SEQ_CST);
	__atomic_store_n (&parts_ready, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&parts_go, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&parts_ended, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&parts_failed, 0, __ATOMIC_SEQ_CST);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS - 1] = { "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	// slow, and faster than the least that is asked
	ServerTestPressureReader slow[SERVER_TEST_PRESSURE_THREADS - 1];
	pthread_t slow_threads[SERVER_TEST_PRESSURE_THREADS - 1];
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		slow[idx] = (ServerTestPressureReader) { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
		slow[idx].fd = server_test_pressure_client (server->port, addresses[idx]);

		test_check_int_eq (pthread_create (&slow_threads[idx], NULL, server_test_pressure_reader, &slow[idx]), 0, NULL);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS - 1, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS - 1, NULL
	);

	const size_t pieces = SERVER_TEST_PARTS * SERVER_TEST_PART_SIZE;

	ServerTestPressureReader reader = { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
	reader.piece = SERVER_TEST_PRESSURE_STREAM_SIZE;
	reader.eager = true;
	reader.stops_at = pieces + (first ? SERVER_TEST_PART_FIRST : 0);
	reader.stop_parts = SERVER_TEST_PRESSURE_STREAM_STOP;
	reader.whole = reader.stops_at + SERVER_TEST_BIG_RESPONSE_SIZE;

	reader.fd = server_test_pressure_connect (server->port, "127.0.0.2", parts_request, SERVER_TEST_PRESSURE_BUFFER);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_reader, &reader), 0, NULL);

	test_check_unsigned_eq (test_wait_counter (&parts_ready, 1, TEST_WAIT_SECONDS), 1, NULL);

	double waited = 0;
	while (!__atomic_load_n (&reader.stopped, __ATOMIC_SEQ_CST) && (waited < TEST_WAIT_SECONDS)) {
		server_test_sleep (SERVER_TEST_PARTS_POLL);
		waited += 0.01;
	}

	test_check_true (__atomic_load_n (&reader.stopped, __ATOMIC_SEQ_CST));
	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a response ended without pressure");

	// more requests than the threads that a pool could free at once: they keep waiting
	int naps[SERVER_TEST_PRESSURE_NAPS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_NAPS; idx++) {
		naps[idx] = server_test_connect (server->port);
		server_test_send (naps[idx], nap_request);
	}

	__atomic_store_n (&parts_go, true, __ATOMIC_SEQ_CST);

	// its client stops, and reads again
	server_test_pressure_quiet ();
	server_test_pressure_quiet ();

	server_test_pressure_reader_finish (&reader, thread);

	test_check_unsigned_eq (test_wait_counter (&parts_ended, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&parts_failed, __ATOMIC_SEQ_CST), 0, "the stream was cut");

	(void) close (reader.fd);

	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		__atomic_store_n (&slow[idx].stop, true, __ATOMIC_SEQ_CST);
		test_check_int_eq (pthread_join (slow_threads[idx], NULL), 0, NULL);
		(void) close (slow[idx].fd);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_NAPS; idx++) (void) close (naps[idx]);

	server_test_pressure_stop (server);

}

static void test_server_pressure_stream (void) {

	server_test_pressure_stream (true);

}

static void test_server_pressure_stream_first_wait (void) {

	server_test_pressure_stream (false);

}

#define SERVER_TEST_PRESSURE_TURNS				2
#define SERVER_TEST_PRESSURE_TURN_SIZE			((size_t) 160 << 10)

// a pool with twice as many downloads as threads, all of them of clients that read well: requests wait all the
// time and every thread waits for its client, and no response ends. They are served in turns, and all arrive whole
static void test_server_pressure_turns (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	ServerTestPressureReader readers[SERVER_TEST_PRESSURE_THREADS * SERVER_TEST_PRESSURE_TURNS];
	pthread_t threads[SERVER_TEST_PRESSURE_THREADS * SERVER_TEST_PRESSURE_TURNS];

	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS * SERVER_TEST_PRESSURE_TURNS); idx++) {
		readers[idx] = (ServerTestPressureReader) { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
		readers[idx].piece = SERVER_TEST_PRESSURE_TURN_SIZE;
		readers[idx].fd = server_test_pressure_connect (
			server->port, "127.0.0.2", big_request, SERVER_TEST_PRESSURE_FAST_BUFFER
		);

		test_check_int_eq (pthread_create (&threads[idx], NULL, server_test_pressure_reader, &readers[idx]), 0, NULL);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_sent, SERVER_TEST_PRESSURE_THREADS * SERVER_TEST_PRESSURE_TURNS, TEST_WAIT_SECONDS * 4),
		SERVER_TEST_PRESSURE_THREADS * SERVER_TEST_PRESSURE_TURNS, "a download did not end"
	);

	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "the response of a client that reads well ended");
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 0, NULL);

	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS * SERVER_TEST_PRESSURE_TURNS); idx++) {
		server_test_pressure_reader_finish (&readers[idx], threads[idx]);
		(void) close (readers[idx].fd);
	}

	server_test_pressure_stop (server);

}

// one request waits and every thread waits for a client that does not read: one response ends, the one that is
// needed, and not all of them
static void test_server_pressure_one (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	int clients[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		clients[idx] = server_test_pressure_client (server->port, addresses[idx]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	server_test_pressure_quiet ();

	test_check (server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON, NULL);
	test_check_unsigned_eq (server_test_pressure_cuts (server), 1, "more responses ended than requests waited");

	server_test_pressure_quiet ();
	test_check_unsigned_eq (server_test_pressure_cuts (server), 1, "responses ended with a thread free");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// the secs in which a request is answered when the clients that do not read have the buffer of any program
#define SERVER_TEST_PRESSURE_BUFFERED_SOON		3.5

// clients that do not read, with the buffer to receive that the kernel gives to any program: their kernels take the
// start of their responses by themselves and then say that they have no room. What a kernel took is not what its
// client reads: a request that waits is answered as soon as with clients whose buffers are small
static void test_server_pressure_buffered (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	int clients[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		clients[idx] = server_test_pressure_connect (server->port, addresses[idx], big_request, 0);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	test_check (
		server_test_pressure_request (server) < SERVER_TEST_PRESSURE_BUFFERED_SOON,
		"a request waited for what the kernels of the clients took by themselves"
	);

	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// the same clients with one that reads slowly, more than the minimum, in the same pool: only the ones that do not
// read end, each one for a request that waits, and the one that reads has its whole response
static void test_server_pressure_buffered_reader (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	ServerTestPressureReader reader = { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
	reader.fd = server_test_pressure_client (server->port, "127.0.0.2");

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_reader, &reader), 0, NULL);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS - 1] = { "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	int clients[SERVER_TEST_PRESSURE_THREADS - 1];
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		clients[idx] = server_test_pressure_connect (server->port, addresses[idx], big_request, 0);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		test_check (
			server_test_pressure_request (server) < SERVER_TEST_PRESSURE_BUFFERED_SOON,
			"a request waited for what the kernels of the clients took by themselves"
		);
	}

	const u64 cuts = server_test_pressure_cuts (server);
	test_check (cuts >= 1, "no response ended to free a thread");
	test_check (cuts <= (SERVER_TEST_PRESSURE_THREADS - 1), "more responses ended than clients do not read");

	server_test_pressure_quiet ();

	server_test_pressure_reader_finish (&reader, thread);

	(void) close (reader.fd);
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// the seconds that the responses of the threads of the application are looked at: more than the ones after which a
// response that waits for a client that takes nothing is ended
#define SERVER_TEST_PRESSURE_HELD_SECONDS		5.0

// three responses were deferred, and threads of the application, that are not of the pool, send them to clients that
// do not read. The threads of the pool are busy in their handlers, that wait for no client, or wait for those
// requests to be completed without event loops, and a request waits. The waits of the threads of the application are
// not counted with the ones of the pool: no response ends
static void test_server_pressure_held (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	__atomic_store_n (&held_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&held_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&held_sent, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&busy_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&busy_on, true, __ATOMIC_SEQ_CST);

	static const char *addresses[SERVER_TEST_HELD_REQUESTS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4" };

	pthread_t threads[SERVER_TEST_HELD_REQUESTS];
	int clients[SERVER_TEST_HELD_REQUESTS];
	for (unsigned int idx = 0; idx < SERVER_TEST_HELD_REQUESTS; idx++) {
		__atomic_store_n (&held_receives[idx], NULL, __ATOMIC_SEQ_CST);

		test_check_int_eq (
			pthread_create (&threads[idx], NULL, server_test_held_thread, (void *) (uintptr_t) idx), 0, NULL
		);

		clients[idx] = server_test_pressure_connect (
			server->port, addresses[idx], held_request, SERVER_TEST_PRESSURE_BUFFER
		);
	}

	test_check_unsigned_eq (
		test_wait_counter (&held_started, SERVER_TEST_HELD_REQUESTS, TEST_WAIT_SECONDS), SERVER_TEST_HELD_REQUESTS, NULL
	);

	// as many requests as the pool has threads, for handlers that end when the test says
	int busy[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		busy[idx] = server_test_connect (server->port);
		server_test_send (busy[idx], busy_request);
	}

	test_check (test_wait_counter (&busy_started, 1, TEST_WAIT_SECONDS) >= 1, NULL);

	// and one more, that waits for a thread
	const int waiting = server_test_connect (server->port);
	server_test_send (waiting, ok_request);

	const double start = test_wait_now ();
	while ((test_wait_now () - start) < SERVER_TEST_PRESSURE_HELD_SECONDS) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	const u64 cuts = server_test_pressure_cuts (server);
	const unsigned int failed = __atomic_load_n (&held_failed, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (cuts, 0, "a response that a thread of the application sends ended");
	test_check_unsigned_eq (failed, 0, NULL);

	__atomic_store_n (&busy_on, false, __ATOMIC_SEQ_CST);

	// their clients leave: the threads of the application stop sending and complete their requests
	for (unsigned int idx = 0; idx < SERVER_TEST_HELD_REQUESTS; idx++) (void) close (clients[idx]);
	for (unsigned int idx = 0; idx < SERVER_TEST_HELD_REQUESTS; idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
	}

	// each one of them had its request to answer: one that did not would end without a word
	const unsigned int answered = __atomic_load_n (&held_sent, __ATOMIC_SEQ_CST);
	const unsigned int left = __atomic_load_n (&held_failed, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (answered + left, SERVER_TEST_HELD_REQUESTS, "a thread had no request to answer");

	(void) close (waiting);
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (busy[idx]);

	server_test_pressure_stop (server);

}

// the buffer of a client that is full before its thread waits for it, the tenths of a second before it reads, what
// it reads in each one after them, the requests that wait and the tenths of a second that they do
#define SERVER_TEST_PRESSURE_FULL_BUFFER		(1 << 17)
#define SERVER_TEST_PRESSURE_FULL_DELAY			7
#define SERVER_TEST_PRESSURE_FULL_PIECE			10240
#define SERVER_TEST_PRESSURE_FULL_WAITING		8
#define SERVER_TEST_PRESSURE_FULL_PARTS			35

// every thread of a pool waits for a client whose buffer was full before its thread waited for it, and that starts
// to read a moment after the response settled, well over the minimum: its kernel confirmed nothing since the first
// wait when it is looked at then. With twice as many requests waiting as the pool has threads, it is watched for
// its two seconds all the same, and none of their responses ends
static void test_server_pressure_full_reader (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	ServerTestPressureReader readers[SERVER_TEST_PRESSURE_THREADS];
	pthread_t threads[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		readers[idx] = (ServerTestPressureReader) { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
		readers[idx].piece = SERVER_TEST_PRESSURE_FULL_PIECE;
		readers[idx].delay_parts = SERVER_TEST_PRESSURE_FULL_DELAY;
		readers[idx].fd = server_test_pressure_connect (
			server->port, addresses[idx], big_request, SERVER_TEST_PRESSURE_FULL_BUFFER
		);

		test_check_int_eq (pthread_create (&threads[idx], NULL, server_test_pressure_reader, &readers[idx]), 0, NULL);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	int waiting[SERVER_TEST_PRESSURE_FULL_WAITING];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_FULL_WAITING; idx++) {
		waiting[idx] = server_test_pressure_connect (server->port, "127.0.0.6", ok_request, 0);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_FULL_PARTS; idx++) {
		server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);
	}

	test_check_unsigned_eq (
		server_test_pressure_cuts (server), 0, "the response of a client that reads over the minimum ended"
	);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_FULL_WAITING; idx++) (void) close (waiting[idx]);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		server_test_pressure_reader_finish (&readers[idx], threads[idx]);

		(void) close (readers[idx].fd);
	}

	server_test_pressure_stop (server);

}

// the seconds that the kernels have to settle what a handler wrote before its pause, and the ones after which its
// client reads, by the clock, since the handlers went on: half a second after the time that the pause of the
// handler gives its response, a second, and half a second before the end of the two that it is watched for since
// it settled. It reads without rest then, as its small buffer gives it little each time; and the seconds of the
// whole look
#define SERVER_TEST_PRESSURE_PAUSED_SETTLE		1
#define SERVER_TEST_PRESSURE_PAUSED_READS		2.0
#define SERVER_TEST_PRESSURE_PAUSED_SECONDS		3.5

// every thread of a pool sent a first piece that fitted in the buffers of its socket, more than its client took of
// it, and stopped for a second: the kernel of the client confirmed all that it could before any wait. Then each
// handler writes the rest and waits for the first time for a client whose buffer is full, that confirms nothing
// until it starts to read, without rest, when the time that the pause gave its response is over. With twice as
// many requests waiting as the pool has threads, it is watched for its two seconds all the same since it settled,
// half a second after that wait: no response ends
static void test_server_pressure_paused_reader (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	__atomic_store_n (&pause_ready, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_go, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_ended, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_fits, true, __ATOMIC_SEQ_CST);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	ServerTestPressureReader readers[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		readers[idx] = (ServerTestPressureReader) { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
		readers[idx].piece = SERVER_TEST_PRESSURE_FULL_PIECE;
		readers[idx].eager = true;
		readers[idx].fd = server_test_pressure_connect (
			server->port, addresses[idx], pause_request, SERVER_TEST_PRESSURE_BUFFER
		);
	}

	test_check_unsigned_eq (
		test_wait_counter (&pause_ready, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	(void) sleep (SERVER_TEST_PRESSURE_PAUSED_SETTLE);

	int waiting[SERVER_TEST_PRESSURE_FULL_WAITING];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_FULL_WAITING; idx++) {
		waiting[idx] = server_test_pressure_connect (server->port, "127.0.0.6", ok_request, 0);
	}

	__atomic_store_n (&pause_go, true, __ATOMIC_SEQ_CST);

	// by the clock, and not by the sleeps that a loaded machine makes longer
	const double went = test_wait_now ();
	while ((test_wait_now () - went) < SERVER_TEST_PRESSURE_PAUSED_READS) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	const double reads = test_wait_now () - went;

	pthread_t threads[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		test_check_int_eq (pthread_create (&threads[idx], NULL, server_test_pressure_reader, &readers[idx]), 0, NULL);
	}

	while ((test_wait_now () - went) < SERVER_TEST_PRESSURE_PAUSED_SECONDS) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	const u64 cuts = server_test_pressure_cuts (server);
	const unsigned int failed = __atomic_load_n (&pause_failed, __ATOMIC_SEQ_CST);

	(void) fprintf (
		stderr, "PAUSED %u cuts, %u pieces failed; its clients read %.2f s after the handlers went on\n",
		(unsigned int) cuts, failed, reads
	);

	test_check_unsigned_eq (cuts, 0, "the response of a client that reads over the minimum ended");
	test_check_unsigned_eq (failed, 0, NULL);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_FULL_WAITING; idx++) (void) close (waiting[idx]);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		server_test_pressure_reader_finish (&readers[idx], threads[idx]);

		// the little that is left of it does not fit in the small buffer of its socket: its client takes it too
		(void) server_test_drain (readers[idx].fd);
	}

	test_check_unsigned_eq (
		test_wait_counter (&pause_ended, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);
	test_check_unsigned_eq (__atomic_load_n (&pause_failed, __ATOMIC_SEQ_CST), 0, "a stream was cut");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (readers[idx].fd);

	__atomic_store_n (&pause_fits, false, __ATOMIC_SEQ_CST);

	server_test_pressure_stop (server);

}

// the tenths of a second in which no response ends, and the ones more in which one does
#define SERVER_TEST_PRESSURE_WATCHED_PARTS		15
#define SERVER_TEST_PRESSURE_WATCHED_MORE		30

// the most clients that do not read in it: twice the threads of the pool
#define SERVER_TEST_PRESSURE_WATCHED_MOST		8

// every thread of a pool waits for a client that does not read, and twice as many requests as the pool has threads
// wait right away: a client without room a moment after its first wait is watched for two seconds more, however
// many requests wait and whatever its kernel confirmed since that wait, so none of their responses ends before
// that, and one does after it. With more of those clients than threads, the ones that wait for a thread have their
// requests in the queue too
static void server_test_pressure_watched (const unsigned int n_clients) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	static const char *addresses[SERVER_TEST_PRESSURE_WATCHED_MOST] = {
		"127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5", "127.0.0.7", "127.0.0.8", "127.0.0.9", "127.0.0.10"
	};

	int clients[SERVER_TEST_PRESSURE_WATCHED_MOST];
	for (unsigned int idx = 0; idx < n_clients; idx++) {
		clients[idx] = server_test_pressure_client (server->port, addresses[idx]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	int waiting[SERVER_TEST_PRESSURE_FULL_WAITING];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_FULL_WAITING; idx++) {
		waiting[idx] = server_test_pressure_connect (server->port, "127.0.0.6", ok_request, 0);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_WATCHED_PARTS; idx++) {
		server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);
	}

	test_check_unsigned_eq (
		server_test_pressure_cuts (server), 0, "a response ended before its client was watched for its two seconds"
	);

	for (unsigned int idx = 0; (idx < SERVER_TEST_PRESSURE_WATCHED_MORE) && !server_test_pressure_cuts (server); idx++) {
		server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);
	}

	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_FULL_WAITING; idx++) (void) close (waiting[idx]);
	for (unsigned int idx = 0; idx < n_clients; idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

static void test_server_pressure_watched (void) {

	server_test_pressure_watched (SERVER_TEST_PRESSURE_THREADS);

}

static void test_server_pressure_watched_queued (void) {

	server_test_pressure_watched (SERVER_TEST_PRESSURE_WATCHED_MOST);

}

// the milliseconds that a request can wait for a thread: less and more than what the relief takes to free one
#define SERVER_TEST_PRESSURE_QUEUED_SHORT		500
#define SERVER_TEST_PRESSURE_QUEUED_LONG		8000

// the requests of the pool of a cerver whose time ended, in its metrics
#define SERVER_TEST_PRESSURE_EXPIRED_METRIC		"cerver_http_pool_expired_total{pool=\"default\"} "

// the requests of the pool of a cerver that were answered with 503 because their time ended, -1 without them
static int server_test_pressure_expired (const ServerTest *server) {

	String *metrics = http_cerver_metrics_generate ((const HttpCerver *) server->cerver->cerver_data);
	test_check_ptr (metrics);

	const char *expired = strstr (metrics->str, SERVER_TEST_PRESSURE_EXPIRED_METRIC);
	const int count = expired ? atoi (expired + strlen (SERVER_TEST_PRESSURE_EXPIRED_METRIC)) : -1;

	str_delete (metrics);

	return count;

}

// the responses that a text has
static unsigned int server_test_pressure_responses (const char *text) {

	unsigned int found = 0;
	for (const char *next = strstr (text, "HTTP/1.1 "); next; next = strstr (next + 1, "HTTP/1.1 ")) found += 1;

	return found;

}

// every thread of a pool waits for a client that does not read, with a time for the requests that wait for a thread
// (http_cerver_set_queue_timeout ()): a response ends all the same to free a thread, and the request that waited
// gets one answer: its response when its time did not pass, the 503 of its pool when it did, never both
static void server_test_pressure_queued (const u32 timeout, const char *status, const int expired) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = SERVER_TEST_PRESSURE_THREADS;
	options.queue_size = SERVER_TEST_PRESSURE_QUEUE;
	options.send_timeout = SERVER_TEST_PRESSURE_SEND_TIMEOUT;
	options.queue_timeout = timeout;
	options.send_relief = true;

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	__atomic_store_n (&big_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_sent, 0, __ATOMIC_SEQ_CST);

	ServerTest *server = server_test_pressure_start_relieved (&options);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	int clients[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		clients[idx] = server_test_pressure_client (server->port, addresses[idx]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	const double start = test_wait_now ();

	const int fd = server_test_connect (server->port);
	server_test_send (fd, ok_request);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);

	test_check (
		(test_wait_now () - start) < SERVER_TEST_PRESSURE_SOON,
		"a request waited for the send timeout of the clients that do not read"
	);

	if (!server_test_starts_with (response, status)) {
		(void) fprintf (stderr, "expected %s - received: %s\n", status, response);
	}

	test_check (server_test_starts_with (response, status), "unexpected response status");
	test_check_unsigned_eq (server_test_pressure_responses (response), 1, "the request that waited got two answers");

	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");

	(void) close (fd);

	// the 503 is the one of the time of its pool, and only then
	test_check_int_eq (server_test_pressure_expired (server), expired, "the requests whose time ended are not these");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// only a cerver with event loops has a queue of requests
static void test_server_pressure_queued (void) {

	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) return;

	server_test_pressure_queued (SERVER_TEST_PRESSURE_QUEUED_LONG, status_ok, 0);

}

static void test_server_pressure_queued_late (void) {

	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) return;

	server_test_pressure_queued (SERVER_TEST_PRESSURE_QUEUED_SHORT, status_service_unavailable, 1);

}

// the connections that keep arriving while a cerver stops, and the seconds that the stop can take: the drain of the
// clients that do not read, the three seconds more that its teardown takes with them, and a margin
#define SERVER_TEST_PRESSURE_STOP_WAITING		8
#define SERVER_TEST_PRESSURE_STOP_SECONDS		(SERVER_TEST_DRAIN_TIMEOUT + (2 * SERVER_TEST_DRAIN_MARGIN))

// the seconds of pressure before a cerver without the relief stops: what the relief takes to end a response
#define SERVER_TEST_PRESSURE_LATE_PLAIN			3.0

// the ones of them that stay open at a time, and the nanoseconds between two of them: few enough for the
// descriptors of the process
#define SERVER_TEST_PRESSURE_LATE_OPEN			64
#define SERVER_TEST_PRESSURE_LATE_PAUSE			5000000L

typedef struct ServerTestPressureLate {

	u16 port;
	bool stop;
	unsigned int opened;

} ServerTestPressureLate;

// opens connections with a request, one after the other, until it is told to stop, and keeps the last ones open:
// the ones of the last moment of a cerver are refused or left without an answer, and both are fine
static void *server_test_pressure_late (void *late_ptr) {

	ServerTestPressureLate *late = (ServerTestPressureLate *) late_ptr;

	int open[SERVER_TEST_PRESSURE_LATE_OPEN];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_LATE_OPEN; idx++) open[idx] = -1;

	unsigned int next = 0;
	while (!__atomic_load_n (&late->stop, __ATOMIC_SEQ_CST)) {
		const int fd = server_test_connect_once (late->port);
		if (fd > -1) {
			(void) send (fd, ok_request, strlen (ok_request), MSG_NOSIGNAL | MSG_DONTWAIT);

			// the oldest one leaves its place
			if (open[next] > -1) (void) close (open[next]);
			open[next] = fd;
			next = (next + 1) % SERVER_TEST_PRESSURE_LATE_OPEN;

			(void) __atomic_add_fetch (&late->opened, 1, __ATOMIC_SEQ_CST);
		}

		server_test_sleep (SERVER_TEST_PRESSURE_LATE_PAUSE);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_LATE_OPEN; idx++) {
		if (open[idx] > -1) (void) close (open[idx]);
	}

	return NULL;

}

// a cerver stops while its pool is under pressure: every thread waits for a client that does not read, requests wait
// for a thread, responses end for them, and connections keep arriving until its last moment. It stops in its time,
// and none of its threads is left. Without the relief the same cerver stops in its time too: its threads wait for
// their clients until it does
static void server_test_pressure_stop_late (const bool relief) {

	const unsigned int before = server_test_count_threads ();

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	http_cerver_set_send_pressure_relief ((HttpCerver *) server->cerver->cerver_data, relief);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	int clients[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		clients[idx] = server_test_pressure_client (server->port, addresses[idx]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	// requests that wait for a thread, so the relief is at work when the cerver stops
	int waiting[SERVER_TEST_PRESSURE_STOP_WAITING];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_STOP_WAITING; idx++) {
		waiting[idx] = server_test_pressure_connect (server->port, "127.0.0.6", ok_request, 0);
	}

	ServerTestPressureLate late = { server->port, false, 0 };
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_late, &late), 0, NULL);

	// the relief did its work before the cerver stops: a response ended, so a thread that it freed is there for
	// the connections that arrive. Without it, the same time passes
	const double pressed = test_wait_now ();
	while (
		(relief ? !server_test_pressure_cuts (server) : ((test_wait_now () - pressed) < SERVER_TEST_PRESSURE_LATE_PLAIN))
		&& ((test_wait_now () - pressed) < SERVER_TEST_PRESSURE_SOON)
	) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	const unsigned int cuts = (unsigned int) server_test_pressure_cuts (server);

	if (relief) test_check (cuts >= 1, "no response ended to free a thread");
	else test_check_unsigned_eq (cuts, 0, "a response ended without the relief");

	test_check (
		__atomic_load_n (&late.opened, __ATOMIC_SEQ_CST) > 0, "no connection arrived while the cerver was under pressure"
	);

	// each step of the stop has its time
	const double start = test_wait_now ();

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	const double shut = test_wait_now ();

	server_test_join (server);
	const double joined = test_wait_now ();

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);
	const double stopped = test_wait_now () - start;

	(void) fprintf (
		stderr, "STOP relief %d: shutdown %.2f s, join %.2f s, teardown %.2f s, %.2f s in all; %u connections, %u cuts\n",
		relief, shut - start, joined - shut, (start + stopped) - joined, stopped,
		__atomic_load_n (&late.opened, __ATOMIC_SEQ_CST), cuts
	);

	free (server);

	free (big_response);
	big_response = NULL;

	__atomic_store_n (&late.stop, true, __ATOMIC_SEQ_CST);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check (stopped < SERVER_TEST_PRESSURE_STOP_SECONDS, "the cerver did not stop in its time");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_STOP_WAITING; idx++) (void) close (waiting[idx]);
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (clients[idx]);

	// a thread that was joined can be there for a moment
	const double waited = test_wait_now ();
	while ((server_test_count_threads () > before) && ((test_wait_now () - waited) < SERVER_TEST_DRAIN_MARGIN)) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	// one of a test before this one can have ended meanwhile
	test_check (server_test_count_threads () <= before, "a thread of the cerver was left after it stopped");

}

static void test_server_pressure_stop_late (void) {

	server_test_pressure_stop_late (true);

}

static void test_server_pressure_stop_late_plain (void) {

	server_test_pressure_stop_late (false);

}

// the bytes that a client takes fast before it stops, that pay for less than the time that makes them old
#define SERVER_TEST_PRESSURE_START_SIZE			((size_t) 1 << 17)
#define SERVER_TEST_PRESSURE_START_AGE			5

// reads the start of a response at once
static void server_test_pressure_take (const int fd, const size_t size) {

	char *buffer = (char *) malloc (SERVER_TEST_PRESSURE_READ_SIZE);
	test_check_ptr (buffer);

	size_t taken = 0;
	while (taken < size) {
		const ssize_t bytes = recv (fd, buffer, SERVER_TEST_PRESSURE_READ_SIZE, 0);
		test_check (bytes > 0, "the start of the big response did not arrive");
		taken += (size_t) bytes;
	}

	free (buffer);

}

// clients that take a small start of their responses fast and then stop are slower than the one that reads slowly all
// the time: under pressure they are the ones that end, when what they took does not pay for their silence any more
static void test_server_pressure_started_fast (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	ServerTestPressureReader reader = { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
	reader.fd = server_test_pressure_client (server->port, "127.0.0.2");

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_reader, &reader), 0, NULL);

	int clients[SERVER_TEST_PRESSURE_THREADS - 1];
	clients[0] = server_test_pressure_client (server->port, "127.0.0.3");
	clients[1] = server_test_pressure_client (server->port, "127.0.0.4");
	clients[2] = server_test_pressure_client (server->port, "127.0.0.5");

	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		(void) sock_set_timeout (clients[idx], SERVER_TEST_RECEIVE_TIMEOUT);
		server_test_pressure_take (clients[idx], SERVER_TEST_PRESSURE_START_SIZE);
	}

	// what they took is old now
	(void) sleep (SERVER_TEST_PRESSURE_START_AGE);
	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a response ended without pressure");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		test_check (server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON, NULL);
	}

	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");

	server_test_pressure_quiet ();

	server_test_pressure_reader_finish (&reader, thread);

	(void) close (reader.fd);
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// the bytes that a client takes before it stops, that pay for a minute, and the tenths of a second that it stops for
#define SERVER_TEST_PRESSURE_PAID_SIZE			((size_t) 1 << 22)
#define SERVER_TEST_PRESSURE_PAID_PARTS			70

// the bytes that the threads wait for before a start that is taken without a wait: they pay for two seconds, less than
// the client stops for
#define SERVER_TEST_PRESSURE_PAID_WAITS			((size_t) 1 << 17)
#define SERVER_TEST_PRESSURE_PAID_LOOKED		60

// every thread of a pool waits for a client that took a large part of its response and then stops for some seconds,
// as one that uses what it took, while more requests wait than the pool has threads: what each one took pays for its
// silence, none of their responses ends, and each one has the whole of it
static void server_test_pressure_paid (const bool before, const size_t waits) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	// the start that is taken before any wait
	__atomic_store_n (&pause_starts, before, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_waits, waits, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_go, before, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_failed, 0, __ATOMIC_SEQ_CST);

	const double asked = test_wait_now ();

	ServerTestPressureReader readers[SERVER_TEST_PRESSURE_THREADS];
	(void) memset (readers, 0, sizeof (readers));

	pthread_t threads[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		readers[idx].fd = before ?
			server_test_pressure_connect (
				server->port, addresses[idx], pause_request,
				waits ? SERVER_TEST_PRESSURE_BUFFER : SERVER_TEST_PRESSURE_FAST_BUFFER
			) :
			server_test_pressure_client (server->port, addresses[idx]);
		readers[idx].stops_at = waits + SERVER_TEST_PRESSURE_PAID_SIZE;
		readers[idx].stop_parts = SERVER_TEST_PRESSURE_PAID_PARTS;
		readers[idx].eager = true;

		test_check_int_eq (pthread_create (&threads[idx], NULL, server_test_pressure_reader, &readers[idx]), 0, NULL);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		const double start = test_wait_now ();
		while (!__atomic_load_n (&readers[idx].stopped, __ATOMIC_SEQ_CST) && ((test_wait_now () - start) < TEST_WAIT_SECONDS)) {
			server_test_sleep (SERVER_TEST_PRESSURE_EAGER_PAUSE);
		}

		test_check (__atomic_load_n (&readers[idx].stopped, __ATOMIC_SEQ_CST), "a client did not take its part");
	}

	// with a start, the handlers went on with the last piece when their clients had taken it
	const double went = before ? test_wait_now () : asked;

	int waiting[SERVER_TEST_PRESSURE_FULL_WAITING];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_FULL_WAITING; idx++) {
		waiting[idx] = server_test_pressure_connect (server->port, "127.0.0.6", ok_request, 0);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_PAID_LOOKED; idx++) {
		server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);
	}

	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a client was ended in the time that it paid for");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		reader_server = server;
		reader_went = went;

		server_test_pressure_reader_finish (&readers[idx], threads[idx]);
		(void) close (readers[idx].fd);
	}

	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, NULL);

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_FULL_WAITING; idx++) (void) close (waiting[idx]);

	__atomic_store_n (&pause_starts, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_waits, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_go, false, __ATOMIC_SEQ_CST);

	server_test_pressure_stop (server);

}

static void test_server_pressure_paid (void) {

	server_test_pressure_paid (false, 0);

}

// all that they took, they did before their threads waited for them the first time
static void test_server_pressure_paid_before (void) {

	server_test_pressure_paid (true, 0);

}

// their threads waited for them at the start, in a part that pays for less than they stop for, and then sent without a
// wait for longer than a part of one: that time is not of the client, and what it took in it pays all the same
static void test_server_pressure_paid_between (void) {

	server_test_pressure_paid (true, SERVER_TEST_PRESSURE_PAID_WAITS);

}

// a least speed that makes the silence dear
#define SERVER_TEST_PRESSURE_DEAR_RATE			((u64) 1 << 20)

// what a client takes pays for less when the least speed that is asked is a high one: one that took as much as the
// ones of before, and stopped, ends for the request that waits
static void test_server_pressure_paid_dear (void) {

	ServerTest *server = server_test_pressure_start (1, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	http_cerver_set_send_pressure_min_rate ((HttpCerver *) server->cerver->cerver_data, SERVER_TEST_PRESSURE_DEAR_RATE);

	const int client = server_test_pressure_client (server->port, "127.0.0.2");
	(void) sock_set_timeout (client, SERVER_TEST_RECEIVE_TIMEOUT);
	server_test_pressure_take (client, SERVER_TEST_PRESSURE_PAID_SIZE);

	test_check (
		server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON,
		"a request waited for a client that did not pay what its cerver asks for"
	);

	test_check_unsigned_eq (server_test_pressure_cuts (server), 1, NULL);

	(void) close (client);

	server_test_pressure_stop (server);

}

// the most that the kernel of the client with a large buffer keeps: it is more than what pays for the time before
#define SERVER_TEST_PRESSURE_LARGE_MOST			((int) 1 << 19)

// a client with a large buffer that does not read: what its kernel takes is confirmed, and it ends there
static void test_server_pressure_large_buffer (void) {

	ServerTest *server = server_test_pressure_start (1, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	const int client = server_test_pressure_client (server->port, "127.0.0.2");

	// as large as the kernel gives when nobody configured it to give more
	const int size = 1 << 18;
	(void) setsockopt (client, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	// its buffer is full, and what filled it is old
	(void) sleep (SERVER_TEST_PRESSURE_START_AGE);

	int kept = 0;
	test_check_int_eq (ioctl (client, FIONREAD, &kept), 0, NULL);
	test_check (kept <= SERVER_TEST_PRESSURE_LARGE_MOST, "the kernel of this machine keeps more than the ones of the test");

	test_check (
		server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON,
		"a request waited for the send timeout of the client with a large buffer"
	);

	test_check_unsigned_eq (server_test_pressure_cuts (server), 1, NULL);

	(void) close (client);

	server_test_pressure_stop (server);

}

// what a kernel keeps for a client that does not read pays as what it reads, nobody can tell one from the other: it is
// kept for that time, in seconds, and for a few of them more, that are far from the send timeout
#define SERVER_TEST_PRESSURE_STORED_SIZE		(1 << 19)
#define SERVER_TEST_PRESSURE_STORED_RATE		65536.0
#define SERVER_TEST_PRESSURE_STORED_BEFORE		1.0
#define SERVER_TEST_PRESSURE_STORED_AFTER		6.0
#define SERVER_TEST_PRESSURE_STORED_PARTS		280
#define SERVER_TEST_PRESSURE_STORED_LEAST		(1 << 18)
#define SERVER_TEST_PRESSURE_STORED_FILLS		500000

static void test_server_pressure_stored (void) {

	ServerTest *server = server_test_pressure_start (1, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	const double start = test_wait_now ();
	const int client = server_test_pressure_connect (
		server->port, "127.0.0.2", big_request, SERVER_TEST_PRESSURE_STORED_SIZE
	);

	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	// what it keeps is known before anything ends
	(void) usleep (SERVER_TEST_PRESSURE_STORED_FILLS);

	int kept = 0;
	test_check_int_eq (ioctl (client, FIONREAD, &kept), 0, NULL);
	test_check (kept >= SERVER_TEST_PRESSURE_STORED_LEAST, "the kernel of this machine keeps less than what the test needs");

	// a request that waits for more than any other of these tests
	const int waiting = server_test_pressure_connect (server->port, "127.0.0.3", ok_request, 0);
	for (unsigned int idx = 0; (idx < SERVER_TEST_PRESSURE_STORED_PARTS) && !server_test_pressure_cuts (server); idx++) {
		server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);
	}

	const double took = test_wait_now () - start;

	test_check_unsigned_eq (server_test_pressure_cuts (server), 1, NULL);

	const double paid = (double) kept / SERVER_TEST_PRESSURE_STORED_RATE;
	(void) fprintf (stderr, "STORED %d bytes, %.1f s paid, it ended in %.2f s\n", kept, paid, took);

	test_check (took >= (paid - SERVER_TEST_PRESSURE_STORED_BEFORE), "a client ended in the time that it paid for");
	test_check (
		took <= ((paid + SERVER_TEST_PRESSURE_STORED_AFTER) * test_time_scale ()),
		"a client that does not read kept its thread after what it paid for"
	);

	(void) close (waiting);

	(void) close (client);

	server_test_pressure_stop (server);

}

// the idle time of the connections that a cerver keeps in these tests, in milliseconds: none of them reaches it
#define SERVER_TEST_PRESSURE_KEPT_TIMEOUT		60000

// a cerver that keeps its connections for more requests
static ServerTest *server_test_pressure_start_kept (const u16 threads, const u32 send_timeout) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = threads;
	options.queue_size = SERVER_TEST_PRESSURE_QUEUE;
	options.send_timeout = send_timeout;
	options.keep_alive = true;
	options.keep_alive_timeout = SERVER_TEST_PRESSURE_KEPT_TIMEOUT;
	options.send_relief = true;

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	__atomic_store_n (&big_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_sent, 0, __ATOMIC_SEQ_CST);

	return server_test_pressure_start_relieved (&options);

}

// the response of a connection that is kept: its head arrives in the secs, and nothing waits for its end
static bool server_test_pressure_answered (const int fd, const unsigned int seconds) {

	char response[SERVER_TEST_RESPONSE_SIZE];
	size_t total = 0;
	bool complete = false;

	(void) sock_set_timeout (fd, 1);

	const double deadline = test_wait_now () + (double) seconds;
	while (!complete && (total < (SERVER_TEST_RESPONSE_SIZE - 1)) && (test_wait_now () < deadline)) {
		const ssize_t received = recv (fd, response + total, SERVER_TEST_RESPONSE_SIZE - 1 - total, 0);
		if (received > 0) {
			total += (size_t) received;
			response[total] = '\0';

			complete = (strstr (response, "\r\n\r\n") != NULL);
		}

		else if (!received) break;
	}

	response[total] = '\0';

	return complete && server_test_starts_with (response, status_ok);

}

// a client whose request was answered and whose connection stays, without another request: a thread that gives
// back its idle connection in that moment closes the new one after its response, so it is asked for until one stays
static int server_test_pressure_kept (const ServerTest *server) {

	const int fd = server_test_connect_kept (server);

	char response[SERVER_TEST_RESPONSE_SIZE] = { 0 };
	server_test_kept_response (fd, response);
	test_check (server_test_starts_with (response, status_ok), "the request of a kept connection was not answered");

	return fd;

}

// the seconds that the handler of a stream takes between two of its pieces, and what its client reads each tenth
// of a second after them, some times the least that is asked
#define SERVER_TEST_PRESSURE_PAUSE_SECONDS		8
#define SERVER_TEST_PRESSURE_PAUSE_PIECE		5120

// the tenths of a second before the client of the stream takes its first piece: its thread waits for it for
// longer than the kernel of a client takes the start of a response by itself
#define SERVER_TEST_PRESSURE_PAUSE_PARTS		8

// a client takes the first piece of a stream after a moment, and the handler of the stream takes some seconds before
// the next one, while the other threads of the pool wait for clients that read slowly, more than the least. Requests
// wait when the stream goes on. The time that its handler took is not of its client: one that reads the rest slowly
// keeps its thread and has its whole stream, and one that reads nothing more ends as any other
static void server_test_pressure_pause (const bool reads) {

	// a client that reads takes the whole piece inside its send timeout: with a machine that is many times slower,
	// like under valgrind, the piece needs that many times more
	ServerTest *server = server_test_pressure_start (
		SERVER_TEST_PRESSURE_THREADS,
		reads ? (SERVER_TEST_PRESSURE_SEND_TIMEOUT * test_time_scale ()) : SERVER_TEST_PRESSURE_SEND_TIMEOUT
	);

	__atomic_store_n (&pause_ready, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_go, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_ended, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pause_failed, 0, __ATOMIC_SEQ_CST);

	ServerTestPressureReader reader = { -1, false, false, 0, SERVER_TEST_PRESSURE_PAUSE_PIECE, 0, false, 0, 0, 0, false, 0 };
	reader.fd = server_test_pressure_connect (server->port, "127.0.0.2", pause_request, SERVER_TEST_PRESSURE_BUFFER);
	// what it takes at first can be a little more than the first piece
	reader.whole = SERVER_TEST_PAUSE_FIRST + SERVER_TEST_BIG_RESPONSE_SIZE - SERVER_TEST_PRESSURE_READ_SIZE;

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_PAUSE_PARTS; idx++) server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);

	(void) sock_set_timeout (reader.fd, SERVER_TEST_RECEIVE_TIMEOUT);
	server_test_pressure_take (reader.fd, SERVER_TEST_PAUSE_FIRST);
	reader.read = SERVER_TEST_PAUSE_FIRST;

	test_check_unsigned_eq (test_wait_counter (&pause_ready, 1, TEST_WAIT_SECONDS), 1, NULL);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS - 1] = { "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	ServerTestPressureReader slow[SERVER_TEST_PRESSURE_THREADS - 1];
	pthread_t slow_threads[SERVER_TEST_PRESSURE_THREADS - 1];
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		slow[idx] = (ServerTestPressureReader) { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
		slow[idx].fd = server_test_pressure_client (server->port, addresses[idx]);

		test_check_int_eq (pthread_create (&slow_threads[idx], NULL, server_test_pressure_reader, &slow[idx]), 0, NULL);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS - 1, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS - 1, NULL
	);

	(void) sleep (SERVER_TEST_PRESSURE_PAUSE_SECONDS);

	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a response ended without pressure");

	// more requests than the threads that a pool could free at once: they keep waiting
	int naps[SERVER_TEST_PRESSURE_NAPS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_NAPS; idx++) {
		naps[idx] = server_test_connect (server->port);
		server_test_send (naps[idx], nap_request);
	}

	pthread_t thread;
	if (reads) test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_reader, &reader), 0, NULL);

	__atomic_store_n (&pause_go, true, __ATOMIC_SEQ_CST);

	const double went = test_wait_now ();

	if (reads) {
		server_test_pressure_quiet ();
		server_test_pressure_quiet ();

		test_check_unsigned_eq (
			__atomic_load_n (&pause_failed, __ATOMIC_SEQ_CST), 0, "a stream ended for the time that its handler took"
		);
		test_check_unsigned_eq (server_test_pressure_cuts (server), 0, NULL);

		// what its response had when the rest of it is taken, and after it: a response that ended by the relief is
		// in its count, one that ended by its send timeout only failed. What its client read is only told after it,
		// when its thread was joined
		(void) fprintf (
			stderr, "PAUSE %.2f s after its handler went on: failed %u, ended %u, cuts %u\n",
			test_wait_now () - went, __atomic_load_n (&pause_failed, __ATOMIC_SEQ_CST),
			__atomic_load_n (&pause_ended, __ATOMIC_SEQ_CST), (unsigned int) server_test_pressure_cuts (server)
		);

		reader_server = server;
		reader_went = went;

		server_test_pressure_reader_finish (&reader, thread);

		(void) fprintf (
			stderr, "PAUSE %.2f s after its handler went on: %zu bytes read, failed %u, ended %u, cuts %u\n",
			test_wait_now () - went, reader.read, __atomic_load_n (&pause_failed, __ATOMIC_SEQ_CST),
			__atomic_load_n (&pause_ended, __ATOMIC_SEQ_CST), (unsigned int) server_test_pressure_cuts (server)
		);

		// the little that is left of it does not fit in the small buffer of its socket: its client takes it too
		(void) server_test_drain (reader.fd);

		test_check_unsigned_eq (test_wait_counter (&pause_ended, 1, TEST_WAIT_SECONDS), 1, NULL);
		test_check_unsigned_eq (__atomic_load_n (&pause_failed, __ATOMIC_SEQ_CST), 0, "the stream was cut");
	}

	else {
		test_check_unsigned_eq (
			test_wait_counter (&pause_failed, 1, (unsigned int) SERVER_TEST_PRESSURE_SOON), 1,
			"the stream of a client that stopped reading kept its thread"
		);
		test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");
	}

	(void) close (reader.fd);

	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		__atomic_store_n (&slow[idx].stop, true, __ATOMIC_SEQ_CST);
		test_check_int_eq (pthread_join (slow_threads[idx], NULL), 0, NULL);
		(void) close (slow[idx].fd);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_NAPS; idx++) (void) close (naps[idx]);

	server_test_pressure_stop (server);

}

static void test_server_pressure_pause (void) {

	server_test_pressure_pause (true);

}

static void test_server_pressure_pause_stopped (void) {

	server_test_pressure_pause (false);

}

// a client that reads less than the least that is asked, in bytes each tenth of a second; the tenths of a second
// that another one waits before it reads, more than the time before a response can be judged in a pool with many
// requests waiting; those requests; and the seconds that they are watched
#define SERVER_TEST_PRESSURE_LATE_SLOW			512
#define SERVER_TEST_PRESSURE_LATE_PARTS			3
#define SERVER_TEST_PRESSURE_LATE_WAITING		(SERVER_TEST_PRESSURE_THREADS * 2)
#define SERVER_TEST_PRESSURE_LATE_SECONDS		3

// three threads of a pool wait for clients that read too little and one for a client that starts to read a moment
// late and then reads fast, with twice as many requests waiting as the pool has threads. One of the slow ones
// looks right after the late one started, when what is known of it is still what it had in its own last look,
// nothing, and tells it: it looks at itself with what its client took since then, and its response goes on
static void test_server_pressure_late (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS - 1] = { "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	ServerTestPressureReader slow[SERVER_TEST_PRESSURE_THREADS - 1];
	pthread_t slow_threads[SERVER_TEST_PRESSURE_THREADS - 1];
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		slow[idx] = (ServerTestPressureReader) { -1, false, false, 0, SERVER_TEST_PRESSURE_LATE_SLOW, 0, false, 0, 0, 0, false, 0 };
		slow[idx].fd = server_test_pressure_client (server->port, addresses[idx]);

		test_check_int_eq (pthread_create (&slow_threads[idx], NULL, server_test_pressure_reader, &slow[idx]), 0, NULL);
	}

	// the slow ones wait first: one of them looks between two looks of the late one
	server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);

	ServerTestPressureReader late = { -1, false, false, 0, 0, 0, false, 0, 0, SERVER_TEST_PRESSURE_LATE_PARTS, false, 0 };
	late.fd = server_test_pressure_client (server->port, "127.0.0.2");

	pthread_t late_thread;
	test_check_int_eq (pthread_create (&late_thread, NULL, server_test_pressure_reader, &late), 0, NULL);

	int waiting[SERVER_TEST_PRESSURE_LATE_WAITING];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_LATE_WAITING; idx++) {
		waiting[idx] = server_test_connect (server->port);
		server_test_send (waiting[idx], ok_request);
	}

	(void) sleep (SERVER_TEST_PRESSURE_LATE_SECONDS);

	test_check_false (__atomic_load_n (&late.ended, __ATOMIC_SEQ_CST));

	server_test_pressure_reader_finish (&late, late_thread);

	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		__atomic_store_n (&slow[idx].stop, true, __ATOMIC_SEQ_CST);
		test_check_int_eq (pthread_join (slow_threads[idx], NULL), 0, NULL);
		(void) close (slow[idx].fd);
	}

	(void) close (late.fd);
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_LATE_WAITING; idx++) (void) close (waiting[idx]);

	server_test_pressure_stop (server);

}

// the tenths of a second that a client waits before it reads, what it reads in each one after them, four times the
// least that is asked; the tenths of a second that it has read when the requests arrive; those requests; and the
// seconds in which its response ends
#define SERVER_TEST_PRESSURE_AGAIN_DELAY		150
#define SERVER_TEST_PRESSURE_AGAIN_PIECE		3277
#define SERVER_TEST_PRESSURE_AGAIN_READS		10
#define SERVER_TEST_PRESSURE_AGAIN_WAITING		(SERVER_TEST_PRESSURE_THREADS * 2)
#define SERVER_TEST_PRESSURE_AGAIN_SOON			3.0

// a client that did not read for fifteen seconds, with no request waiting, and that reads again well over the least
// that is asked: its response went on, as no pool needed its thread. Then twice as many requests as the pool has
// threads wait, with its other threads waiting for clients that read fast: its speed of the last seconds is over the
// minimum, the one since its response first waited for it is not yet, so it is the one that ends, and only it
static void test_server_pressure_again (void) {

	ServerTest *server = server_test_pressure_start (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS - 1] = { "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	ServerTestPressureReader fast[SERVER_TEST_PRESSURE_THREADS - 1];
	pthread_t fast_threads[SERVER_TEST_PRESSURE_THREADS - 1];
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		fast[idx] = (ServerTestPressureReader) { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
		fast[idx].fd = server_test_pressure_client (server->port, addresses[idx]);

		test_check_int_eq (pthread_create (&fast_threads[idx], NULL, server_test_pressure_reader, &fast[idx]), 0, NULL);
	}

	ServerTestPressureReader again = {
		-1, false, false, 0, SERVER_TEST_PRESSURE_AGAIN_PIECE, 0, false, 0, 0, SERVER_TEST_PRESSURE_AGAIN_DELAY, false,
		0
	};
	again.fd = server_test_pressure_client (server->port, "127.0.0.2");

	pthread_t again_thread;
	test_check_int_eq (pthread_create (&again_thread, NULL, server_test_pressure_reader, &again), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	// by the clock, and not by the sleeps that a loaded machine makes longer: the requests arrive a second after the
	// client reads again, when its speed since the first wait is still far from the minimum
	const double started = test_wait_now ();
	const unsigned int parts = SERVER_TEST_PRESSURE_AGAIN_DELAY + SERVER_TEST_PRESSURE_AGAIN_READS;
	const double until = started + ((double) parts / 10.0);
	while (test_wait_now () < until) server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);

	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a response ended without pressure");
	test_check_false (__atomic_load_n (&again.ended, __ATOMIC_SEQ_CST));

	int waiting[SERVER_TEST_PRESSURE_AGAIN_WAITING];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_AGAIN_WAITING; idx++) {
		waiting[idx] = server_test_connect (server->port);
		server_test_send (waiting[idx], ok_request);
	}

	const double pressed = test_wait_now ();
	while (
		!__atomic_load_n (&again.ended, __ATOMIC_SEQ_CST)
		&& ((test_wait_now () - pressed) < SERVER_TEST_PRESSURE_AGAIN_SOON)
	) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	const double ended = test_wait_now () - pressed;
	const bool was_ended = __atomic_load_n (&again.ended, __ATOMIC_SEQ_CST);
	const u64 cuts = server_test_pressure_cuts (server);

	__atomic_store_n (&again.stop, true, __ATOMIC_SEQ_CST);
	test_check_int_eq (pthread_join (again_thread, NULL), 0, NULL);

	(void) fprintf (
		stderr, "AGAIN ended %d, %.2f s after the requests, %.2f s after its response: %zu bytes read, %u cuts\n",
		was_ended, ended, pressed - started, again.read, (unsigned int) cuts
	);

	test_check (was_ended, "the client that reads again kept its thread with its whole speed under the least");
	test_check_unsigned_eq (cuts, 1, "a response of a client that reads fast ended");
	test_check (again.read < SERVER_TEST_BIG_RESPONSE_SIZE, NULL);

	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		test_check_false (__atomic_load_n (&fast[idx].ended, __ATOMIC_SEQ_CST));

		__atomic_store_n (&fast[idx].stop, true, __ATOMIC_SEQ_CST);
		test_check_int_eq (pthread_join (fast_threads[idx], NULL), 0, NULL);
		(void) close (fast[idx].fd);
	}

	(void) close (again.fd);
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_AGAIN_WAITING; idx++) (void) close (waiting[idx]);

	server_test_pressure_stop (server);

}

#define SERVER_TEST_PRESSURE_IDLE				2
#define SERVER_TEST_PRESSURE_IDLE_SECONDS		5

// with a thread for each connection: a pool keeps two idle connections and three of its threads wait for clients
// that do not read. The thread that is left goes from one idle connection to the other, and the one that it gives
// back waits in the queue for an instant, again and again: it is not a request that waits for a thread, and no
// response ends for it
static void test_server_pressure_idle (void) {

	if (server_test_handler_type != CERVER_HANDLER_TYPE_THREADS) return;

	ServerTest *server = server_test_pressure_start_kept (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	int kept[SERVER_TEST_PRESSURE_IDLE];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_IDLE; idx++) kept[idx] = server_test_pressure_kept (server);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS - 1] = { "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	int clients[SERVER_TEST_PRESSURE_THREADS - 1];
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		clients[idx] = server_test_pressure_client (server->port, addresses[idx]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS - 1, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS - 1, NULL
	);

	(void) sleep (SERVER_TEST_PRESSURE_IDLE_SECONDS);

	test_check_unsigned_eq (
		server_test_pressure_cuts (server), 0, "a response ended for the idle connections that wait for a thread"
	);
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 0, NULL);

	// and they are still kept
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_IDLE; idx++) {
		server_test_send (kept[idx], ok_request);
		test_check (
			server_test_pressure_answered (kept[idx], TEST_WAIT_SECONDS), "the request of an idle connection was not answered"
		);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_IDLE; idx++) (void) close (kept[idx]);
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// with a thread for each connection: every thread of a pool waits for a client that does not read, and the idle
// connection that one of them gave back waits in the queue. Its next request arrives there, as the one of a proxy
// that uses its connections again: it waited for longer than a free thread would take, so it counts, a response
// ends and the request is answered long before the send timeout
static void test_server_pressure_kept (void) {

	if (server_test_handler_type != CERVER_HANDLER_TYPE_THREADS) return;

	ServerTest *server = server_test_pressure_start_kept (SERVER_TEST_PRESSURE_THREADS, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	const int kept = server_test_pressure_kept (server);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	int clients[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		clients[idx] = server_test_pressure_client (server->port, addresses[idx]);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	server_test_send (kept, ok_request);
	test_check (
		server_test_pressure_answered (kept, (unsigned int) SERVER_TEST_PRESSURE_SOON),
		"the request of a kept connection waited for the send timeout of the clients that do not read"
	);

	test_check (server_test_pressure_cuts (server) >= 1, "no response ended to free a thread");

	(void) close (kept);
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (clients[idx]);

	server_test_pressure_stop (server);

}

// reads a connection to its end
// returns the error that ended it, 0 when its server closed it
static int server_test_pressure_end (const int fd) {

	char buffer[SERVER_TEST_RESPONSE_SIZE];

	ssize_t received = 1;
	while (received > 0) received = recv (fd, buffer, SERVER_TEST_RESPONSE_SIZE, 0);

	return received ? errno : 0;

}

// a pool with a single thread: the response of a client that does not read ends when another request waits
static void test_server_pressure_single (void) {

	ServerTest *server = server_test_pressure_start (1, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	const int client = server_test_pressure_client (server->port, "127.0.0.2");

	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	server_test_pressure_quiet ();
	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a response ended without pressure");

	test_check (
		server_test_pressure_request (server) < SERVER_TEST_PRESSURE_SOON,
		"a request waited for the send timeout of the client that does not read"
	);

	test_check_unsigned_eq (server_test_pressure_cuts (server), 1, NULL);

	// its connection was reset: what it did not take does not stay in the kernel until it does
	test_check_int_eq (
		server_test_pressure_end (client), ECONNRESET, "the connection of the response that ended was not reset"
	);

	(void) close (client);

	server_test_pressure_stop (server);

}

// the round trips of the tests, in microseconds, the second one of a client that is near, and the secs before what a
// client that reads took is known: two of the first one, and longer when its connection tells no round trip until
// then. No test waits for the last time
#define SERVER_TEST_FAR_ROUND_TRIP				600000
#define SERVER_TEST_FAR_NEAR					200
#define SERVER_TEST_FAR_LONGEST					10000000
#define SERVER_TEST_FAR_CONFIRMS				1.2
#define SERVER_TEST_FAR_UNKNOWN					2.0
#define SERVER_TEST_FAR_NEVER					600.0

// the requests that wait, more than twice the threads of a pool with one: its clients are judged as soon as they can be
#define SERVER_TEST_FAR_WAITING					3

// the secs in which the response of a client that has room and takes nothing ends, however far away it is, and when
// its response went on for some seconds before
#define SERVER_TEST_FAR_LEAST					2.2
#define SERVER_TEST_FAR_MOST					3.6
#define SERVER_TEST_FAR_PATIENT_LEAST			3.5
#define SERVER_TEST_FAR_PATIENT_MOST			5.6

// the same for one that has no room: it is watched for two seconds after its distance, or after the most of them
#define SERVER_TEST_FAR_CLOSED_LEAST			3.2
#define SERVER_TEST_FAR_CLOSED_MOST				4.3
#define SERVER_TEST_FAR_CLOSED_LONGEST_LEAST	4.2
#define SERVER_TEST_FAR_CLOSED_LONGEST_MOST		5.4

// the tenths of a second that the client of the pieces stops for
#define SERVER_TEST_FAR_PATIENT_STOP			65

// the most milliseconds between two turns of a client that reads on time, that takes twice the least with them, and
// the times that the test starts again when one of them was later
#define SERVER_TEST_FAR_LATE					250
#define SERVER_TEST_FAR_TRIES					5

static void server_test_far_wait (const ServerTest *server, int *waiting) {

	for (unsigned int idx = 0; idx < SERVER_TEST_FAR_WAITING; idx++) {
		waiting[idx] = server_test_connect (server->port);
		server_test_send (waiting[idx], ok_request);
	}

}

static void server_test_far_check (const double took, const double least, const double most) {

	(void) fprintf (stderr, "FAR the response ended in %.2f s\n", took);

	test_check (took >= least, "the response of a client that is far away ended before what it takes can be known");
	test_check (took <= (most * test_time_scale ()), "a client that is far away and takes nothing kept its thread");

}

// the clients whose responses ended and that the machine did not let read on time, out of the ones that ended: they
// have what was on its way to take before they know it
static unsigned int server_test_far_late (ServerTestPressureReader *readers, const unsigned int cuts) {

	unsigned int ended = 0;
	unsigned int late = 0;
	const double start = test_wait_now ();
	while ((ended < cuts) && ((test_wait_now () - start) < TEST_WAIT_SECONDS)) {
		server_test_sleep (SERVER_TEST_PRESSURE_EAGER_PAUSE);

		ended = 0;
		late = 0;
		for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
			if (__atomic_load_n (&readers[idx].ended, __ATOMIC_SEQ_CST)) {
				ended += 1;
				if (__atomic_load_n (&readers[idx].late, __ATOMIC_SEQ_CST) > SERVER_TEST_FAR_LATE) late += 1;
			}
		}
	}

	return late;

}

// every thread of a pool sends to a client that reads and is far away, with many requests waiting: what they took is
// known only after two round trips, and none of their responses ends
// returns false when one ended and its client did not read on time, so it says nothing
static bool server_test_pressure_far_once (
	const unsigned int round_trip, const bool known, const double confirms
) {

	// all of it is sent before the send timeout also in a machine without time for it
	ServerTest *server = server_test_pressure_start (
		SERVER_TEST_PRESSURE_THREADS, (u32) (SERVER_TEST_PRESSURE_SEND_TIMEOUT * test_time_scale ())
	);

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	test_far_start (round_trip, known, confirms);

	ServerTestPressureReader readers[SERVER_TEST_PRESSURE_THREADS];
	pthread_t threads[SERVER_TEST_PRESSURE_THREADS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		readers[idx] = (ServerTestPressureReader) { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
		readers[idx].fd = server_test_pressure_client (server->port, addresses[idx]);

		test_check_int_eq (pthread_create (&threads[idx], NULL, server_test_pressure_reader, &readers[idx]), 0, NULL);
	}

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_PRESSURE_THREADS, NULL
	);

	int naps[SERVER_TEST_PRESSURE_NAPS];
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_NAPS; idx++) {
		naps[idx] = server_test_connect (server->port);
		server_test_send (naps[idx], nap_request);
	}

	server_test_pressure_quiet ();

	// a machine without time for its clients can end one of them also after this: with its times scaled, what is left
	// to check is that all of it gets to them
	if (test_time_scale () > TEST_TIME_SCALE_DEFAULT) {
		http_cerver_set_send_pressure_relief ((HttpCerver *) server->cerver->cerver_data, false);
	}

	const unsigned int cuts = (unsigned int) server_test_pressure_cuts (server);
	const bool judged = !cuts || (server_test_far_late (readers, cuts) < cuts);
	if (judged) test_check_unsigned_eq (cuts, 0, "the response of a client that reads and is far away ended");

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) {
		if (judged) server_test_pressure_reader_finish (&readers[idx], threads[idx]);

		else {
			__atomic_store_n (&readers[idx].stop, true, __ATOMIC_SEQ_CST);
			test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
		}

		(void) close (readers[idx].fd);
	}

	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_NAPS; idx++) (void) close (naps[idx]);

	test_far_end ();

	server_test_pressure_stop (server);

	return judged;

}

static void server_test_pressure_far (const unsigned int round_trip, const bool known, const double confirms) {

	bool judged = false;
	for (unsigned int idx = 0; (idx < SERVER_TEST_FAR_TRIES) && !judged; idx++) {
		judged = server_test_pressure_far_once (round_trip, known, confirms);
		if (!judged) (void) fprintf (stderr, "FAR a response ended, but the machine did not let its client read on time\n");
	}

	// a machine whose times are not scaled lets a client read on time in one of them
	if (!judged) {
		(void) fprintf (stderr, "FAR NOT JUDGED in %d tries\n", SERVER_TEST_FAR_TRIES);
		test_check (test_time_scale () > TEST_TIME_SCALE_DEFAULT, "no client that is far away read on time");
	}

}

static void test_server_pressure_far (void) {

	server_test_pressure_far (SERVER_TEST_FAR_ROUND_TRIP, true, SERVER_TEST_FAR_CONFIRMS);

}

// the first round trip was the one of a client that is near, and then its network is slow: what it takes is known
// long after two of them. Its kernel has room all that time
static void test_server_pressure_far_slow (void) {

	server_test_pressure_far (SERVER_TEST_FAR_NEAR, true, SERVER_TEST_FAR_CONFIRMS);

}

// the connection tells no round trip until its client confirms something: it is not taken for one that is near
static void test_server_pressure_far_unknown (void) {

	server_test_pressure_far (SERVER_TEST_FAR_ROUND_TRIP, false, SERVER_TEST_FAR_UNKNOWN);

}

// the only thread of a pool sends to a client that is far away and takes nothing: its response ends all the same
static void server_test_pressure_far_stopped (const unsigned int round_trip, const double least, const double most) {

	ServerTest *server = server_test_pressure_start (1, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	test_far_start (round_trip, true, SERVER_TEST_FAR_NEVER);

	const int client = server_test_pressure_client (server->port, "127.0.0.2");
	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	const double start = test_wait_now ();

	int waiting[SERVER_TEST_FAR_WAITING];
	server_test_far_wait (server, waiting);

	(void) server_test_pressure_request (server);
	server_test_far_check (test_wait_now () - start, least, most);

	test_check_unsigned_eq (server_test_pressure_cuts (server), 1, NULL);

	(void) close (client);
	for (unsigned int idx = 0; idx < SERVER_TEST_FAR_WAITING; idx++) (void) close (waiting[idx]);

	test_far_end ();

	server_test_pressure_stop (server);

}

static void test_server_pressure_far_stopped (void) {

	server_test_pressure_far_stopped (SERVER_TEST_FAR_ROUND_TRIP, SERVER_TEST_FAR_LEAST, SERVER_TEST_FAR_MOST);

}

// one that tells a distance that no client has gains no more than the most of them
static void test_server_pressure_far_longest (void) {

	server_test_pressure_far_stopped (SERVER_TEST_FAR_LONGEST, SERVER_TEST_FAR_LEAST, SERVER_TEST_FAR_MOST);

}

// a connection that never tells its round trip, of a client that takes nothing, is one of the longest
static void test_server_pressure_far_untold (void) {

	server_test_pressure_far_stopped (0, SERVER_TEST_FAR_LEAST, SERVER_TEST_FAR_MOST);

}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)

// one that has no room is counted from when its distance passed, and it is watched after it. A kernel before 5.4 does
// not tell whether it has
static void test_server_pressure_far_closed (void) {

	test_far_window = 0;

	server_test_pressure_far_stopped (
		SERVER_TEST_FAR_ROUND_TRIP, SERVER_TEST_FAR_CLOSED_LEAST, SERVER_TEST_FAR_CLOSED_MOST
	);

	test_far_window = TEST_FAR_WINDOW;

}

// the same with a distance that no client has: only the most of them counts
static void test_server_pressure_far_closed_longest (void) {

	test_far_window = 0;

	server_test_pressure_far_stopped (
		SERVER_TEST_FAR_LONGEST, SERVER_TEST_FAR_CLOSED_LONGEST_LEAST, SERVER_TEST_FAR_CLOSED_LONGEST_MOST
	);

	test_far_window = TEST_FAR_WINDOW;

}

#endif

// a client that is far away took the pieces of a stream for some seconds, and stops in its first wait: the time of its
// distance is not added to the one that it has for what it took before
static void test_server_pressure_far_patient (void) {

	ServerTest *server = server_test_pressure_start (1, SERVER_TEST_PRESSURE_SEND_TIMEOUT);

	__atomic_store_n (&parts_first, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&parts_ready, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&parts_go, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&parts_ended, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&parts_failed, 0, __ATOMIC_SEQ_CST);

	// what it took pays for less than a second: only its distance is what this test asks about
	http_cerver_set_send_pressure_min_rate ((HttpCerver *) server->cerver->cerver_data, SERVER_TEST_PRESSURE_DEAR_RATE);

	test_far_start (SERVER_TEST_FAR_LONGEST, true, SERVER_TEST_FAR_NEVER);

	ServerTestPressureReader reader = { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
	reader.piece = SERVER_TEST_PRESSURE_STREAM_SIZE;
	reader.eager = true;
	reader.stops_at = SERVER_TEST_PARTS * SERVER_TEST_PART_SIZE;
	reader.stop_parts = SERVER_TEST_FAR_PATIENT_STOP;
	reader.fd = server_test_pressure_connect (server->port, "127.0.0.2", parts_request, SERVER_TEST_PRESSURE_BUFFER);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_reader, &reader), 0, NULL);

	test_check_unsigned_eq (test_wait_counter (&parts_ready, 1, TEST_WAIT_SECONDS), 1, NULL);

	for (double waited = 0; !__atomic_load_n (&reader.stopped, __ATOMIC_SEQ_CST) && (waited < TEST_WAIT_SECONDS); waited += 0.01) {
		server_test_sleep (SERVER_TEST_PARTS_POLL);
	}
	test_check_true (__atomic_load_n (&reader.stopped, __ATOMIC_SEQ_CST));

	int waiting[SERVER_TEST_FAR_WAITING];
	server_test_far_wait (server, waiting);

	const double start = test_wait_now ();
	__atomic_store_n (&parts_go, true, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (test_wait_counter (&parts_failed, 1, TEST_WAIT_SECONDS), 1, NULL);
	server_test_far_check (test_wait_now () - start, SERVER_TEST_FAR_PATIENT_LEAST, SERVER_TEST_FAR_PATIENT_MOST);

	__atomic_store_n (&reader.stop, true, __ATOMIC_SEQ_CST);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	(void) close (reader.fd);
	for (unsigned int idx = 0; idx < SERVER_TEST_FAR_WAITING; idx++) (void) close (waiting[idx]);

	test_far_end ();

	server_test_pressure_stop (server);

}

// the client of the response before was near & read: the next one of its thread is far away and takes nothing, and it is
// judged with its own round trip and with what it took itself
static void test_server_pressure_next (void) {

	ServerTest *server = server_test_pressure_start (1, SERVER_TEST_PRESSURE_READS_TIMEOUT);

	ServerTestPressureReader reader = { -1, false, false, 0, 0, 0, false, 0, 0, 0, false, 0 };
	reader.piece = SERVER_TEST_PRESSURE_FAST_SIZE;
	reader.fd = server_test_pressure_connect (server->port, "127.0.0.2", big_request, SERVER_TEST_PRESSURE_FAST_BUFFER);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_pressure_reader, &reader), 0, NULL);

	server_test_pressure_quiet ();

	server_test_pressure_reader_finish (&reader, thread);
	(void) close (reader.fd);

	test_far_start (SERVER_TEST_FAR_ROUND_TRIP, true, SERVER_TEST_FAR_NEVER);

	const int client = server_test_pressure_client (server->port, "127.0.0.3");
	test_check_unsigned_eq (test_wait_counter (&big_started, 2, TEST_WAIT_SECONDS), 2, NULL);

	const double start = test_wait_now ();

	int waiting[SERVER_TEST_FAR_WAITING];
	server_test_far_wait (server, waiting);

	(void) server_test_pressure_request (server);
	server_test_far_check (test_wait_now () - start, SERVER_TEST_FAR_LEAST, SERVER_TEST_FAR_MOST);
	test_check_unsigned_eq (server_test_pressure_cuts (server), 1, NULL);

	for (unsigned int idx = 0; idx < SERVER_TEST_FAR_WAITING; idx++) (void) close (waiting[idx]);

	(void) close (client);

	test_far_end ();

	server_test_pressure_stop (server);

}

// the send deadline of a response is renewed while its client takes it: the tests use a send timeout of two seconds
// that counts as the one that nobody chose, and clients far from the least rate that they set, 64 KiB per second,
// because what a kernel confirms comes in steps
#define SERVER_TEST_RENEW_TIMEOUT				2000
#define SERVER_TEST_RENEW_MIN_RATE				((u64) 1 << 16)
#define SERVER_TEST_RENEW_BUFFER				4096

// the bytes of a read and the reads of a second of a client that takes 2 MiB per second: all the big response in
// eight seconds, four send timeouts; and the ones of one that takes 1 KiB per second. With the scale of the run, the
// reads are that much apart, as its send timeout is that much longer
#define SERVER_TEST_RENEW_READS					20
#define SERVER_TEST_RENEW_FAST_PIECE			((size_t) 104858)
#define SERVER_TEST_RENEW_SLOW_PIECE			((size_t) 51)

// the most seconds of a client that is taken to the end of its response
#define SERVER_TEST_RENEW_PATIENCE				100.0

// the request of the clients of these tests, the one of the big response without it
static const char *renew_request = NULL;

static ServerTestOptions server_test_renew_options (void) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = SERVER_TEST_PRESSURE_THREADS;
	options.queue_size = SERVER_TEST_PRESSURE_QUEUE;
	options.renewed_send_timeout = SERVER_TEST_RENEW_TIMEOUT;
	options.send_min_rate = SERVER_TEST_RENEW_MIN_RATE;
	// no deadline is renewed without the relief of the pools, that is off by default
	options.send_relief = true;

	return options;

}

static ServerTest *server_test_renew_start (const ServerTestOptions *options) {

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	__atomic_store_n (&big_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_sent, 0, __ATOMIC_SEQ_CST);

	ServerTest *server = server_test_start (options);
	test_check_bool_eq (
		http_cerver_get_send_pressure_relief ((const HttpCerver *) server->cerver->cerver_data), options->send_relief, NULL
	);

	return server;

}

// the send timeout of the tests, in seconds
static double server_test_renew_timeout (void) {

	return (double) test_milliseconds (SERVER_TEST_RENEW_TIMEOUT) / 1000.0;

}

// takes the big response of a connection, a piece each time and some times a second, until it has all of it, its
// cerver ends it or the patience of the test ends; a piece of 0 never reads: it only waits for its cerver
// what a test measures is when its cerver gave the response up, and not when its client ends: a slow one still takes
// for a long time what its kernel kept, so the handler that failed is looked at in each turn, and the client stops
// returns the bytes that it took, and the seconds until the handler failed, 0 if it did not
static size_t server_test_renew_take (const int fd, const size_t piece, double *failed) {

	char *buffer = (char *) malloc (piece ? piece : 1);
	test_check_ptr (buffer);

	size_t taken = 0;
	*failed = 0;

	const double start = test_wait_now ();
	const double patience = SERVER_TEST_RENEW_PATIENCE * (double) test_time_scale ();

	bool ended = false;
	while (!ended && (taken < SERVER_TEST_BIG_RESPONSE_SIZE) && ((test_wait_now () - start) < patience)) {
		// a piece is what it takes each time, in as many reads as its kernel gives it
		size_t left = piece;
		while (left && !ended) {
			const ssize_t bytes = recv (fd, buffer, left, MSG_DONTWAIT);
			if (bytes > 0) {
				taken += (size_t) bytes;
				left -= (size_t) bytes;
			}

			else {
				if (!bytes || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) ended = true;
				left = 0;
			}
		}

		if (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST)) {
			*failed = test_wait_now () - start;
			ended = true;
		}

		else if (!piece && __atomic_load_n (&big_sent, __ATOMIC_SEQ_CST)) {
			ended = true;
		}

		if (!ended) server_test_sleep ((1000000000L / SERVER_TEST_RENEW_READS) * (long) test_time_scale ());
	}

	free (buffer);

	return taken;

}

// takes all the big response of a connection, while the responses of other clients of the test can fail
static size_t server_test_renew_take_whole (const int fd, const size_t piece) {

	char *buffer = (char *) malloc (piece);
	test_check_ptr (buffer);

	size_t taken = 0;

	const double start = test_wait_now ();
	const double patience = SERVER_TEST_RENEW_PATIENCE * (double) test_time_scale ();

	bool ended = false;
	while (!ended && (taken < SERVER_TEST_BIG_RESPONSE_SIZE) && ((test_wait_now () - start) < patience)) {
		size_t left = piece;
		while (left && !ended) {
			const ssize_t bytes = recv (fd, buffer, left, MSG_DONTWAIT);
			if (bytes > 0) {
				taken += (size_t) bytes;
				left -= (size_t) bytes;
			}

			else {
				if (!bytes || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) ended = true;
				left = 0;
			}
		}

		if (!ended) server_test_sleep ((1000000000L / SERVER_TEST_RENEW_READS) * (long) test_time_scale ());
	}

	free (buffer);

	return taken;

}

// a client that takes its response has a buffer where a piece fits, and one that does not take it a small one: what
// the kernel of that one confirms without it is far under the least rate
static int server_test_renew_client (const ServerTest *server, const size_t piece) {

	return server_test_pressure_connect (
		server->port, "127.0.0.2", renew_request ? renew_request : big_request,
		(piece >= SERVER_TEST_RENEW_FAST_PIECE) ? SERVER_TEST_PRESSURE_FAST_BUFFER : SERVER_TEST_RENEW_BUFFER
	);

}

// the seconds that the cerver takes to give up the big response of a client that takes a piece each time, counted
// until its handler fails; the send timeouts that some tests choose are not scaled, and they do not need to be: the
// clients of a run with a scale are slower, and what is measured does not wait for them
static double server_test_renew_ends (const ServerTest *server, const size_t piece, size_t *taken) {

	const int client = server_test_renew_client (server, piece);

	double failed = 0;
	*taken = server_test_renew_take (client, piece, &failed);

	test_check (failed > 0, "the handler of the response did not fail");

	(void) close (client);

	return failed;

}

// a client that takes its response for longer than its send timeout, four of them, has all of it
static void test_server_renew_whole (void) {

	ServerTestOptions options = server_test_renew_options ();
	ServerTest *server = server_test_renew_start (&options);

	const double start = test_wait_now ();

	const int client = server_test_renew_client (server, SERVER_TEST_RENEW_FAST_PIECE);
	double failed = 0;
	const size_t taken = server_test_renew_take (client, SERVER_TEST_RENEW_FAST_PIECE, &failed);

	test_check (taken >= SERVER_TEST_BIG_RESPONSE_SIZE, "a client that took its response was not sent all of it");
	test_check (
		(test_wait_now () - start) > (2.0 * server_test_renew_timeout ()),
		"the response did not take more than two send timeouts: the test did not need its deadline to be renewed"
	);

	test_check_unsigned_eq (test_wait_counter (&big_sent, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 0, NULL);

	(void) close (client);

	server_test_pressure_stop (server);

}

// what the thread that stops a cerver during a test of the renewal is told, and the seconds that the stop took
typedef struct ServerTestRenewStop {

	ServerTest *server;
	double seconds;

} ServerTestRenewStop;

static void *server_test_renew_stopper (void *stop_ptr) {

	ServerTestRenewStop *stop = (ServerTestRenewStop *) stop_ptr;

	// half a send timeout after the response started
	const double wait = 0.5 * server_test_renew_timeout ();
	const double start = test_wait_now ();
	while ((test_wait_now () - start) < wait) server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);

	const double stopped = test_wait_now ();
	server_test_pressure_stop (stop->server);
	stop->seconds = test_wait_now () - stopped;

	return NULL;

}

// a cerver stops while a client takes its response, that would take four send timeouts. Returns the seconds of its stop
static double server_test_renew_stop_takes (const bool renewed) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_progress_off = !renewed;
	ServerTest *server = server_test_renew_start (&options);

	const int client = server_test_renew_client (server, SERVER_TEST_RENEW_FAST_PIECE);

	ServerTestRenewStop stop = { server, 0 };
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_renew_stopper, &stop), 0, NULL);

	double failed = 0;
	const size_t taken = server_test_renew_take (client, SERVER_TEST_RENEW_FAST_PIECE, &failed);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	(void) printf (
		"the stop of its cerver, %s, took %.2f send timeouts; its client took %zu bytes\n",
		renewed ? "with the renewal" : "without the renewal", stop.seconds / server_test_renew_timeout (), taken
	);

	test_check (taken < SERVER_TEST_BIG_RESPONSE_SIZE, "the response of a cerver that stopped was sent whole");

	(void) close (client);

	return stop.seconds;

}

// nothing is renewed for a cerver that stops: its stop takes what it takes without the renewal, when a response ends
// with the send timeout that runs
static void test_server_renew_stop (void) {

	const double without = server_test_renew_stop_takes (false);
	const double with = server_test_renew_stop_takes (true);

	test_check (
		with < (without + (0.5 * server_test_renew_timeout ())),
		"the stop of a cerver waited for a client that takes its response slowly"
	);

}

// the same client, with the renewal off: its response ends after its send timeout, as before
static void test_server_renew_off (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_progress_off = true;
	ServerTest *server = server_test_renew_start (&options);

	test_check_false (http_cerver_get_send_progress ((const HttpCerver *) server->cerver->cerver_data));

	size_t taken = 0;
	const double seconds = server_test_renew_ends (server, SERVER_TEST_RENEW_FAST_PIECE, &taken);

	test_check (
		taken < SERVER_TEST_BIG_RESPONSE_SIZE,
		"a response that takes four send timeouts was sent whole without the renewal"
	);
	test_check (seconds < (2.0 * server_test_renew_timeout ()), "the response did not end after its send timeout");
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 1, NULL);

	server_test_pressure_stop (server);

}

// the same client, of a cerver with its defaults: the renewal is on but the relief of the pools is not, and no deadline
// is renewed without it
static void test_server_renew_default (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_relief = false;
	ServerTest *server = server_test_renew_start (&options);

	const HttpCerver *http_cerver = (const HttpCerver *) server->cerver->cerver_data;
	test_check_true (http_cerver_get_send_progress (http_cerver));
	test_check_false (http_cerver_get_send_pressure_relief (http_cerver));

	size_t taken = 0;
	const double seconds = server_test_renew_ends (server, SERVER_TEST_RENEW_FAST_PIECE, &taken);

	test_check (
		taken < SERVER_TEST_BIG_RESPONSE_SIZE,
		"a response that takes four send timeouts was sent whole without the relief of the pools"
	);
	test_check (seconds >= (0.9 * server_test_renew_timeout ()), "the response ended before its send timeout");
	test_check (seconds < (2.0 * server_test_renew_timeout ()), "the response did not end after its send timeout");
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 1, NULL);

	server_test_pressure_stop (server);

}

// the response of a client that does not take the least rate ends after its send timeout: one that never reads, and
// one that takes 1 KiB per second
static void server_test_renew_cut (const size_t piece, const char *message) {

	ServerTestOptions options = server_test_renew_options ();
	ServerTest *server = server_test_renew_start (&options);

	size_t taken = 0;
	const double seconds = server_test_renew_ends (server, piece, &taken);

	test_check (taken < SERVER_TEST_BIG_RESPONSE_SIZE, message);
	test_check (seconds >= (0.9 * server_test_renew_timeout ()), "the response ended before its send timeout");
	test_check (seconds < (1.8 * server_test_renew_timeout ()), message);
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 1, NULL);

	server_test_pressure_stop (server);

}

static void test_server_renew_no_reader (void) {

	server_test_renew_cut (0, "the response of a client that does not read was given its send timeout again");

}

static void test_server_renew_slow (void) {

	server_test_renew_cut (
		SERVER_TEST_RENEW_SLOW_PIECE, "the response of a client under the least rate was given its send timeout again"
	);

}

// all the time of a response ends it, also while its client takes it
#define SERVER_TEST_RENEW_MAX					5000

// the same with a response that is a stream, by pieces: the bytes of a piece that takes longer than a send timeout
// with the client that takes 2 MiB per second, 8 MiB, two of them in the big response; and the ones of a small one
#define SERVER_TEST_RENEW_PIECES_LARGE			((size_t) 1 << 23)
#define SERVER_TEST_RENEW_PIECES_SMALL			((size_t) 1 << 17)

// the request of the stream by pieces of a test, the one of the route whose handler sends it without it
static const char *renew_request_other = NULL;

// runs a test of the renewal with the big response by pieces of a size
static void server_test_renew_pieces (const size_t size, void (*test) (void)) {

	__atomic_store_n (&big_pieces_size, size, __ATOMIC_SEQ_CST);
	renew_request = renew_request_other ? renew_request_other : big_pieces_request;

	test ();

	renew_request = NULL;
	__atomic_store_n (&big_pieces_size, 0, __ATOMIC_SEQ_CST);

}

// with the renewal off a large piece ends after its send timeout, as before
static void test_server_renew_pieces_off (void) {

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, test_server_renew_off);

}

// and with the defaults of a cerver, whose relief of the pools is off
static void test_server_renew_pieces_default (void) {

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, test_server_renew_default);

}

// a client that does not read, and one under the least rate, are not given the send timeout of a piece again
static void test_server_renew_pieces_no_reader (void) {

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, test_server_renew_no_reader);

}

static void test_server_renew_pieces_slow (void) {

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, test_server_renew_slow);

}

// the last bytes of a stream by pieces that ended: its last chunk
#define SERVER_TEST_RENEW_PIECES_END			"0\r\n\r\n"
#define SERVER_TEST_RENEW_PIECES_END_SIZE		5

// what the client of a stream by pieces takes each time, the piece of a fast one without it
static size_t renew_pieces_pace = 0;

// what the client of a stream takes each time in the tests of all the time of a response, 1 MiB per second: its 16
// MiB take three times that time, so a deadline of a piece passes after it whatever its kernel keeps of the stream
#define SERVER_TEST_RENEW_PIECES_MAX_PACE		((size_t) 52429)

// the connection of a request that waits for a thread while a stream is taken, none without it: once the stream
// took longer than what its test asks for and one send timeout more, that request still waits
static int renew_pieces_waiting = -1;

// the first bytes of a stream that its client keeps, where its head ends
#define SERVER_TEST_RENEW_PIECES_HEAD			1024

// the bytes of a chunk of a size more than the ones of its data: its size in hexadecimal and its two ends of line
static size_t server_test_renew_pieces_chunk (size_t size) {

	size_t digits = 0;
	for (; size; size >>= 4) digits += 1;

	return digits + 4;

}

// a client takes all the big response by pieces, a piece of its own each time and some times a second, for longer
// than some time: the stream arrives whole, with the exact bytes of its head, of each one of its chunks and of the
// last one, and its handler did not fail
static void server_test_renew_pieces_taken (
	const int client, const double start, const double longer, const char *message
) {

	const size_t size = __atomic_load_n (&big_pieces_size, __ATOMIC_SEQ_CST);
	const size_t total = SERVER_TEST_BIG_RESPONSE_SIZE;
	const size_t pieces = (total + size - 1) / size;
	const size_t last = total - ((pieces - 1) * size);

	// what it takes each time
	const size_t pace = renew_pieces_pace ? renew_pieces_pace : SERVER_TEST_RENEW_FAST_PIECE;

	// what follows its head
	const size_t body = total + ((pieces - 1) * server_test_renew_pieces_chunk (size))
		+ server_test_renew_pieces_chunk (last) + SERVER_TEST_RENEW_PIECES_END_SIZE;

	char *buffer = (char *) malloc (SERVER_TEST_RENEW_FAST_PIECE);
	test_check_ptr (buffer);

	char head[SERVER_TEST_RENEW_PIECES_HEAD + 1] = { 0 };
	size_t head_size = 0;
	char end[SERVER_TEST_RENEW_PIECES_END_SIZE] = { 0 };

	size_t taken = 0;
	size_t whole = 0;

	const double patience = SERVER_TEST_RENEW_PATIENCE * (double) test_time_scale ();

	bool looked = false;
	bool waited = false;

	bool ended = false;
	while (!ended && ((test_wait_now () - start) < patience)) {
		size_t left = pace;
		while (left && !ended) {
			const ssize_t bytes = recv (client, buffer, left, MSG_DONTWAIT);
			if (bytes > 0) {
				const size_t got = (size_t) bytes;

				// its first bytes, where its head ends
				if (head_size < SERVER_TEST_RENEW_PIECES_HEAD) {
					const size_t room = SERVER_TEST_RENEW_PIECES_HEAD - head_size;
					const size_t kept = (got < room) ? got : room;

					(void) memcpy (head + head_size, buffer, kept);
					head_size += kept;
				}

				// and its last ones
				if (got >= SERVER_TEST_RENEW_PIECES_END_SIZE) {
					(void) memcpy (end, buffer + got - SERVER_TEST_RENEW_PIECES_END_SIZE, SERVER_TEST_RENEW_PIECES_END_SIZE);
				}

				else {
					(void) memmove (end, end + got, SERVER_TEST_RENEW_PIECES_END_SIZE - got);
					(void) memcpy (end + SERVER_TEST_RENEW_PIECES_END_SIZE - got, buffer, got);
				}

				taken += (size_t) bytes;
				left -= (size_t) bytes;

				// all of it, once its head told where its body starts
				if (!whole) {
					const char *body_start = strstr (head, "\r\n\r\n");
					if (body_start) whole = (size_t) (body_start - head) + 4 + body;
				}

				if (whole && (taken >= whole)) ended = true;
			}

			else {
				if (!bytes || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) ended = true;
				left = 0;
			}
		}

		if (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST)) ended = true;

		if (
			!ended && !looked && (renew_pieces_waiting >= 0)
			&& ((test_wait_now () - start) > (longer + server_test_renew_timeout ()))
		) {
			char answer = 0;

			looked = true;
			waited = (recv (renew_pieces_waiting, &answer, 1, MSG_PEEK | MSG_DONTWAIT) < 0);
		}

		if (!ended) server_test_sleep ((1000000000L / SERVER_TEST_RENEW_READS) * (long) test_time_scale ());
	}

	free (buffer);

	test_check (whole > 0, "the head of the stream did not arrive");

	test_check_unsigned_eq (
		(unsigned int) taken, (unsigned int) whole, "the stream did not arrive with its exact bytes"
	);
	test_check (
		!memcmp (end, SERVER_TEST_RENEW_PIECES_END, SERVER_TEST_RENEW_PIECES_END_SIZE),
		"the stream did not end with its last chunk"
	);
	test_check ((test_wait_now () - start) > longer, message);

	if (renew_pieces_waiting >= 0) {
		test_check (looked, "the stream ended before the request that waits was looked at");
		test_check (waited, "the request that waits was answered while the stream went on: nothing waited");
	}

	test_check_unsigned_eq (test_wait_counter (&big_sent, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 0, NULL);

	(void) close (client);

}

static void server_test_renew_pieces_whole (const ServerTest *server, const double longer, const char *message) {

	const double start = test_wait_now ();

	server_test_renew_pieces_taken (
		server_test_renew_client (server, SERVER_TEST_RENEW_FAST_PIECE), start, longer, message
	);

}

// a client that takes each large piece for longer than its send timeout, two of them each one, has all the stream
static void server_test_renew_pieces_longer (void) {

	ServerTestOptions options = server_test_renew_options ();
	ServerTest *server = server_test_renew_start (&options);

	server_test_renew_pieces_whole (
		server, 2.0 * server_test_renew_timeout (),
		"the stream did not take more than two send timeouts: the test did not need its deadline to be renewed"
	);

	server_test_pressure_stop (server);

}

static void test_server_renew_pieces_large (void) {

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, server_test_renew_pieces_longer);

}

// and with small pieces, that it takes in less than a send timeout each one
static void test_server_renew_pieces_small (void) {

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_SMALL, server_test_renew_pieces_longer);

}

// all the time of a response passed, and no request waits for a thread: the stream goes on, and arrives whole
static void server_test_renew_pieces_alone (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_max = SERVER_TEST_RENEW_MAX;
	ServerTest *server = server_test_renew_start (&options);

	server_test_renew_pieces_whole (
		server, (double) test_milliseconds (SERVER_TEST_RENEW_MAX) / 1000.0,
		"the stream did not take more than all the time of a response: the test did not need it"
	);

	server_test_pressure_stop (server);

}

static void test_server_renew_pieces_alone (void) {

	renew_pieces_pace = SERVER_TEST_RENEW_PIECES_MAX_PACE;

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, server_test_renew_pieces_alone);

	renew_pieces_pace = 0;

}

// all the time of a response passed, the other threads of the pool are busy and a request waits for one: the stream
// is not given the send timeout of its piece again, and that request is answered
static void server_test_renew_pieces_needed (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_max = SERVER_TEST_RENEW_MAX;
	ServerTest *server = server_test_renew_start (&options);

	__atomic_store_n (&busy_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&busy_on, true, __ATOMIC_SEQ_CST);

	const int client = server_test_renew_client (server, SERVER_TEST_RENEW_FAST_PIECE);

	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	int busy[SERVER_TEST_PRESSURE_THREADS - 1];
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) {
		busy[idx] = server_test_connect (server->port);
		server_test_send (busy[idx], busy_request);
	}

	test_check_unsigned_eq (
		test_wait_counter (&busy_started, SERVER_TEST_PRESSURE_THREADS - 1, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS - 1, NULL
	);

	const int waiting = server_test_connect (server->port);
	server_test_send (waiting, ok_request);

	double failed = 0;
	const size_t taken = server_test_renew_take (client, SERVER_TEST_RENEW_PIECES_MAX_PACE, &failed);

	const double max = (double) test_milliseconds (SERVER_TEST_RENEW_MAX) / 1000.0;

	test_check (failed > 0, "the stream went on with a request that waits for its thread");
	test_check (taken < SERVER_TEST_BIG_RESPONSE_SIZE, NULL);
	test_check (failed >= max, "the stream ended before all the time of a response");
	test_check (failed < (max + (2.0 * server_test_renew_timeout ())), "the stream did not end at its next deadline");

	test_check (server_test_pressure_answered (waiting, TEST_WAIT_SECONDS), "the request that waited was not answered");

	__atomic_store_n (&busy_on, false, __ATOMIC_SEQ_CST);

	(void) close (client);
	(void) close (waiting);
	for (unsigned int idx = 0; idx < (SERVER_TEST_PRESSURE_THREADS - 1); idx++) (void) close (busy[idx]);

	server_test_pressure_stop (server);

}

static void test_server_renew_pieces_needed (void) {

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, server_test_renew_pieces_needed);

}

// the handlers that are busy, each one with its client: as many as the test says wait first for a thread
static void server_test_renew_pieces_busy (const ServerTest *server, int *busy, const unsigned int n_busy) {

	const unsigned int before = __atomic_load_n (&busy_started, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; idx < n_busy; idx++) {
		busy[idx] = server_test_connect (server->port);
		server_test_send (busy[idx], busy_request);
	}

	test_check_unsigned_eq (test_wait_counter (&busy_started, before + n_busy, TEST_WAIT_SECONDS), before + n_busy, NULL);

}

// the same with the stream that a thread of the application sends: ending it would give no thread to the request
// that waits, so it goes on, and arrives whole
static void server_test_renew_pieces_foreign (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_max = SERVER_TEST_RENEW_MAX;
	ServerTest *server = server_test_renew_start (&options);

	__atomic_store_n (&busy_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&busy_on, true, __ATOMIC_SEQ_CST);
	__atomic_store_n (&big_pieces_held, NULL, __ATOMIC_SEQ_CST);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_big_pieces_thread, NULL), 0, NULL);

	// all the threads of the pool but one are busy, and that one takes the request of the stream
	int busy[SERVER_TEST_PRESSURE_THREADS];
	server_test_renew_pieces_busy (server, busy, SERVER_TEST_PRESSURE_THREADS - 1);

	const double start = test_wait_now ();
	const int client = server_test_renew_client (server, SERVER_TEST_RENEW_FAST_PIECE);

	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	// with event loops its handler returned: one more takes its thread. And a request waits
	busy[SERVER_TEST_PRESSURE_THREADS - 1] = server_test_connect (server->port);
	server_test_send (busy[SERVER_TEST_PRESSURE_THREADS - 1], busy_request);

	const int waiting = server_test_connect (server->port);
	server_test_send (waiting, ok_request);

	// the request that waits is looked at while the stream goes on
	renew_pieces_waiting = waiting;

	server_test_renew_pieces_taken (
		client, start, (double) test_milliseconds (SERVER_TEST_RENEW_MAX) / 1000.0,
		"the stream did not take more than all the time of a response: the test did not need it"
	);

	renew_pieces_waiting = -1;

	__atomic_store_n (&busy_on, false, __ATOMIC_SEQ_CST);

	test_check (server_test_pressure_answered (waiting, TEST_WAIT_SECONDS), "the request that waited was not answered");

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	(void) close (waiting);
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (busy[idx]);

	server_test_pressure_stop (server);

}

static void test_server_renew_pieces_foreign (void) {

	renew_request_other = big_pieces_held_request;

	renew_pieces_pace = SERVER_TEST_RENEW_PIECES_MAX_PACE;

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, server_test_renew_pieces_foreign);

	renew_pieces_pace = 0;

	renew_request_other = NULL;

}

// the stream is of a route with a pool of its own, with event loops. The threads of the pool of the cerver are busy
// and a request waits for one of them: it is not one of the pool of the stream, that goes on and arrives whole
static void server_test_renew_pieces_pool_other (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_max = SERVER_TEST_RENEW_MAX;
	ServerTest *server = server_test_renew_start (&options);

	__atomic_store_n (&busy_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&busy_on, true, __ATOMIC_SEQ_CST);

	const double start = test_wait_now ();
	const int client = server_test_renew_client (server, SERVER_TEST_RENEW_FAST_PIECE);

	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	int busy[SERVER_TEST_PRESSURE_THREADS];
	server_test_renew_pieces_busy (server, busy, SERVER_TEST_PRESSURE_THREADS);

	const int waiting = server_test_connect (server->port);
	server_test_send (waiting, ok_request);

	// the request that waits is looked at while the stream goes on
	renew_pieces_waiting = waiting;

	server_test_renew_pieces_taken (
		client, start, (double) test_milliseconds (SERVER_TEST_RENEW_MAX) / 1000.0,
		"the stream did not take more than all the time of a response: the test did not need it"
	);

	renew_pieces_waiting = -1;

	__atomic_store_n (&busy_on, false, __ATOMIC_SEQ_CST);

	test_check (server_test_pressure_answered (waiting, TEST_WAIT_SECONDS), "the request that waited was not answered");

	(void) close (waiting);
	for (unsigned int idx = 0; idx < SERVER_TEST_PRESSURE_THREADS; idx++) (void) close (busy[idx]);

	server_test_pressure_stop (server);

}

// and with the handlers that are busy in its own pool, and a request that waits for a thread of it: the stream ends
static void server_test_renew_pieces_pool_own (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_max = SERVER_TEST_RENEW_MAX;
	ServerTest *server = server_test_renew_start (&options);

	__atomic_store_n (&busy_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&busy_on, true, __ATOMIC_SEQ_CST);

	const int client = server_test_renew_client (server, SERVER_TEST_RENEW_FAST_PIECE);

	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the other threads of its pool, and one more request for it, that waits
	int busy[SERVER_TEST_BIG_PIECES_THREADS];
	server_test_renew_pieces_busy (server, busy, SERVER_TEST_BIG_PIECES_THREADS - 1);

	busy[SERVER_TEST_BIG_PIECES_THREADS - 1] = server_test_connect (server->port);
	server_test_send (busy[SERVER_TEST_BIG_PIECES_THREADS - 1], busy_request);

	double failed = 0;
	const size_t taken = server_test_renew_take (client, SERVER_TEST_RENEW_PIECES_MAX_PACE, &failed);

	const double max = (double) test_milliseconds (SERVER_TEST_RENEW_MAX) / 1000.0;

	test_check (failed > 0, "the stream went on with a request that waits for a thread of its pool");
	test_check (taken < SERVER_TEST_BIG_RESPONSE_SIZE, NULL);
	test_check (failed >= max, "the stream ended before all the time of a response");
	test_check (failed < (max + (2.0 * server_test_renew_timeout ())), "the stream did not end at its next deadline");

	__atomic_store_n (&busy_on, false, __ATOMIC_SEQ_CST);

	(void) close (client);
	for (unsigned int idx = 0; idx < SERVER_TEST_BIG_PIECES_THREADS; idx++) (void) close (busy[idx]);

	server_test_pressure_stop (server);

}

// a pool of its own is of the event loops
static void server_test_renew_pieces_pool (const unsigned int pool, void (*test) (void)) {

	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) return;

	__atomic_store_n (&big_pieces_pool, pool, __ATOMIC_SEQ_CST);

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, test);

	__atomic_store_n (&big_pieces_pool, 0, __ATOMIC_SEQ_CST);

}

static void test_server_renew_pieces_pool_other (void) {

	renew_pieces_pace = SERVER_TEST_RENEW_PIECES_MAX_PACE;

	server_test_renew_pieces_pool (1, server_test_renew_pieces_pool_other);

	renew_pieces_pace = 0;

}

static void test_server_renew_pieces_pool_own (void) {

	server_test_renew_pieces_pool (2, server_test_renew_pieces_pool_own);

}

// the milliseconds that a handler takes between two pieces, more than a send timeout
#define SERVER_TEST_RENEW_PIECES_PAUSE			3000

// the handler of the stream takes more than a send timeout between two pieces: that time is not one of its client
static void server_test_renew_pieces_paused (void) {

	ServerTestOptions options = server_test_renew_options ();
	ServerTest *server = server_test_renew_start (&options);

	server_test_renew_pieces_whole (
		server, (double) test_milliseconds (SERVER_TEST_RENEW_PIECES_PAUSE) / 1000.0,
		"the handler did not take its time between two pieces"
	);

	server_test_pressure_stop (server);

}

static void test_server_renew_pieces_paused (void) {

	__atomic_store_n (&big_pieces_pause, test_milliseconds (SERVER_TEST_RENEW_PIECES_PAUSE), __ATOMIC_SEQ_CST);

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, server_test_renew_pieces_paused);

	__atomic_store_n (&big_pieces_pause, 0, __ATOMIC_SEQ_CST);

}

// the last chunk of a stream is its last piece: all the time of a response passed, and it is sent as the other ones.
// Its few bytes have a place in the socket, as it was measured, so they do not wait for their client: the end of a
// stream that waits for it has its tests in HTTP/2
static void server_test_renew_pieces_end (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_max = SERVER_TEST_RENEW_MAX;
	ServerTest *server = server_test_renew_start (&options);

	const double start = test_wait_now ();

	server_test_renew_pieces_taken (
		server_test_pressure_connect (server->port, "127.0.0.2", big_pieces_request, SERVER_TEST_PRESSURE_FAST_BUFFER),
		start, (double) test_milliseconds (SERVER_TEST_RENEW_MAX) / 1000.0,
		"the stream did not take more than all the time of a response: the test did not need it"
	);

	server_test_pressure_stop (server);

}

static void test_server_renew_pieces_end (void) {

	renew_pieces_pace = SERVER_TEST_RENEW_PIECES_MAX_PACE;

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_SMALL, server_test_renew_pieces_end);

	renew_pieces_pace = 0;

}

// the milliseconds that a handler takes between two pieces in the test of the count of each piece, ten send timeouts,
// and its least rate, a quarter of what its client takes: what the client took of the piece before, and the time
// of its handler, do not count for the next one
#define SERVER_TEST_RENEW_PIECES_LONG			20000
#define SERVER_TEST_RENEW_PIECES_LONG_RATE		((u64) 1 << 19)

static void server_test_renew_pieces_long (void) {

	ServerTestOptions options = server_test_renew_options ();
	// a quarter of what its client takes, also when the times of the test are scaled
	options.send_min_rate = SERVER_TEST_RENEW_PIECES_LONG_RATE / (u64) test_time_scale ();
	ServerTest *server = server_test_renew_start (&options);

	server_test_renew_pieces_whole (
		server, (double) test_milliseconds (SERVER_TEST_RENEW_PIECES_LONG) / 1000.0,
		"the handler did not take its time between two pieces"
	);

	server_test_pressure_stop (server);

}

static void test_server_renew_pieces_long (void) {

	__atomic_store_n (&big_pieces_pause, test_milliseconds (SERVER_TEST_RENEW_PIECES_LONG), __ATOMIC_SEQ_CST);

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, server_test_renew_pieces_long);

	__atomic_store_n (&big_pieces_pause, 0, __ATOMIC_SEQ_CST);

}

// the thread that stops a cerver while a piece is sent: it says the seconds that all its stop took
static void *server_test_renew_pieces_stop (void *stop_ptr) {

	ServerTestRenewStop *stop = (ServerTestRenewStop *) stop_ptr;

	const double start = test_wait_now ();

	server_test_stop (stop->server);

	stop->seconds = test_wait_now () - start;

	return NULL;

}

// a cerver stops in the middle of a large piece, that its client takes well: the piece is not given its send timeout
// again, so the stop does not wait for it for longer than with the renewal off
static void server_test_renew_pieces_stopping (const bool off) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_progress_off = off;
	ServerTest *server = server_test_renew_start (&options);

	const int client = server_test_renew_client (server, SERVER_TEST_RENEW_FAST_PIECE);

	test_check_unsigned_eq (test_wait_counter (&big_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	// in the middle of its first piece
	server_test_sleep ((long) (500000000.0 * server_test_renew_timeout ()));

	ServerTestRenewStop stop = { server, 0 };
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_renew_pieces_stop, &stop), 0, NULL);

	double failed = 0;
	const size_t taken = server_test_renew_take (client, SERVER_TEST_RENEW_FAST_PIECE, &failed);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	(void) printf (
		"STOPPING %s, renewal %s: the cerver stopped in %.2f s; its client took %zu bytes\n",
		cerver_handler_type_to_string (server_test_handler_type), off ? "off" : "on", stop.seconds, taken
	);
	(void) fflush (stdout);

	test_check (taken < SERVER_TEST_BIG_RESPONSE_SIZE, "the stop waited for all the stream");
	test_check (
		stop.seconds < (1.5 * server_test_renew_timeout ()),
		"the stop of the cerver waited for a piece that was given its send timeout again"
	);

	(void) close (client);

	free (big_response);
	big_response = NULL;

}

static void server_test_renew_pieces_stopping_on (void) { server_test_renew_pieces_stopping (false); }

static void server_test_renew_pieces_stopping_off (void) { server_test_renew_pieces_stopping (true); }

static void test_server_renew_pieces_stopping (void) {

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, server_test_renew_pieces_stopping_on);

}

static void test_server_renew_pieces_stopping_off (void) {

	server_test_renew_pieces (SERVER_TEST_RENEW_PIECES_LARGE, server_test_renew_pieces_stopping_off);

}

// PIECES_ONE chooses one of them: each one stops its binary when it fails
static void server_tests_renew_pieces (void) {

	const char *one = getenv ("PIECES_ONE");

	if (!one || !strcmp (one, "large")) test_run (test_server_renew_pieces_large);
	if (!one || !strcmp (one, "small")) test_run (test_server_renew_pieces_small);
	if (!one || !strcmp (one, "off")) test_run (test_server_renew_pieces_off);
	if (!one || !strcmp (one, "default")) test_run (test_server_renew_pieces_default);
	if (!one || !strcmp (one, "no-reader")) test_run (test_server_renew_pieces_no_reader);
	if (!one || !strcmp (one, "slow")) test_run (test_server_renew_pieces_slow);
	if (!one || !strcmp (one, "alone")) test_run (test_server_renew_pieces_alone);
	if (!one || !strcmp (one, "needed")) test_run (test_server_renew_pieces_needed);
	if (!one || !strcmp (one, "paused")) test_run (test_server_renew_pieces_paused);
	if (!one || !strcmp (one, "foreign")) test_run (test_server_renew_pieces_foreign);
	if (!one || !strcmp (one, "pool-other")) test_run (test_server_renew_pieces_pool_other);
	if (!one || !strcmp (one, "pool-own")) test_run (test_server_renew_pieces_pool_own);
	if (!one || !strcmp (one, "end")) test_run (test_server_renew_pieces_end);
	if (!one || !strcmp (one, "long")) test_run (test_server_renew_pieces_long);
	if (!one || !strcmp (one, "stopping")) test_run (test_server_renew_pieces_stopping);
	if (!one || !strcmp (one, "stopping-off")) test_run (test_server_renew_pieces_stopping_off);

}


static void test_server_renew_max (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.send_max = SERVER_TEST_RENEW_MAX;
	ServerTest *server = server_test_renew_start (&options);

	size_t taken = 0;
	const double seconds = server_test_renew_ends (server, SERVER_TEST_RENEW_FAST_PIECE, &taken);

	const double max = (double) test_milliseconds (SERVER_TEST_RENEW_MAX) / 1000.0;

	test_check (taken < SERVER_TEST_BIG_RESPONSE_SIZE, "a response took more than all its time");
	test_check (
		seconds >= (2.0 * server_test_renew_timeout ()),
		"the deadline of the response was not renewed before all its time"
	);
	test_check (seconds < (max + (0.8 * server_test_renew_timeout ())), "the response did not end with all its time");
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 1, NULL);

	server_test_pressure_stop (server);

}

// a send timeout that its user chose is all the time of the sends of a response: the one of the HTTP cerver, and the
// one of the cerver, in seconds
#define SERVER_TEST_RENEW_CHOSEN_SECONDS		2

static void server_test_renew_chosen (const bool http) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = SERVER_TEST_PRESSURE_THREADS;
	options.queue_size = SERVER_TEST_PRESSURE_QUEUE;
	options.send_min_rate = SERVER_TEST_RENEW_MIN_RATE;
	options.send_relief = true;
	// only the one of the two that is tested was chosen: any of them alone ends the renewal
	if (http) {
		options.response_send_timeout = SERVER_TEST_RENEW_CHOSEN_SECONDS * 1000;
		options.send_timeout_unchosen = true;
	}

	else {
		options.send_timeout = SERVER_TEST_RENEW_CHOSEN_SECONDS;
	}

	ServerTest *server = server_test_renew_start (&options);

	const HttpCerver *http_cerver = (const HttpCerver *) server->cerver->cerver_data;
	test_check_bool_eq (http_cerver->send_timeout_set, http, NULL);
	test_check_bool_eq (server->cerver->send_timeout_set, !http, NULL);

	size_t taken = 0;
	const double seconds = server_test_renew_ends (server, SERVER_TEST_RENEW_FAST_PIECE, &taken);

	test_check (taken < SERVER_TEST_BIG_RESPONSE_SIZE, "a send timeout that was chosen was renewed");
	test_check (
		seconds < (2.0 * (double) SERVER_TEST_RENEW_CHOSEN_SECONDS), "a send timeout that was chosen was renewed"
	);
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 1, NULL);

	server_test_pressure_stop (server);

}

static void test_server_renew_chosen_http (void) { server_test_renew_chosen (true); }

static void test_server_renew_chosen_cerver (void) { server_test_renew_chosen (false); }

// two responses, one after the other, in the same connection: the second one starts from nothing. Each one takes
// four send timeouts and all the time of a response is six of them: the second one is sent whole because its time
// started with it, and not with the first one
#define SERVER_TEST_RENEW_AGAIN_MAX				12000

static void test_server_renew_again (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.keep_alive = true;
	options.send_max = SERVER_TEST_RENEW_AGAIN_MAX;
	ServerTest *server = server_test_renew_start (&options);

	const int client = server_test_renew_client (server, SERVER_TEST_RENEW_FAST_PIECE);

	for (unsigned int idx = 1; idx <= 2; idx++) {
		if (idx > 1) server_test_send (client, big_request);

		double failed = 0;
		const size_t taken = server_test_renew_take (client, SERVER_TEST_RENEW_FAST_PIECE, &failed);
		test_check (taken >= SERVER_TEST_BIG_RESPONSE_SIZE, "a response of a kept connection was not sent whole");
		test_check_unsigned_eq (test_wait_counter (&big_sent, idx, TEST_WAIT_SECONDS), idx, NULL);

		// what is left of it: the bytes of its head
		char rest[SERVER_TEST_RESPONSE_SIZE];
		server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);
		while (recv (client, rest, SERVER_TEST_RESPONSE_SIZE, MSG_DONTWAIT) > 0);
	}

	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 0, NULL);

	(void) close (client);

	server_test_pressure_stop (server);

}

// the renewal and the relief of the pools together: every thread of the pool sends to a client, three that take their
// responses and one whose kernel had room for a part of it, that reads 256 KiB once, toward the middle of its first
// send timeout, and never again. Its send timeout passes and it is renewed, because of what its kernel confirmed
// after that; then a request arrives and waits for a thread, and the relief ends
// the response of the one that does not read, long before its second send timeout: it is reset, and not closed, and
// the other three have their responses whole
#define SERVER_TEST_RENEW_RELIEF_TIMEOUT		6000
// 1 MiB per second: the big response in sixteen seconds
#define SERVER_TEST_RENEW_RELIEF_PIECE			((size_t) 52429)
#define SERVER_TEST_RENEW_RELIEF_READERS		(SERVER_TEST_PRESSURE_THREADS - 1)
// a least rate that what the kernel of a client confirms by itself reaches in a send timeout: 96 KiB
#define SERVER_TEST_RENEW_RELIEF_MIN_RATE		((u64) 1 << 14)

typedef struct ServerTestRenewReader {

	int fd;
	size_t taken;
	double failed;

} ServerTestRenewReader;

static void *server_test_renew_reader (void *reader_ptr) {

	ServerTestRenewReader *reader = (ServerTestRenewReader *) reader_ptr;

	reader->taken = server_test_renew_take_whole (reader->fd, SERVER_TEST_RENEW_RELIEF_PIECE);

	return NULL;

}

// what the kernel of a client received of its connection, that is what the kernel of its cerver has confirmed
static u64 server_test_renew_received (const int fd) {

	struct tcp_info info;
	socklen_t size = sizeof (struct tcp_info);
	(void) memset (&info, 0, sizeof (struct tcp_info));
	(void) getsockopt (fd, IPPROTO_TCP, TCP_INFO, &info, &size);

	return (u64) info.tcpi_bytes_received;

}

static void test_server_renew_relief (void) {

	ServerTestOptions options = server_test_renew_options ();
	options.renewed_send_timeout = SERVER_TEST_RENEW_RELIEF_TIMEOUT;
	// its send timeout is longer with the scale of the run, and what the kernel of a client confirms is not more
	options.send_min_rate = SERVER_TEST_RENEW_RELIEF_MIN_RATE / test_time_scale ();
	ServerTest *server = server_test_renew_start (&options);

	const double timeout = (double) test_milliseconds (SERVER_TEST_RENEW_RELIEF_TIMEOUT) / 1000.0;

	static const char *addresses[SERVER_TEST_PRESSURE_THREADS] = { "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5" };

	ServerTestRenewReader readers[SERVER_TEST_RENEW_RELIEF_READERS];
	pthread_t threads[SERVER_TEST_RENEW_RELIEF_READERS];
	for (unsigned int idx = 0; idx < SERVER_TEST_RENEW_RELIEF_READERS; idx++) {
		readers[idx].fd = server_test_pressure_connect (
			server->port, addresses[idx], big_request, SERVER_TEST_PRESSURE_FAST_BUFFER
		);
		readers[idx].taken = 0;
		readers[idx].failed = 0;

		test_check_int_eq (pthread_create (&threads[idx], NULL, server_test_renew_reader, &readers[idx]), 0, NULL);
	}

	// the one that does not take its response: its kernel confirms more than the least rate asks for in a send timeout
	const double start = test_wait_now ();
	const int lazy = server_test_pressure_connect (
		server->port, addresses[SERVER_TEST_RENEW_RELIEF_READERS], big_request, SERVER_TEST_PRESSURE_FAST_BUFFER
	);

	test_check_unsigned_eq (
		test_wait_counter (&big_started, SERVER_TEST_PRESSURE_THREADS, TEST_WAIT_SECONDS),
		SERVER_TEST_PRESSURE_THREADS, NULL
	);

	// it reads 256 KiB once, when the count of its response already started: its kernel confirms about as much after
	// that, twice what the least rate asks for, however full its buffer was when the count started
	while ((test_wait_now () - start) < (0.5 * timeout)) server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);

	const u64 before = server_test_renew_received (lazy);

	static char drained[1 << 16];
	size_t once = 0;
	while ((once < SERVER_TEST_PRESSURE_FAST_BUFFER) && ((test_wait_now () - start) < (0.8 * timeout))) {
		const size_t left = SERVER_TEST_PRESSURE_FAST_BUFFER - once;
		const ssize_t bytes = recv (lazy, drained, (left < sizeof (drained)) ? left : sizeof (drained), MSG_DONTWAIT);
		if (bytes > 0) once += (size_t) bytes;
		else server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);
	}

	test_check_unsigned_eq (
		(unsigned int) once, SERVER_TEST_PRESSURE_FAST_BUFFER,
		"the client did not have a buffer of its response to read"
	);

	// after its send timeout: its response goes on, and nothing ended without a request that waits
	while ((test_wait_now () - start) < (1.1 * timeout)) server_test_sleep (SERVER_TEST_PRESSURE_READ_PAUSE);

	// what its kernel received since it read: without it, the deadline could not be renewed
	test_check (
		(server_test_renew_received (lazy) - before)
			>= (SERVER_TEST_RENEW_RELIEF_MIN_RATE * (SERVER_TEST_RENEW_RELIEF_TIMEOUT / 1000)),
		"the kernel of the client did not confirm what the least rate asks for in a send timeout"
	);

	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 0, "the send deadline was not renewed");
	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a response ended without pressure");

	// a request that waits for a thread is answered before the second send timeout of the one that does not read
	test_check (
		server_test_pressure_request (server) < (0.6 * timeout),
		"a request waited for the send timeout of a client that does not read and was renewed"
	);

	test_check_unsigned_eq (server_test_pressure_cuts (server), 1, NULL);
	test_check_int_eq (
		server_test_pressure_end (lazy), ECONNRESET, "the connection of the response that ended was not reset"
	);

	for (unsigned int idx = 0; idx < SERVER_TEST_RENEW_RELIEF_READERS; idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
		test_check (
			readers[idx].taken >= SERVER_TEST_BIG_RESPONSE_SIZE,
			"a client that took its response was cut with the one that did not read"
		);

		(void) close (readers[idx].fd);
	}

	(void) close (lazy);

	server_test_pressure_stop (server);

}

// without waiting: the defaults, and a 0 that sets them again
static void test_server_renew_defaults (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	Cerver *cerver = server->cerver;
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_check_unsigned_eq (CERVER_DEFAULT_SEND_TIMEOUT, 32, NULL);
	test_check_true (http_cerver_get_send_progress (http_cerver));
	test_check_unsigned_eq (http_cerver_get_send_max_milliseconds (http_cerver), 600000, NULL);
	test_check_false (http_cerver->send_timeout_set);

	http_cerver_set_send_timeout_milliseconds (http_cerver, 32000);
	test_check_true (http_cerver->send_timeout_set);
	http_cerver_set_send_timeout_milliseconds (http_cerver, 0);
	test_check_false (http_cerver->send_timeout_set);

	cerver_set_send_timeout (cerver, 32);
	test_check_true (cerver->send_timeout_set);
	cerver_set_send_timeout (cerver, 0);
	test_check_false (cerver->send_timeout_set);

	http_cerver_set_send_max_milliseconds (http_cerver, 1000);
	test_check_unsigned_eq (http_cerver_get_send_max_milliseconds (http_cerver), 1000, NULL);
	http_cerver_set_send_max_milliseconds (http_cerver, 0);
	test_check_unsigned_eq (http_cerver_get_send_max_milliseconds (http_cerver), 600000, NULL);

	http_cerver_set_send_progress (http_cerver, false);
	test_check_false (http_cerver_get_send_progress (http_cerver));
	http_cerver_set_send_progress (http_cerver, true);
	test_check_true (http_cerver_get_send_progress (http_cerver));

	test_check_false (http_cerver_get_send_progress (NULL));
	test_check_unsigned_eq (http_cerver_get_send_max_milliseconds (NULL), 0, NULL);

	server_test_stop (server);

}

// with the values of the default, that take their real time: they only run with PROGRESS_ONLY
// 16 MiB at 300 KiB per second take 55 seconds, more than the 32 of the send timeout
#define SERVER_TEST_PROGRESS_PIECE				((size_t) 15360)
#define SERVER_TEST_PROGRESS_LARGE_BUFFER		(1 << 22)
// what the kernel says of a buffer with which a client that does not read confirms the 256 KiB of the least rate:
// it tells twice what it gives, and the 212992 bytes of the usual net.core.rmem_max are enough, as measured
#define SERVER_TEST_PROGRESS_ENOUGH_BUFFER		400000
#define SERVER_TEST_PROGRESS_ALARM				200

static ServerTest *server_test_progress_start (void) {

	// the send timeout of the cerver is the default one, but server_test_cerver_create () set it
	ServerTestOptions options = server_test_options_default ();
	options.threads = SERVER_TEST_PRESSURE_THREADS;
	options.queue_size = SERVER_TEST_PRESSURE_QUEUE;
	options.send_timeout_unchosen = true;
	options.send_relief = true;

	return server_test_renew_start (&options);

}

static void test_server_progress_whole (void) {

	ServerTest *server = server_test_progress_start ();

	const double start = test_wait_now ();

	const int client = server_test_pressure_connect (
		server->port, "127.0.0.2", big_request, SERVER_TEST_PRESSURE_FAST_BUFFER
	);

	double failed = 0;
	const size_t taken = server_test_renew_take (client, SERVER_TEST_PROGRESS_PIECE, &failed);

	test_check (taken >= SERVER_TEST_BIG_RESPONSE_SIZE, "a client that took its response was not sent all of it");
	test_check ((test_wait_now () - start) > 40.0, "the response did not take more than the send timeout");
	test_check_unsigned_eq (__atomic_load_n (&big_failed, __ATOMIC_SEQ_CST), 0, NULL);

	(void) close (client);

	server_test_pressure_stop (server);

}

// a client that does not read ends after the send timeout, and one whose kernel had room for much of the response
// after two of them: what its kernel confirmed counts as taken the first time
static void server_test_progress_no_reader (const int buffer, const double least, const double most) {

	ServerTest *server = server_test_progress_start ();

	const int client = server_test_pressure_connect (server->port, "127.0.0.2", big_request, buffer);

	// the kernel gives a buffer of net.core.rmem_max at the most: in one where the large one does not fit, the client
	// does not confirm enough to be given the send timeout again, and its response ends after the first one
	int given = 0;
	socklen_t size = sizeof (int);
	(void) getsockopt (client, SOL_SOCKET, SO_RCVBUF, &given, &size);
	if ((buffer > SERVER_TEST_RENEW_BUFFER) && (given < SERVER_TEST_PROGRESS_ENOUGH_BUFFER)) {
		(void) printf (
			"\t\tSkipped: the kernel gave a receive buffer of %d bytes, and the test needs %d (net.core.rmem_max)\n",
			given, SERVER_TEST_PROGRESS_ENOUGH_BUFFER
		);

		(void) close (client);
		server_test_pressure_stop (server);

		return;
	}

	double failed = 0;
	(void) server_test_renew_take (client, 0, &failed);

	test_check (failed >= least, "the response of a client that does not read ended too soon");
	test_check (failed < most, "the response of a client that does not read was kept for too long");

	(void) close (client);

	server_test_pressure_stop (server);

}

static void test_server_progress_no_reader (void) {

	server_test_progress_no_reader (SERVER_TEST_RENEW_BUFFER, 30.0, 40.0);

}

static void test_server_progress_large_buffer (void) {

	server_test_progress_no_reader (SERVER_TEST_PROGRESS_LARGE_BUFFER, 60.0, 72.0);

}

#pragma endregion

#pragma region responses

static size_t server_test_unanswered_count (const ServerTest *server) {

	const HttpCerver *http_cerver = (const HttpCerver *) server->cerver->cerver_data;

	return CERVER_STATS_GET (http_cerver->n_unanswered_requests);

}

// a handler that returns without a response is answered with 500 and counted,
// before, the connection was closed without any response (a proxy answered 502)
static void test_server_unanswered (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	int fd = server_test_connect (server->port);
	server_test_send (fd, unanswered_request);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	test_check (server_test_starts_with (response, status_server_error), "the unanswered request is not a 500");
	test_check_ptr (strstr (response, HTTP_RESPONSE_CONNECTION_CLOSE_HEADER));
	test_check_unsigned_eq (server_test_unanswered_count (server), 1, NULL);

	// a handler that responds is not counted
	server_test_request (server->port, ok_request, status_ok);
	test_check_unsigned_eq (server_test_unanswered_count (server), 1, NULL);

	String *metrics = http_cerver_metrics_generate ((const HttpCerver *) server->cerver->cerver_data);
	test_check_ptr (metrics);
	test_check_ptr (strstr (metrics->str, unanswered_metric));
	str_delete (metrics);

	server_test_stop (server);

}

static void server_test_wait_count (const unsigned int *count, const unsigned int expected) {

	const double deadline = server_test_now () + SERVER_TEST_JOIN_TIMEOUT;
	while ((__atomic_load_n (count, __ATOMIC_SEQ_CST) < expected) && (server_test_now () < deadline)) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	test_check (__atomic_load_n (count, __ATOMIC_SEQ_CST) >= expected, "the handler did not end in time");

}

// a response to a client that already left is still an answer,
// the request is not answered again with 500
static void test_server_unanswered_gone (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	const unsigned int answered = __atomic_load_n (&gone_answered, __ATOMIC_SEQ_CST);

	int fd = server_test_connect (server->port);
	server_test_send (fd, gone_request);
	server_test_gate_wait_for (1);

	// a close with a zero linger sends a RST
	const struct linger reset = { 1, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (struct linger));
	(void) close (fd);

	server_test_gate_open ();
	server_test_wait_count (&gone_answered, answered + 1);

	server_test_request (server->port, ok_request, status_ok);
	test_check_unsigned_eq (server_test_unanswered_count (server), 0, NULL);

	server_test_stop (server);

}

// a client with a small receive window, so the cerver finds its socket buffer full
static int server_test_connect_small (const u16 port) {

	int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, "socket () failed");

	const int size = SERVER_TEST_SMALL_RECEIVE_BUFFER;
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	(void) inet_pton (AF_INET, SERVER_TEST_ADDRESS, &address.sin_addr);

	test_check_int_eq (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);

	(void) sock_set_timeout (fd, SERVER_TEST_RECEIVE_TIMEOUT);

	return fd;

}

// a file with the bytes of the large response, the extension makes it a video
static void server_test_file_create (void) {

	(void) strncpy (server_test_file, SERVER_TEST_FILE_TEMPLATE, SERVER_TEST_FILENAME_SIZE - 1);

	const int fd = mkstemps (server_test_file, SERVER_TEST_FILE_SUFFIX_LENGTH);
	test_check (fd > -1, "mkstemps () failed");

	char *contents = (char *) malloc (SERVER_TEST_FILE_SIZE);
	test_check_ptr (contents);
	for (size_t idx = 0; idx < SERVER_TEST_FILE_SIZE; idx++) {
		contents[idx] = server_test_large_byte (idx);
	}

	size_t written = 0;
	while (written < SERVER_TEST_FILE_SIZE) {
		const ssize_t result = write (fd, contents + written, SERVER_TEST_FILE_SIZE - written);
		test_check (result > 0, "failed to write the test file");
		written += (size_t) result;
	}

	(void) close (fd);

	free (contents);

}

// reads the whole response, every byte of its body arrives once and in order
static void server_test_expect_body (
	const int fd, const char *status, const size_t body_size
) {

	const size_t size = body_size + SERVER_TEST_RESPONSE_SIZE;
	char *response = (char *) malloc (size);
	test_check_ptr (response);

	const size_t total = server_test_read_large (fd, response, size);

	test_check (server_test_starts_with (response, status), "unexpected status of the response");

	const char *end = strstr (response, headers_end);
	test_check_ptr (end);

	const char *body = end + strlen (headers_end);
	const size_t body_len = total - (size_t) (body - response);
	test_check_unsigned_eq (body_len, body_size, NULL);

	bool intact = true;
	for (size_t idx = 0; intact && (idx < body_len); idx++) {
		intact = (body[idx] == server_test_large_byte (idx));
	}

	test_check (intact, "the response arrived with wrong bytes");

	free (response);

}

// the client starts reading late, then the whole body arrives
static void server_test_nonblocking_response (
	const u16 port, const char *request,
	const char *status, const size_t body_size
) {

	const unsigned int done = __atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST);

	int fd = server_test_connect_small (port);
	server_test_send (fd, request);
	server_test_sleep (SERVER_TEST_READER_DELAY);
	server_test_expect_body (fd, status, body_size);
	(void) close (fd);

	server_test_wait_count (&nonblocking_done, done + 1);
	test_check_unsigned_eq (__atomic_load_n (&nonblocking_failed, __ATOMIC_SEQ_CST), 0, NULL);

}

// the 416 has no body and says the size of the video in its Content-Range
static void server_test_video_unsatisfiable (const u16 port) {

	const unsigned int done = __atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST);

	char content_range[SERVER_TEST_RESPONSE_SIZE] = { 0 };
	(void) snprintf (content_range, SERVER_TEST_RESPONSE_SIZE, "Content-Range: bytes */%d\r\n", SERVER_TEST_FILE_SIZE);

	int fd = server_test_connect_small (port);
	server_test_send (fd, video_unsatisfiable_request);

	char response[SERVER_TEST_RESPONSE_SIZE] = { 0 };
	(void) server_test_read_large (fd, response, SERVER_TEST_RESPONSE_SIZE - 1);
	(void) close (fd);

	test_check (server_test_starts_with (response, status_range_not_satisfiable), "a range after the video did not get 416");
	test_check (strstr (response, content_range) != NULL, "the 416 does not have the size of the video");

	server_test_wait_count (&nonblocking_done, done + 1);

}

// RFC 9110: 200 without a valid range, the last byte of a range included, 416 after the video
// (every video got a 206, a range sent one byte less and nothing got a 416)
static void server_test_video_ranges (const u16 port) {

	server_test_nonblocking_response (port, video_whole_request, status_ok, SERVER_TEST_FILE_SIZE);

	server_test_nonblocking_response (port, video_range_request, status_partial_content, SERVER_TEST_RANGE_SIZE);

	server_test_nonblocking_response (port, video_invalid_range_request, status_ok, SERVER_TEST_FILE_SIZE);

	server_test_video_unsatisfiable (port);

}

#define SERVER_TEST_VIDEO_CHUNK_SIZE		(1 << 12)

// the piece of a video of a range without an end was always HTTP_RESPONSE_VIDEO_CHUNK_SIZE (#376),
// now it is the one of the cerver, and 0 restores the default
static void server_test_video_chunk_size (ServerTest *server) {

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;

	http_cerver_set_video_chunk_size (http_cerver, SERVER_TEST_VIDEO_CHUNK_SIZE);
	server_test_nonblocking_response (
		server->port, nonblocking_video_request, status_partial_content, SERVER_TEST_VIDEO_CHUNK_SIZE
	);

	http_cerver_set_video_chunk_size (http_cerver, 0);
	server_test_nonblocking_response (
		server->port, nonblocking_video_request, status_partial_content, HTTP_RESPONSE_VIDEO_CHUNK_SIZE
	);

}

// a full non blocking socket buffer waits until the client reads,
// before, send () and sendfile () gave up after a few retries and the response arrived truncated
static void test_server_nonblocking (void) {

	server_test_file_create ();

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	server_test_nonblocking_response (
		server->port, nonblocking_large_request, status_ok, SERVER_TEST_LARGE_RESPONSE_SIZE
	);

	server_test_nonblocking_response (
		server->port, nonblocking_file_request, status_ok, SERVER_TEST_FILE_SIZE
	);

	server_test_nonblocking_response (
		server->port, nonblocking_video_request, status_partial_content, HTTP_RESPONSE_VIDEO_CHUNK_SIZE
	);

	// the range of the last bytes of the file, it was ignored
	server_test_nonblocking_response (
		server->port, nonblocking_suffix_request, status_partial_content, SERVER_TEST_SUFFIX_SIZE
	);

	server_test_video_ranges (server->port);

	server_test_video_chunk_size (server);

	server_test_stop (server);

	(void) unlink (server_test_file);

}

// a non blocking socket that never drains fails when the cerver's send timeout ends,
// before, it failed right away after a few retries
static void test_server_nonblocking_timeout (void) {

	ServerTestOptions options = server_test_options_default ();
	options.send_timeout = SERVER_TEST_SEND_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	const unsigned int done = __atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST);

	int fd = server_test_connect_small (server->port);
	server_test_send (fd, nonblocking_big_request);

	server_test_wait_count (&nonblocking_done, done + 1);
	(void) close (fd);

	test_check_unsigned_eq (__atomic_load_n (&nonblocking_failed, __ATOMIC_SEQ_CST), 1, NULL);

	const unsigned long milliseconds = __atomic_load_n (&nonblocking_milliseconds, __ATOMIC_SEQ_CST);
	test_check (
		milliseconds >= ((SERVER_TEST_SEND_TIMEOUT * SERVER_TEST_MILLISECONDS_PER_SECOND) - SERVER_TEST_SEND_TIMEOUT_MARGIN),
		"the non blocking response did not wait for its send timeout"
	);

	// the only thread is free again
	server_test_request (server->port, ok_request, status_ok);

	server_test_stop (server);

	free (big_response);
	big_response = NULL;

}

// without chunks the end of the connection is the end of the body: the one of a stream whose client did not read
// in time is a reset, also when its handler aborts it later
static void test_server_stream_failed (void) {

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	ServerTestOptions options = server_test_options_default ();
	options.response_send_timeout = SERVER_TEST_RESPONSE_SEND_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	static const char *requests[] = {
		"GET /stream/failed HTTP/1.0\r\n\r\n", "GET /stream/aborted HTTP/1.0\r\n\r\n"
	};

	for (size_t idx = 0; idx < (sizeof (requests) / sizeof (requests[0])); idx++) {
		const unsigned int done = __atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST);

		__atomic_store_n (&stream_read, 0, __ATOMIC_SEQ_CST);

		const int fd = server_test_connect_small (server->port);
		server_test_send (fd, requests[idx]);
		server_test_wait_count (&nonblocking_done, done + 1);

		char buffer[SERVER_TEST_RESPONSE_SIZE];
		ssize_t received = 0;
		while ((received = recv (fd, buffer, sizeof (buffer), 0)) > 0);

		test_check_int_eq ((int) received, -1, requests[idx]);
		test_check_int_eq (errno, ECONNRESET, requests[idx]);

		(void) close (fd);

		__atomic_store_n (&stream_read, 1, __ATOMIC_SEQ_CST);

		// the only thread is free again
		server_test_request (server->port, ok_request, status_ok);
	}

	server_test_stop (server);

	free (big_response);
	big_response = NULL;

}

// sends the request with a client that never reads,
// and checks that its response failed within the deadline of the response
static void server_test_response_deadline (const u16 port, const char *request) {

	const unsigned int done = __atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST);

	int fd = server_test_connect_small (port);
	server_test_send (fd, request);

	server_test_wait_count (&nonblocking_done, done + 1);
	(void) close (fd);

	test_check_unsigned_eq (__atomic_load_n (&nonblocking_failed, __ATOMIC_SEQ_CST), 1, NULL);

	const unsigned long milliseconds = __atomic_load_n (&nonblocking_milliseconds, __ATOMIC_SEQ_CST);
	test_check (
		milliseconds >= (SERVER_TEST_RESPONSE_SEND_TIMEOUT - SERVER_TEST_SEND_TIMEOUT_MARGIN),
		"the response did not wait for its deadline"
	);

	test_check (
		milliseconds <= (SERVER_TEST_RESPONSE_SEND_TIMEOUT + SERVER_TEST_RESPONSE_SEND_TOLERANCE),
		"the response waited longer than its deadline"
	);

}

// all the sends of a response end with the send timeout of the HTTP cerver (milliseconds),
// also in the blocking socket of the connection, whose SO_SNDTIMEO (the cerver's send timeout) is longer
static void test_server_response_send_timeout (void) {

	server_test_file_create ();

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	ServerTestOptions options = server_test_options_default ();
	options.send_timeout = SERVER_TEST_LONG_SEND_TIMEOUT;
	options.response_send_timeout = SERVER_TEST_RESPONSE_SEND_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	server_test_response_deadline (server->port, deadline_big_request);
	server_test_response_deadline (server->port, deadline_video_request);

	// the only thread is free again
	server_test_request (server->port, ok_request, status_ok);

	server_test_stop (server);

	free (big_response);
	big_response = NULL;

	(void) unlink (server_test_file);

}

#pragma endregion

#pragma region overload

static void server_test_check_unavailable (const char *response) {

	test_check (server_test_starts_with (response, status_service_unavailable), "the response is not a 503");
	test_check_ptr (strstr (response, retry_after_header));

	// the Content-Length header matches the body
	const char *length_header = strstr (response, content_length_header);
	const char *body = strstr (response, headers_end);
	test_check_ptr (length_header);
	test_check_ptr (body);

	const size_t length = (size_t) strtoul (length_header + strlen (content_length_header), NULL, 10);
	test_check (strlen (body + strlen (headers_end)) == length, "the 503 Content-Length is wrong");

}

// the probe connection of server_test_start () must be done,
// otherwise it can take the only queue slot
static void server_test_wait_idle (Cerver *cerver) {

	test_wait_until (!thpool_get_queued (cerver->thpool) && !thpool_get_num_threads_working (cerver->thpool));

}

// fills the only thread and the only queue slot
static void server_test_fill (Cerver *cerver, const u16 port, int *working, int *queued) {

	server_test_wait_idle (cerver);

	*working = server_test_connect (port);
	server_test_send (*working, block_request);
	server_test_gate_wait_for (1);

	*queued = server_test_connect (port);
	server_test_send (*queued, block_request);

}

static void test_server_overload_reject (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.overload_policy = CERVER_OVERLOAD_POLICY_REJECT;
	ServerTest *server = server_test_start (&options);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);

	// waits until the second connection is queued
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	int rejected = server_test_connect (server->port);
	server_test_send (rejected, ok_request);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (rejected, response);
	server_test_check_unavailable (response);
	(void) close (rejected);

	test_check (__atomic_load_n (&server->cerver->stats->total_rejected_connections, __ATOMIC_SEQ_CST) == 1, NULL);

	// the connections that were accepted are still handled
	server_test_gate_open ();
	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);
	(void) close (working);
	(void) close (queued);

	server_test_stop (server);

}

// the new connection waits in the listen backlog until there is space
static void test_server_overload_wait (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);

	int waiting = server_test_connect (server->port);
	server_test_send (waiting, ok_request);

	test_check_false (server_test_has_response (waiting));
	test_check_unsigned_eq (thpool_get_num_threads_alive (server->cerver->thpool), 1, NULL);

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);
	server_test_expect (waiting, status_ok);
	(void) close (working);
	(void) close (queued);
	(void) close (waiting);

	test_check (__atomic_load_n (&server->cerver->stats->total_rejected_connections, __ATOMIC_SEQ_CST) == 0, NULL);

	server_test_stop (server);

}

#pragma endregion

#pragma region drain

typedef struct ServerTestTeardown {

	ServerTest *server;
	bool done;

} ServerTestTeardown;

static void *server_test_teardown_thread (void *teardown_ptr) {

	ServerTestTeardown *teardown = (ServerTestTeardown *) teardown_ptr;

	server_test_stop (teardown->server);
	__atomic_store_n (&teardown->done, true, __ATOMIC_SEQ_CST);

	return NULL;

}

static void server_test_check_refused (const u16 port) {

	int fd = server_test_connect_once (port);
	test_check (fd < 0, "the cerver still accepts connections");

}

// the connections in progress and the queued ones are completed
static void test_server_drain_run (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);
	const u16 port = server->port;

	int working = -1, queued = -1;
	server_test_fill (server->cerver, port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	ServerTestTeardown teardown = { server, false };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, server_test_teardown_thread, &teardown), 0, NULL);

	// the teardown waits for the connections
	server_test_sleep (SERVER_TEST_SLOW_SLEEP);
	test_check_false (__atomic_load_n (&teardown.done, __ATOMIC_SEQ_CST));
	server_test_check_refused (port);

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);

	(void) pthread_join (thread_id, NULL);
	test_check_true (__atomic_load_n (&teardown.done, __ATOMIC_SEQ_CST));

	(void) close (working);
	(void) close (queued);

}

// the queued connections are answered with 503 right away
static void test_server_drain_reject (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.drain_policy = CERVER_DRAIN_POLICY_REJECT;
	ServerTest *server = server_test_start (&options);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	ServerTestTeardown teardown = { server, false };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, server_test_teardown_thread, &teardown), 0, NULL);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (queued, response);
	server_test_check_unavailable (response);

	server_test_gate_open ();
	server_test_expect (working, status_ok);

	(void) pthread_join (thread_id, NULL);

	(void) close (working);
	(void) close (queued);

}

static void server_test_big_response_create (void) {

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

}

static void server_test_big_response_delete (void) {

	free (big_response);
	big_response = NULL;

}

// tears the cerver down while its only thread sends a response to a client that does not read it,
// the ones that are late start it when the drain already timed out
static void server_test_drain_unread (const char *request, const bool late) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.drain_timeout = SERVER_TEST_UNREAD_DRAIN_TIMEOUT;
	options.send_timeout = SERVER_TEST_UNREAD_SEND_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	const unsigned int done = __atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST);

	const int fd = server_test_connect_small (server->port);
	server_test_send (fd, request);
	if (late) server_test_gate_wait_for (1);
	else test_wait_until (thpool_get_num_threads_working (server->cerver->thpool));

	ServerTestTeardown teardown = { server, false };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, server_test_teardown_thread, &teardown), 0, NULL);

	if (late) {
		(void) sleep (SERVER_TEST_UNREAD_LATE_SLEEP);
		server_test_gate_open ();
	}

	(void) pthread_join (thread_id, NULL);

	test_check_unsigned_eq (
		__atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST), done + 1,
		"the cerver was not drained: a thread still sends to a client that does not read"
	);
	test_check_unsigned_eq (__atomic_load_n (&nonblocking_failed, __ATOMIC_SEQ_CST), 1, NULL);

	(void) close (fd);

}

static void test_server_drain_unread (void) {

	server_test_big_response_create ();
	server_test_drain_unread (deadline_big_request, false);
	server_test_drain_unread (deadline_late_request, true);
	server_test_big_response_delete ();

}

static void test_server_drain_unread_file (void) {

	server_test_file_create ();
	server_test_drain_unread (deadline_video_request, false);
	(void) unlink (server_test_file);

}

static void test_server_drain_unread_stream (void) {

	server_test_big_response_create ();
	server_test_drain_unread (deadline_stream_request, false);
	server_test_big_response_delete ();

}

// reads until the end with big pieces, also under valgrind it is not a client that is slow to read
static void server_test_drain_fast (const int fd) {

	const int size = SERVER_TEST_UNREAD_READ_SIZE;
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	char *buffer = (char *) malloc (SERVER_TEST_UNREAD_READ_SIZE);
	test_check_ptr (buffer);

	while (recv (fd, buffer, SERVER_TEST_UNREAD_READ_SIZE, 0) > 0);

	free (buffer);

}

// a client that reads after the drain timed out still gets its complete response in the grace
static void test_server_drain_read (void) {

	server_test_big_response_create ();

	ServerTestOptions options = server_test_options_default ();
	options.drain_timeout = SERVER_TEST_UNREAD_DRAIN_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	const unsigned int done = __atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST);

	const int fd = server_test_connect_small (server->port);
	server_test_send (fd, deadline_big_request);
	test_wait_until (thpool_get_num_threads_working (server->cerver->thpool));

	ServerTestTeardown teardown = { server, false };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, server_test_teardown_thread, &teardown), 0, NULL);

	(void) sleep (SERVER_TEST_UNREAD_READ_SLEEP);
	server_test_drain_fast (fd);
	(void) pthread_join (thread_id, NULL);

	test_check_unsigned_eq (__atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST), done + 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&nonblocking_failed, __ATOMIC_SEQ_CST), 0, "the response was cancelled");

	(void) close (fd);

	server_test_big_response_delete ();

}

// a file that starts when the responses that nobody reads are already cancelled, to a client that reads
static void test_server_drain_read_file (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.drain_timeout = SERVER_TEST_UNREAD_DRAIN_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	const unsigned int done = __atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST);

	const int fd = server_test_connect_small (server->port);
	server_test_send (fd, deadline_late_file_request);
	server_test_gate_wait_for (1);

	ServerTestTeardown teardown = { server, false };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, server_test_teardown_thread, &teardown), 0, NULL);

	// the cerver exists at least until its handler ends
	test_wait_until (__atomic_load_n (&server->cerver->drain_expired, __ATOMIC_SEQ_CST));

	server_test_gate_open ();
	(void) server_test_drain (fd);
	(void) pthread_join (thread_id, NULL);

	test_check_unsigned_eq (__atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST), done + 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&nonblocking_failed, __ATOMIC_SEQ_CST), 0, "the file was cancelled");

	(void) close (fd);

}

typedef struct ServerTestReader {

	int fd;

	// how its connection ended, 0 for a normal end
	int error;

	// the end of what it received
	char last[SERVER_TEST_LAST_CHUNK_LENGTH + 1];

} ServerTestReader;

static void *server_test_reader_thread (void *reader_ptr) {

	ServerTestReader *reader = (ServerTestReader *) reader_ptr;

	char piece = 0;
	ssize_t received = 0;
	while ((received = recv (reader->fd, &piece, 1, 0)) > 0) {
		(void) memmove (reader->last, reader->last + 1, SERVER_TEST_LAST_CHUNK_LENGTH - 1);
		reader->last[SERVER_TEST_LAST_CHUNK_LENGTH - 1] = piece;
	}

	reader->error = (received < 0) ? errno : 0;

	return NULL;

}

// tears the cerver down while its only thread sends a response that never ends to a client that reads all of it
static void server_test_drain_endless (const char *request, const int error, const unsigned int n_failed) {

	ServerTestOptions options = server_test_options_default ();
	options.drain_timeout = SERVER_TEST_UNREAD_DRAIN_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	const unsigned int done = __atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST);

	ServerTestReader reader = { server_test_connect_small (server->port), 0, { 0 } };
	server_test_send (reader.fd, request);
	test_wait_until (thpool_get_num_threads_working (server->cerver->thpool));

	pthread_t reader_id;
	test_check_int_eq (pthread_create (&reader_id, NULL, server_test_reader_thread, &reader), 0, NULL);

	server_test_stop (server);

	test_check_unsigned_eq (
		__atomic_load_n (&nonblocking_done, __ATOMIC_SEQ_CST), done + 1,
		"the cerver was not drained: a handler still sends a response that never ends"
	);
	test_check_unsigned_eq (__atomic_load_n (&nonblocking_failed, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&endless_failed_responses, __ATOMIC_SEQ_CST), n_failed, NULL);

	(void) pthread_join (reader_id, NULL);
	(void) close (reader.fd);

	// the client knows that the body is not complete
	test_check_int_eq (reader.error, error, NULL);
	test_check (strcmp (reader.last, SERVER_TEST_LAST_CHUNK), "the body has an end");

}

static void test_server_drain_endless (void) {

	server_test_drain_endless (deadline_endless_request, 0, 1);

}

static void test_server_drain_endless_old (void) {

	server_test_drain_endless (deadline_endless_old_request, ECONNRESET, 1);

}

// it is complete with its header
static void test_server_drain_endless_head (void) {

	server_test_drain_endless (deadline_endless_head_request, 0, 0);

}

typedef struct ServerTestUploader {

	int fd;

	// the test does not wait more for the end of the connection
	bool stop;

	// the cerver ended the connection
	bool ended;

} ServerTestUploader;

// sends a byte of the body at a time until the cerver answers or ends the connection
static void *server_test_uploader_thread (void *uploader_ptr) {

	ServerTestUploader *uploader = (ServerTestUploader *) uploader_ptr;

	bool ended = false;
	while (!ended && !__atomic_load_n (&uploader->stop, __ATOMIC_SEQ_CST)) {
		struct pollfd poll_fd = { uploader->fd, POLLIN, 0 };
		ended = (send (uploader->fd, "a", 1, MSG_NOSIGNAL) != 1)
			|| (poll (&poll_fd, 1, SERVER_TEST_UPLOAD_INTERVAL) > 0);
	}

	__atomic_store_n (&uploader->ended, ended, __ATOMIC_SEQ_CST);

	return NULL;

}

// a client that sends its body slowly does not keep the cerver after its drain
static void test_server_drain_upload (void) {

	ServerTestOptions options = server_test_options_default ();
	options.drain_timeout = SERVER_TEST_UNREAD_DRAIN_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	ServerTestUploader uploader = { server_test_connect_small (server->port), false, false };
	server_test_send (uploader.fd, slow_upload_request);

	// a request that is not complete does not take a thread of the event loops
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) server_test_sleep (SERVER_TEST_ENDLESS_INTERVAL);

	else {
		test_wait_until (thpool_get_num_threads_working (server->cerver->thpool));
	}

	pthread_t uploader_id;
	test_check_int_eq (pthread_create (&uploader_id, NULL, server_test_uploader_thread, &uploader), 0, NULL);

	server_test_stop (server);

	server_test_sleep (SERVER_TEST_ENDLESS_INTERVAL);
	__atomic_store_n (&uploader.stop, true, __ATOMIC_SEQ_CST);
	(void) pthread_join (uploader_id, NULL);
	(void) close (uploader.fd);

	test_check (uploader.ended, "the cerver was not drained: a client still sends its body");

}

static unsigned int server_drained = 0;

// the data of a cerver is only released when it was drained
static void server_test_drained (void *drained_ptr) {

	test_counter_add ((unsigned int *) drained_ptr);

}

// a response of the last second of the drain whose client does not close its connection does not keep the cerver
static void server_test_drain_late (const char *route) {

	ServerTestOptions options = server_test_options_default ();
	options.drain_timeout = SERVER_TEST_UNREAD_DRAIN_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_custom_data (http_cerver, &server_drained);
	http_cerver_set_delete_custom_data (http_cerver, server_test_drained);
	__atomic_store_n (&server_drained, 0, __ATOMIC_SEQ_CST);

	char request[SERVER_TEST_RESPONSE_SIZE];
	(void) snprintf (
		request, sizeof (request),
		"POST /pieces/%s HTTP/1.1\r\nHost: localhost\r\nContent-Length: %d\r\n\r\nshort",
		route, SERVER_TEST_PIECES_BODY_SIZE
	);

	int fd = server_test_connect (server->port);
	server_test_send (fd, request);
	test_wait_until (thpool_get_num_threads_working (server->cerver->thpool));

	server_test_stop (server);

	test_check_unsigned_eq (
		__atomic_load_n (&server_drained, __ATOMIC_SEQ_CST), 1,
		"the cerver was not drained: a client did not close its connection"
	);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	test_check (server_test_starts_with (response, "HTTP/1.1 200"), "the response did not arrive");

}

static void test_server_drain_late (void) {

	server_test_drain_late ("late");

}

// the wait for the client starts before the last second of the drain, and it is as short as one that starts in it
static void test_server_drain_before (void) {

	server_test_drain_late ("before");

	test_check (
		(server_test_now () - server_late_response) < SERVER_TEST_BEFORE_LIMIT,
		"the cerver waited for a client that did not close its connection"
	);

}

#define SERVER_TEST_HEALTH_REQUEST(method, path)	method " " path " HTTP/1.1\r\nHost: localhost\r\n\r\n"

// the most seconds of an answer of the health listener
#define SERVER_TEST_HEALTH_LIMIT			(1 * test_time_scale ())
#define SERVER_TEST_HEALTH_LONG_SIZE		(1 << 12)
#define SERVER_TEST_HEALTH_CHILD_SECONDS	(8 * (unsigned int) test_time_scale ())

static const char *health_request = { SERVER_TEST_HEALTH_REQUEST ("GET", "/health") };
static const char *ready_request = { SERVER_TEST_HEALTH_REQUEST ("GET", "/ready") };

static const char *health_not_found = { "HTTP/1.1 404" };

static HttpCerver *server_test_http_cerver (const ServerTest *server) {

	return (HttpCerver *) server->cerver->cerver_data;

}

static u16 server_test_health_port (const ServerTest *server) {

	const u16 port = http_cerver_get_health_port (server_test_http_cerver (server));
	test_check (port != 0, "the health listener has no port");

	return port;

}

// the thread and the queue are full, and the checks are still answered
static void test_server_health_full (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.health = true;
	ServerTest *server = server_test_start (&options);
	const u16 port = server_test_health_port (server);

	server_test_wait_idle (server->cerver);
	test_check_true (http_cerver_is_ready (server_test_http_cerver (server)));
	server_test_request (port, health_request, status_ok);
	server_test_request (port, ready_request, status_ok);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	const double start = server_test_now ();
	server_test_request (port, health_request, status_ok);
	test_check ((server_test_now () - start) < SERVER_TEST_HEALTH_LIMIT, "the health took too long");

	int fd = server_test_connect (port);
	server_test_send (fd, ready_request);
	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	server_test_check_unavailable (response);
	(void) close (fd);
	test_check_false (http_cerver_is_ready (server_test_http_cerver (server)));

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);
	(void) close (working);
	(void) close (queued);

	server_test_wait_idle (server->cerver);
	server_test_request (port, ready_request, status_ok);

	server_test_stop (server);

	server_test_check_refused (port);

}

static void test_server_health_requests (void) {

	ServerTestOptions options = server_test_options_default ();
	options.health = true;
	ServerTest *server = server_test_start (&options);
	const u16 port = server_test_health_port (server);

	static const char *others[] = {
		SERVER_TEST_HEALTH_REQUEST ("GET", "/"), SERVER_TEST_HEALTH_REQUEST ("GET", "/healthy"),
		SERVER_TEST_HEALTH_REQUEST ("GET", "/health/"), SERVER_TEST_HEALTH_REQUEST ("POST", "/health"),
		SERVER_TEST_HEALTH_REQUEST ("get", "/health"), "GET /health\r\n\r\n", "GET\r\n\r\n", "\r\n\r\n"
	};

	for (size_t idx = 0; idx < (sizeof (others) / sizeof (const char *)); idx++) {
		server_test_request (port, others[idx], health_not_found);
	}

	server_test_request (port, SERVER_TEST_HEALTH_REQUEST ("GET", "/health?from=docker"), status_ok);

	// a HEAD has the length of the body, and no body
	int fd = server_test_connect (port);
	server_test_send (fd, SERVER_TEST_HEALTH_REQUEST ("HEAD", "/health"));
	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);
	test_check (server_test_starts_with (response, status_ok), NULL);
	test_check_ptr (strstr (response, "Content-Length: 16\r\n"));
	test_check_str_eq (strstr (response, headers_end), headers_end, NULL);

	// more bytes than the ones that are read: in its headers, and in its first line
	char *request = (char *) calloc (1, SERVER_TEST_HEALTH_LONG_SIZE);
	test_check_ptr (request);
	(void) memset (request, 'a', SERVER_TEST_HEALTH_LONG_SIZE - 1);
	(void) memcpy (request, "GET /health HTTP/1.1\r\nX-Long: ", 31);
	(void) memcpy (request + SERVER_TEST_HEALTH_LONG_SIZE - 5, headers_end, 4);
	server_test_request (port, request, status_ok);

	(void) memset (request, 'a', SERVER_TEST_HEALTH_LONG_SIZE - 1);
	(void) memcpy (request, "GET /health", 11);
	server_test_request (port, request, health_not_found);
	free (request);

	// a client that sends nothing only delays the next one
	int silent = server_test_connect (port);
	server_test_request (port, health_request, status_ok);
	test_check_unsigned_eq (server_test_read (silent, response), 0, NULL);
	(void) close (silent);

	// it can not change while it is running
	test_check_unsigned_eq (http_cerver_set_health_listener (server_test_http_cerver (server), NULL, 0), 1, NULL);
	test_check_unsigned_eq (server_test_health_port (server), port, NULL);

	// a connection that is open does not delay the stop
	silent = server_test_connect (port);
	const double start = server_test_now ();
	server_test_stop (server);
	test_check ((server_test_now () - start) < SERVER_TEST_HEALTH_LIMIT, "the stop waited for a connection");
	(void) close (silent);

}

// a cerver that is stopping is alive, but it is not ready
static void test_server_health_drain (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.health = true;
	ServerTest *server = server_test_start (&options);
	const u16 port = server_test_health_port (server);

	server_test_wait_idle (server->cerver);
	int working = server_test_connect (server->port);
	server_test_send (working, block_request);
	server_test_gate_wait_for (1);

	ServerTestTeardown teardown = { server, false };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, server_test_teardown_thread, &teardown), 0, NULL);

	server_test_sleep (SERVER_TEST_SLOW_SLEEP);
	server_test_request (port, health_request, status_ok);
	server_test_request (port, ready_request, status_service_unavailable);

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	(void) close (working);

	(void) pthread_join (thread_id, NULL);

	server_test_check_refused (port);

}

// a child that has a copy of the fds does not delay the stop or keep the port
static void test_server_health_fork (void) {

	ServerTestOptions options = server_test_options_default ();
	options.health = true;
	ServerTest *server = server_test_start (&options);
	const u16 port = server_test_health_port (server);

	const unsigned int seconds = SERVER_TEST_HEALTH_CHILD_SECONDS;
	pid_t pid = test_fork ();
	if (!pid) {
		(void) sleep (seconds);
		_exit (0);
	}

	const double start = server_test_now ();
	server_test_stop (server);
	test_check ((server_test_now () - start) < (seconds / 2), "the stop waited for the child");
	server_test_check_refused (port);

	(void) kill (pid, SIGKILL);
	test_check_int_eq (waitpid (pid, NULL, 0), pid, NULL);

}

static void test_server_health_configuration (void) {

	ServerTestOptions options = server_test_options_default ();
	options.health = true;
	ServerTest *server = server_test_start (&options);
	const u16 port = server_test_health_port (server);

	// the port of the other cerver is not available, so this one does not start and leaves nothing open
	options.health = false;
	const u16 other_port = (u16) server_test_port++;
	Cerver *other = server_test_cerver_create (other_port, &options);
	HttpCerver *http_cerver = (HttpCerver *) other->cerver_data;

	test_check_unsigned_eq (http_cerver_get_health_port (http_cerver), 0, NULL);
	test_check_unsigned_eq (http_cerver_set_health_listener (http_cerver, "localhost", port), 1, NULL);
	test_check_unsigned_eq (http_cerver_get_health_port (http_cerver), 0, NULL);
	test_check_unsigned_eq (http_cerver_set_health_listener (http_cerver, "::1", 1), 0, NULL);
	test_check_unsigned_eq (http_cerver_set_health_listener (http_cerver, "127.0.0.1", port), 0, NULL);
	test_check_unsigned_eq (http_cerver_get_health_port (http_cerver), port, NULL);

	test_check_unsigned_eq (cerver_start (other), 1, NULL);
	server_test_check_refused (other_port);
	test_check_unsigned_eq (cerver_teardown (other), 0, NULL);

	server_test_request (port, health_request, status_ok);

	// a start that fails after its health listener started also closes it
	options.health = true;
	options.handler_type = CERVER_HANDLER_TYPE_NONE;
	other = server_test_cerver_create ((u16) server_test_port++, &options);
	test_check_unsigned_eq (cerver_start (other), 1, NULL);
	const u16 closed_port = http_cerver_get_health_port ((HttpCerver *) other->cerver_data);
	test_check (closed_port != 0, NULL);
	server_test_check_refused (closed_port);

	// it can not start again, and its health listener stays closed
	test_check_unsigned_eq (cerver_start (other), 1, NULL);
	server_test_check_refused (closed_port);
	test_check_false (http_cerver_is_ready ((HttpCerver *) other->cerver_data));
	test_check_unsigned_eq (cerver_teardown (other), 0, NULL);

	server_test_stop (server);

	test_check_unsigned_eq (http_cerver_set_health_listener (NULL, NULL, 0), 1, NULL);
	test_check_unsigned_eq (http_cerver_get_health_port (NULL), 0, NULL);
	test_check_false (http_cerver_is_ready (NULL));

}

static void server_test_signal_handler (int signal_number) {

	(void) signal_number;

}

// a signal without SA_RESTART interrupts accept () and stops the cerver,
// so a handler like the one of python can run when cerver_start () returns
static void test_server_signal (void) {

	struct sigaction action;
	(void) memset (&action, 0, sizeof (struct sigaction));
	action.sa_handler = server_test_signal_handler;
	(void) sigemptyset (&action.sa_mask);
	action.sa_flags = 0;
	(void) sigaction (SIGUSR1, &action, NULL);

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	// a signal that arrives between two accept () is lost (cerver_run () handles that case),
	// so it is sent again until one interrupts accept ()
	const double deadline = server_test_now () + SERVER_TEST_JOIN_TIMEOUT;
	while (cerver_is_running (server->cerver) && (server_test_now () < deadline)) {
		test_check_int_eq (pthread_kill (server->thread, SIGUSR1), 0, NULL);
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	server_test_join (server);
	test_check_false (cerver_is_running (server->cerver));
	test_check_unsigned_eq (server->start_result, 0, NULL);

	// shutdown is still valid after the signal
	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

	(void) signal (SIGUSR1, SIG_DFL);

}

#pragma endregion

#pragma region files

static Cerver *server_test_files_cerver = NULL;

// a SIGTERM that arrives while the main thread is not inside accept () does not interrupt it,
// so the handler also stops the cerver, like the handler of the services calls cerver_shutdown ()
// the cerver has no update threads, so its stop mutex is never held when the signal arrives
static void server_test_files_signal_handler (int signal_number) {

	(void) signal_number;

	cerver_stop_request (server_test_files_cerver);

}

// the child runs out of fds, the cerver must keep accepting (and closing)
// connections and serve again when the fds are released
static void server_test_files_child (const u16 port) {

	struct rlimit limit = { SERVER_TEST_FILES_LIMIT, SERVER_TEST_FILES_LIMIT };
	if (setrlimit (RLIMIT_NOFILE, &limit)) _exit (EXIT_FAILURE);

	// every accepted connection is queued, so the cerver runs out of fds
	ServerTestOptions options = server_test_options_default ();
	options.threads = 2;
	options.queue_size = SERVER_TEST_FILES_CONNECTIONS;
	options.overload_policy = CERVER_OVERLOAD_POLICY_REJECT;

	server_test_files_cerver = server_test_cerver_create (port, &options);

	// SIGTERM stops the cerver, like in the services
	struct sigaction action;
	(void) memset (&action, 0, sizeof (struct sigaction));
	action.sa_handler = server_test_files_signal_handler;
	(void) sigemptyset (&action.sa_mask);
	(void) sigaction (SIGTERM, &action, NULL);

	(void) cerver_start (server_test_files_cerver);
	(void) cerver_teardown (server_test_files_cerver);

	_exit (EXIT_SUCCESS);

}

// returns true if the cerver closed the connection
static bool server_test_is_closed (const int fd) {

	char byte = 0;

	return (recv (fd, &byte, 1, MSG_DONTWAIT) == 0);

}

// the connections that the cerver closed
static unsigned int server_test_closed_count (const int *fds, const unsigned int n_fds) {

	unsigned int closed = 0;

	for (unsigned int i = 0; i < n_fds; i++) {
		if (server_test_is_closed (fds[i])) closed += 1;
	}

	return closed;

}

// valgrind keeps its own fds, so the child can not start with the limit
static bool server_test_files_limit_is_valid (void) {

	const char *preload = getenv (SERVER_TEST_PRELOAD_VARIABLE);

	return !(preload && strstr (preload, SERVER_TEST_VALGRIND_PRELOAD));

}

static void test_server_out_of_fds (void) {

	if (!server_test_files_limit_is_valid ()) return;

	const u16 port = (u16) server_test_port++;

	pid_t pid = test_fork ();

	if (pid == 0) server_test_files_child (port);

	int fds[SERVER_TEST_FILES_CONNECTIONS];
	for (unsigned int i = 0; i < SERVER_TEST_FILES_CONNECTIONS; i++) {
		fds[i] = server_test_connect (port);
	}

	// the connections that the cerver has no fds for are closed by it, instead of staying in the backlog;
	// the wait is for them, a fixed sleep failed when the cerver of the child took longer to start
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	unsigned int closed = server_test_closed_count (fds, SERVER_TEST_FILES_CONNECTIONS);
	while ((closed < SERVER_TEST_FILES_EXTRA) && (test_wait_now () < deadline)) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);

		closed = server_test_closed_count (fds, SERVER_TEST_FILES_CONNECTIONS);
	}

	test_check (
		closed >= SERVER_TEST_FILES_EXTRA, "the cerver did not close the connections that it could not handle"
	);

	for (unsigned int i = 0; i < SERVER_TEST_FILES_CONNECTIONS; i++) (void) close (fds[i]);

	// the cerver recovers, a request that it still can not take is closed and tried again
	test_check (
		server_test_request_until (port, ok_request, status_ok, SERVER_TEST_RECOVER_SECONDS),
		"the cerver did not recover after it ran out of fds"
	);

	(void) kill (pid, SIGTERM);

	int status = 0;
	(void) waitpid (pid, &status, 0);
	test_check (WIFEXITED (status) && (WEXITSTATUS (status) == EXIT_SUCCESS), "the out of fds cerver did not stop");

}

// the child keeps an open stdin until its handler closes it,
// so the file of its only request is opened as fd 0
static void server_test_zero_child (const u16 port) {

	const int null_fd = open (null_device, O_RDONLY);
	if (null_fd > STDIN_FILENO) {
		(void) dup2 (null_fd, STDIN_FILENO);
		(void) close (null_fd);
	}

	ServerTestOptions options = server_test_options_default ();
	server_test_files_cerver = server_test_cerver_create (port, &options);

	struct sigaction action;
	(void) memset (&action, 0, sizeof (struct sigaction));
	action.sa_handler = server_test_files_signal_handler;
	(void) sigemptyset (&action.sa_mask);
	(void) sigaction (SIGTERM, &action, NULL);

	(void) cerver_start (server_test_files_cerver);
	(void) cerver_teardown (server_test_files_cerver);

	_exit (EXIT_SUCCESS);

}

static void server_test_zero_request (
	const char *request, const char *status, const size_t body_size
) {

	const u16 port = (u16) server_test_port++;

	pid_t pid = test_fork ();

	if (pid == 0) server_test_zero_child (port);

	int fd = server_test_connect (port);
	server_test_send (fd, request);
	server_test_expect_body (fd, status, body_size);
	(void) close (fd);

	(void) kill (pid, SIGTERM);

	int exit_status = 0;
	(void) waitpid (pid, &exit_status, 0);
	test_check (WIFEXITED (exit_status) && (WEXITSTATUS (exit_status) == EXIT_SUCCESS), "the fd 0 cerver did not stop");

}

// a file or a video opened as fd 0 is sent, before, fd 0 was taken as an error to open them
static void test_server_zero_fd (void) {

	server_test_file_create ();

	server_test_zero_request (zero_file_request, status_ok, SERVER_TEST_FILE_SIZE);
	server_test_zero_request (zero_video_request, status_partial_content, HTTP_RESPONSE_VIDEO_CHUNK_SIZE);

	(void) unlink (server_test_file);

}

#pragma endregion

#pragma region network

static void test_server_blocking (void) {

	int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, NULL);

	test_check_true (sock_set_blocking (fd, false));
	test_check ((fcntl (fd, F_GETFL, 0) & O_NONBLOCK) != 0, "the socket is not non blocking");

	test_check_true (sock_set_blocking (fd, true));
	test_check ((fcntl (fd, F_GETFL, 0) & O_NONBLOCK) == 0, "the socket is not blocking");

	test_check_false (sock_set_blocking (-1, true));

	(void) close (fd);

}

static int server_test_listen (const u16 port, const bool reusable_port) {

	int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, NULL);

	test_check_int_eq (sock_set_reusable (fd), 0, NULL);
	if (reusable_port) test_check_int_eq (sock_set_reusable_port (fd), 0, NULL);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	if (bind (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)) || listen (fd, SOMAXCONN)) {
		(void) close (fd);
		fd = -1;
	}

	return fd;

}

// SO_REUSEADDR alone does not let two sockets listen in the same port
static void test_server_reusable (void) {

	const u16 port = (u16) server_test_port++;

	int first = server_test_listen (port, false);
	test_check (first > -1, NULL);
	test_check (server_test_listen (port, false) < 0, "two sockets listen in the same port");
	(void) close (first);

	const u16 shared_port = (u16) server_test_port++;
	first = server_test_listen (shared_port, true);
	int second = server_test_listen (shared_port, true);
	test_check (first > -1, NULL);
	test_check (second > -1, "SO_REUSEPORT did not share the port");
	(void) close (first);
	(void) close (second);

}

static void test_server_policies_strings (void) {

	test_check_str_eq (cerver_overload_policy_to_string (CERVER_OVERLOAD_POLICY_WAIT), "Wait", NULL);
	test_check_str_eq (cerver_overload_policy_to_string (CERVER_OVERLOAD_POLICY_REJECT), "Reject", NULL);
	test_check_str_eq (cerver_overload_policy_to_string (CERVER_OVERLOAD_POLICY_MAX), "None", NULL);
	test_check_str_eq (cerver_drain_policy_to_string (CERVER_DRAIN_POLICY_RUN), "Run", NULL);
	test_check_str_eq (cerver_drain_policy_to_string (CERVER_DRAIN_POLICY_REJECT), "Reject", NULL);

	// invalid policies are ignored
	Cerver *cerver = cerver_create_web ("policies", (u16) server_test_port, CERVER_DEFAULT_CONNECTION_QUEUE);
	cerver_set_overload_policy (cerver, CERVER_OVERLOAD_POLICY_MAX);
	cerver_set_drain_policy (cerver, CERVER_DRAIN_POLICY_NONE);
	test_check (cerver->overload_policy == CERVER_DEFAULT_OVERLOAD_POLICY, NULL);
	test_check (cerver->drain_policy == CERVER_DEFAULT_DRAIN_POLICY, NULL);
	test_check (cerver->connection_queue == CERVER_DEFAULT_CONNECTION_QUEUE, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

#pragma endregion

#pragma region process

// two HTTP cervers in the same process share the common responses and the pools:
// the one that ends first leaves them to the other, the last one releases them (ASan checks it),
// and a cerver that starts after both ended creates them again
static void test_server_two_cervers (void) {

	ServerTestOptions options = server_test_options_default ();

	ServerTest *first = server_test_start (&options);
	ServerTest *second = server_test_start (&options);

	server_test_request (first->port, ok_request, status_ok);
	server_test_request (second->port, ok_request, status_ok);

	server_test_stop (first);

	server_test_request (second->port, ok_request, status_ok);

	server_test_stop (second);

	ServerTest *third = server_test_start (&options);

	server_test_request (third->port, ok_request, status_ok);

	server_test_stop (third);

}

// sends the request in a new connection and checks that its response has the header
static void server_test_request_header (const u16 port, const char *request, const char *header) {

	int fd = server_test_connect (port);
	server_test_send (fd, request);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	if (!strstr (response, header)) (void) fprintf (stderr, "expected %s - received: %s\n", header, response);

	test_check_ptr (strstr (response, header));

}

// the response has the line of the header, and no other header with its name
static void server_test_request_header_once (const u16 port, const char *request, const char *header) {

	int fd = server_test_connect (port);
	server_test_send (fd, request);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (fd, response);
	(void) close (fd);

	const char *name = strstr (response, "Cache-Control: ");
	test_check_ptr (name);
	test_check_null_ptr (strstr (name + 1, "Cache-Control: "));
	test_check_ptr (strstr (response, header));

}

// also in the responses of the methods that create one & send it
static void server_test_shortcuts (const u16 port, const char *header) {

	char request[SERVER_TEST_RESPONSE_SIZE];
	for (unsigned int number = 0; number < SERVER_TEST_SHORTCUTS; number++) {
		(void) snprintf (request, sizeof (request), "GET /shortcut/%u HTTP/1.1\r\nHost: localhost\r\n\r\n", number);
		server_test_request_header_once (port, request, header);
	}

}

// each cerver of a process sends its own default headers, also when the first one ends while the others serve
// (every cerver sent the ones of the first one that started, and read them while they were released)
static void test_server_default_headers (void) {

	ServerTest *servers[SERVER_TEST_DEFAULT_HEADERS_CERVERS] = { NULL };

	for (unsigned int i = 0; i < SERVER_TEST_DEFAULT_HEADERS_CERVERS; i++) {
		ServerTestOptions options = server_test_options_default ();
		options.default_header = server_test_default_headers[i];

		servers[i] = server_test_start (&options);
	}

	for (unsigned int i = 0; i < SERVER_TEST_DEFAULT_HEADERS_CERVERS; i++) {
		server_test_request_header (servers[i]->port, created_request, server_test_default_lines[i]);
		server_test_request_header_once (servers[i]->port, compiled_request, server_test_default_lines[i]);
		server_test_request_header_once (servers[i]->port, compiled_own_request, "Cache-Control: max-age=64\r\n");
		server_test_shortcuts (servers[i]->port, server_test_default_lines[i]);
	}

	server_test_stop (servers[0]);

	for (unsigned int i = 1; i < SERVER_TEST_DEFAULT_HEADERS_CERVERS; i++) {
		server_test_request_header (servers[i]->port, created_request, server_test_default_lines[i]);
		server_test_request_header_once (servers[i]->port, compiled_request, server_test_default_lines[i]);
		server_test_request_header_once (servers[i]->port, compiled_own_request, "Cache-Control: max-age=64\r\n");
		server_test_shortcuts (servers[i]->port, server_test_default_lines[i]);
		server_test_stop (servers[i]);
	}

}

// a web cerver that was stopped before it started never takes the shared state
static void test_server_stop_before_start (void) {

	ServerTestOptions options = server_test_options_default ();

	const u16 port = (u16) server_test_port++;
	Cerver *cerver = server_test_cerver_create (port, &options);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_unsigned_eq (cerver_start (cerver), 0, NULL);
	test_check (!((HttpCerver *) cerver->cerver_data)->global_reference, "a stopped cerver took the shared state");
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	ServerTest *server = server_test_start (&options);

	server_test_request (server->port, ok_request, status_ok);

	server_test_stop (server);

}

#pragma endregion

#pragma region events

static const char *secure_request = {
	"GET /secure/ok HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Authorization: Bearer server-test\r\n"
	"\r\n"
};

static const char *secure_rejected_request = {
	"GET /secure/ok HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Authorization: Bearer another\r\n"
	"\r\n"
};

static const char *secure_body_headers = {
	"POST /secure/echo HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Authorization: Bearer server-test\r\n"
	"Content-Type: text/plain\r\n"
	"Content-Length: 8\r\n"
	"\r\n"
};

static const char *secure_rejected_body_headers = {
	"POST /secure/echo HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Authorization: Bearer another\r\n"
	"Content-Type: text/plain\r\n"
	"Content-Length: 8\r\n"
	"\r\n"
};

static const char *secure_body_request = {
	"POST /secure/echo HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Authorization: Bearer server-test\r\n"
	"Content-Type: text/plain\r\n"
	"Content-Length: 8\r\n"
	"\r\n"
	"12345678"
};

static const char *missing_request = {
	"GET /missing/path HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *options_request = {
	"OPTIONS /group/large HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *upload_request = {
	"POST /files/upload HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: multipart/form-data; boundary=server-test\r\n"
	"Content-Length: 151\r\n"
	"\r\n"
	"--server-test\r\n"
	"Content-Disposition: form-data; name=\"file\"; filename=\"events.txt\"\r\n"
	"Content-Type: text/plain\r\n"
	"\r\n"
	"the file of a request\r\n"
	"--server-test--\r\n"
};

static const char *status_unauthorized = { "HTTP/1.1 401" };
static const char *status_no_content = { "HTTP/1.1 204" };

static void server_test_wait_parked (const Cerver *cerver, const unsigned int expected) {

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while ((event_loop_group_parked (cerver) != expected) && (test_wait_now () < deadline)) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	test_check_unsigned_eq (event_loop_group_parked (cerver), expected, NULL);

}

static void server_test_wait_connections (const Cerver *cerver, const unsigned int expected) {

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while ((event_loop_group_connections (cerver) != expected) && (test_wait_now () < deadline)) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	test_check_unsigned_eq (event_loop_group_connections (cerver), expected, NULL);

}

// the files that are left in the uploads directory of the cervers
static unsigned int server_test_uploads_count (void) {

	unsigned int count = 0;

	DIR *directory = opendir (SERVER_TEST_UPLOADS_PATH);
	if (directory) {
		const struct dirent *entry = NULL;
		while ((entry = readdir (directory))) {
			if (entry->d_name[0] != '.') count += 1;
		}

		(void) closedir (directory);
	}

	return count;

}

// removes the files that a test left in the uploads directory of the cervers
static void server_test_uploads_remove (void) {

	DIR *directory = opendir (SERVER_TEST_UPLOADS_PATH);
	if (directory) {
		const struct dirent *entry = NULL;
		while ((entry = readdir (directory))) {
			if (entry->d_name[0] != '.') (void) unlinkat (dirfd (directory), entry->d_name, 0);
		}

		(void) closedir (directory);
	}

}

// only a web cerver with a thpool can handle its connections with event loops
static void test_server_events_requirements (void) {

	Cerver *custom = cerver_create (
		CERVER_TYPE_CUSTOM, "events-custom", (u16) server_test_port++, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (custom);
	cerver_set_handler_type (custom, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_reusable_address_flags (custom, true);

	test_check_unsigned_eq (cerver_start (custom), 1, NULL);
	test_check_unsigned_eq (cerver_teardown (custom), 0, NULL);

	ServerTestOptions options = server_test_options_default ();
	options.threads = 0;

	Cerver *web = server_test_cerver_create ((u16) server_test_port++, &options);

	test_check_unsigned_eq (cerver_start (web), 1, NULL);
	test_check_unsigned_eq (cerver_teardown (web), 0, NULL);

}

// the seconds until the cerver closed the connection of a rejected client, or a negative value when it is open
static double server_test_closed_after (const int fd, const double start) {

	const bool closed = send (fd, slow_body, 1, MSG_NOSIGNAL) < 0;

	return closed ? (server_test_now () - start) : -1;

}

// an event loop reads what its rejected clients still send for a limited time: a silent one is closed first, one that
// sends a byte now and then is closed at the end; both count as connections until then, and take no thread
static void test_server_events_rejected_drain (void) {

	ServerTestOptions options = server_test_options_default ();
	options.threads = 1;
	ServerTest *server = server_test_start (&options);

	const int silent = server_test_connect (server->port);
	server_test_send (silent, oversized_request);
	const int slow = server_test_connect (server->port);
	server_test_send (slow, oversized_request);

	const double start = server_test_now ();

	double closed = -1;
	bool looked = false;
	while ((closed < 0) && ((server_test_now () - start) < (SERVER_TEST_DRAIN_TOTAL * 2))) {
		(void) sleep (SERVER_TEST_DRAIN_INTERVAL);

		const double before = server_test_now ();
		if (!looked) {
			server_test_wait_connections (server->cerver, 2);
			server_test_request (server->port, ok_request, status_ok);
			test_check ((server_test_now () - before) < SERVER_TEST_DRAIN_MARGIN, "the rejected clients held another one");
			looked = true;
		}

		closed = server_test_closed_after (slow, start);

		// the silent one was closed at its own time, and the slow one is still there until its total one
		const double seconds = server_test_now () - start;
		if (
			(seconds > (SERVER_TEST_DRAIN_IDLE + SERVER_TEST_DRAIN_MARGIN))
			&& (seconds < (SERVER_TEST_DRAIN_TOTAL - SERVER_TEST_DRAIN_INTERVAL))
		) {
			server_test_wait_connections (server->cerver, 1);
		}
	}

	test_check (closed >= (SERVER_TEST_DRAIN_TOTAL - 1), "a slow client was closed before its time");
	test_check (closed <= (SERVER_TEST_DRAIN_TOTAL + (SERVER_TEST_DRAIN_INTERVAL * 2) + SERVER_TEST_DRAIN_MARGIN), "a slow client was never closed");
	server_test_wait_connections (server->cerver, 0);

	(void) close (slow);
	(void) close (silent);

	server_test_stop (server);

}

// a cerver that stops does not wait all that time for its rejected clients
static void test_server_events_rejected_stop (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	const int fd = server_test_connect (server->port);
	server_test_send (fd, oversized_request);
	test_wait_until (server_test_has_response (fd));

	const double start = server_test_now ();
	server_test_stop (server);
	test_check ((server_test_now () - start) < SERVER_TEST_DRAIN_MARGIN, "the cerver waited for a rejected client");

	(void) close (fd);

}

// the methods of the application run in the threads of the thpool, never in an event loop:
// the custom authentication and the handler of a request without a body take a single job
static void test_server_events_threads (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	ThpoolStats before;
	thpool_get_stats (server->cerver->thpool, &before);

	server_test_thread_name_clear (server_test_authentication_thread);
	server_test_thread_name_clear (server_test_handler_thread);

	server_test_request (server->port, secure_request, status_ok);

	server_test_wait_connections (server->cerver, 0);

	test_check (
		server_test_thread_name_is_pool (server_test_authentication_thread),
		"the custom authentication did not run in the thpool"
	);

	test_check (
		server_test_thread_name_is_pool (server_test_handler_thread),
		"the handler did not run in the thpool"
	);

	ThpoolStats after;
	thpool_get_stats (server->cerver->thpool, &after);
	test_check_unsigned_eq (after.total_jobs - before.total_jobs, 1, NULL);

	// a rejected one is answered by the same job, its handler never runs
	server_test_thread_name_clear (server_test_handler_thread);

	server_test_request (server->port, secure_rejected_request, status_unauthorized);

	server_test_wait_connections (server->cerver, 0);

	test_check (
		server_test_thread_name_is_empty (server_test_handler_thread),
		"the handler of a rejected request ran"
	);

	server_test_stop (server);

}

// a request with a body is authenticated by a thread of the thpool before its body is received:
// a rejected one is answered without it, an accepted one continues with the body that arrives later
// or with the one that arrived with its headers
static void test_server_events_authentication_body (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	int rejected = server_test_connect (server->port);
	server_test_send (rejected, secure_rejected_body_headers);
	server_test_expect (rejected, status_unauthorized);
	(void) close (rejected);

	server_test_wait_connections (server->cerver, 0);
	server_test_wait_idle (server->cerver);

	ThpoolStats before;
	thpool_get_stats (server->cerver->thpool, &before);

	int accepted = server_test_connect (server->port);
	server_test_send (accepted, secure_body_headers);

	// its authentication is a job, the body has not been sent
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	ThpoolStats stats;
	thpool_get_stats (server->cerver->thpool, &stats);
	while ((stats.completed_jobs < (before.completed_jobs + 1)) && (test_wait_now () < deadline)) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
		thpool_get_stats (server->cerver->thpool, &stats);
	}

	test_check_unsigned_eq (stats.completed_jobs - before.completed_jobs, 1, NULL);
	test_check_false (server_test_has_response (accepted));

	server_test_send (accepted, slow_body);
	server_test_expect (accepted, status_ok);
	(void) close (accepted);

	// the authentication and the handler
	server_test_wait_connections (server->cerver, 0);
	thpool_get_stats (server->cerver->thpool, &stats);
	test_check_unsigned_eq (stats.total_jobs - before.total_jobs, 2, NULL);

	server_test_request (server->port, secure_body_request, status_ok);

	server_test_stop (server);

}

// what cerver answers by itself does not wait for the thpool:
// its only thread is busy and the routes without a handler are answered
static void test_server_events_inline (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	server_test_wait_idle (server->cerver);

	int working = server_test_connect (server->port);
	server_test_send (working, block_request);
	server_test_gate_wait_for (1);

	ThpoolStats before;
	thpool_get_stats (server->cerver->thpool, &before);

	server_test_request (server->port, missing_request, status_ok);
	server_test_request (server->port, options_request, status_no_content);

	ThpoolStats after;
	thpool_get_stats (server->cerver->thpool, &after);
	test_check_unsigned_eq (after.total_jobs, before.total_jobs, NULL);

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	(void) close (working);

	server_test_stop (server);

}

// with the wait policy a request that finds the thpool full waits in its loop, without a thread,
// and it is handled in its turn when there is a place
static void test_server_events_parked (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	int first = server_test_connect (server->port);
	server_test_send (first, ok_request);
	server_test_wait_parked (server->cerver, 1);

	int second = server_test_connect (server->port);
	server_test_send (second, ok_request);
	server_test_wait_parked (server->cerver, 2);

	test_check_unsigned_eq (thpool_get_num_threads_alive (server->cerver->thpool), 1, NULL);
	test_check_unsigned_eq (thpool_get_queued (server->cerver->thpool), 1, NULL);
	test_check_false (server_test_has_response (first));

	server_test_gate_open ();

	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);
	server_test_expect (first, status_ok);
	server_test_expect (second, status_ok);

	(void) close (working);
	(void) close (queued);
	(void) close (first);
	(void) close (second);

	server_test_wait_parked (server->cerver, 0);

	test_check (__atomic_load_n (&server->cerver->stats->total_rejected_connections, __ATOMIC_SEQ_CST) == 0, NULL);

	server_test_stop (server);

}

// a request that waited for a place longer than the wait timeout is answered with 503,
// the ones that have their place are still handled
static void test_server_events_wait_timeout (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.overload_wait_timeout = SERVER_TEST_WAIT_TIMEOUT;
	ServerTest *server = server_test_start (&options);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	const double start = server_test_now ();

	int waiting = server_test_connect (server->port);
	server_test_send (waiting, ok_request);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (waiting, response);
	server_test_check_unavailable (response);
	(void) close (waiting);

	test_check (
		(server_test_now () - start) >= ((double) SERVER_TEST_WAIT_TIMEOUT - SERVER_TEST_WAIT_PRECISION),
		"the request did not wait for a place"
	);

	test_check (__atomic_load_n (&server->cerver->stats->total_rejected_connections, __ATOMIC_SEQ_CST) == 1, NULL);
	server_test_wait_parked (server->cerver, 0);

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);
	(void) close (working);
	(void) close (queued);

	server_test_stop (server);

}

// a wait of 0 secs does not wait: the request is answered with 503 like with the reject policy
static void test_server_events_wait_disabled (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.overload_wait_timeout = 0;
	ServerTest *server = server_test_start (&options);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	int rejected = server_test_connect (server->port);
	server_test_send (rejected, ok_request);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (rejected, response);
	server_test_check_unavailable (response);
	(void) close (rejected);

	test_check_unsigned_eq (event_loop_group_parked (server->cerver), 0, NULL);

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);
	(void) close (working);
	(void) close (queued);

	server_test_stop (server);

}

// with the reject policy and a full thpool, a request with a body is rejected with its headers:
// its 503 arrives before its body is sent
static void test_server_events_reject_before_body (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.overload_policy = CERVER_OVERLOAD_POLICY_REJECT;
	ServerTest *server = server_test_start (&options);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	int rejected = server_test_connect (server->port);
	server_test_send (rejected, slow_body_headers);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (rejected, response);
	server_test_check_unavailable (response);
	(void) close (rejected);

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);
	(void) close (working);
	(void) close (queued);

	server_test_stop (server);

}

// the connections that server_test_fill () leaves in a cerver: one in its thread and one in its queue
#define SERVER_TEST_FILL_CONNECTIONS		2

// the files of a request that was complete but never got a place in the thpool are not kept:
// its handler never saw them; the cerver keeps the files of the requests that it handles,
// with a cerver that deletes them when they are done nothing tells the two apart
static void test_server_events_rejected_uploads (void) {

	server_test_gate_reset ();

	(void) mkdir (SERVER_TEST_UPLOADS_PATH, SERVER_TEST_UPLOADS_MODE);

	ServerTestOptions options = server_test_options_default ();
	options.overload_wait_timeout = SERVER_TEST_WAIT_TIMEOUT;
	options.keep_uploads = true;
	ServerTest *server = server_test_start (&options);

	// the file of a request that is handled stays
	server_test_request (server->port, upload_request, status_ok);
	server_test_wait_connections (server->cerver, 0);
	test_check_unsigned_eq (server_test_uploads_count (), 1, NULL);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	// the whole request is read and its file is written while it waits for its place
	int waiting = server_test_connect (server->port);
	server_test_send (waiting, upload_request);
	server_test_wait_parked (server->cerver, 1);
	test_check_unsigned_eq (server_test_uploads_count (), 2, NULL);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (waiting, response);
	server_test_check_unavailable (response);
	(void) close (waiting);

	server_test_wait_parked (server->cerver, 0);

	// its connection ended: its file is gone, the one of the request that was handled is still there
	server_test_wait_connections (server->cerver, SERVER_TEST_FILL_CONNECTIONS);
	test_check_unsigned_eq (server_test_uploads_count (), 1, NULL);

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);
	(void) close (working);
	(void) close (queued);

	server_test_wait_connections (server->cerver, 0);
	test_check_unsigned_eq (server_test_uploads_count (), 1, NULL);

	server_test_stop (server);

	server_test_uploads_remove ();

	(void) rmdir (SERVER_TEST_UPLOADS_PATH);

}

// at its limit of connections the cerver stops accepting: a new connection waits in the listen backlog
// and it is handled when another one ends
static void test_server_events_max_connections (void) {

	ServerTestOptions options = server_test_options_default ();
	options.max_connections = 2;
	ServerTest *server = server_test_start (&options);

	server_test_wait_connections (server->cerver, 0);

	int first = server_test_connect (server->port);
	int second = server_test_connect (server->port);
	server_test_wait_connections (server->cerver, 2);

	int waiting = server_test_connect (server->port);
	server_test_send (waiting, ok_request);

	test_check_false (server_test_has_response (waiting));
	test_check_unsigned_eq (event_loop_group_connections (server->cerver), 2, NULL);

	(void) close (first);

	server_test_expect (waiting, status_ok);
	(void) close (waiting);

	(void) close (second);

	server_test_wait_connections (server->cerver, 0);

	// and it accepts again
	server_test_request (server->port, ok_request, status_ok);

	server_test_stop (server);

}

// each I/O thread is an event loop with its own listening socket, the kernel shares the connections among them
static void test_server_events_loops (void) {

	ServerTestOptions options = server_test_options_default ();
	options.io_threads = 2;
	options.threads = 2;
	ServerTest *server = server_test_start (&options);

	for (unsigned int idx = 0; idx < SERVER_TEST_LOOPS_REQUESTS; idx++) {
		server_test_request (server->port, ok_request, status_ok);
	}

	server_test_request (server->port, secure_body_request, status_ok);

	server_test_wait_connections (server->cerver, 0);

	const EventLoopGroup *group = server->cerver->event_loops;
	test_check_ptr (group);
	test_check_unsigned_eq (group->n_loops, 2, NULL);

	u64 accepted = 0;
	for (unsigned int idx = 0; idx < group->n_loops; idx++) {
		const u64 loop_accepted = __atomic_load_n (&group->loops[idx]->n_accepted, __ATOMIC_SEQ_CST);
		test_check (loop_accepted > 0, "an event loop did not accept any connection");
		accepted += loop_accepted;
	}

	// the request that waited for the cerver to start, the ones of the test
	test_check_unsigned_eq (accepted, SERVER_TEST_LOOPS_REQUESTS + 2, NULL);

	server_test_stop (server);

}

// a request that waits for a place when the cerver is drained gets it and it is handled,
// with the reject policy it is answered with 503 right away
static void test_server_events_drain_parked (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	int parked = server_test_connect (server->port);
	server_test_send (parked, ok_request);
	server_test_wait_parked (server->cerver, 1);

	ServerTestTeardown teardown = { server, false };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, server_test_teardown_thread, &teardown), 0, NULL);

	server_test_sleep (SERVER_TEST_SLOW_SLEEP);
	test_check_false (__atomic_load_n (&teardown.done, __ATOMIC_SEQ_CST));

	server_test_gate_open ();
	server_test_expect (working, status_ok);
	server_test_expect (queued, status_ok);
	server_test_expect (parked, status_ok);

	(void) pthread_join (thread_id, NULL);

	(void) close (working);
	(void) close (queued);
	(void) close (parked);

}

static void test_server_events_drain_parked_reject (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.drain_policy = CERVER_DRAIN_POLICY_REJECT;
	ServerTest *server = server_test_start (&options);

	int working = -1, queued = -1;
	server_test_fill (server->cerver, server->port, &working, &queued);
	test_wait_until (thpool_get_queued (server->cerver->thpool));

	int parked = server_test_connect (server->port);
	server_test_send (parked, ok_request);
	server_test_wait_parked (server->cerver, 1);

	// a connection that sent a part of its request, and one that sent nothing
	int reading = server_test_connect (server->port);
	test_check (send (reading, slow_headers_request, SERVER_TEST_SLOW_BODY_SIZE, MSG_NOSIGNAL) > 0, "send () failed");

	int silent = server_test_connect (server->port);

	server_test_wait_connections (server->cerver, 5);

	ServerTestTeardown teardown = { server, false };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, server_test_teardown_thread, &teardown), 0, NULL);

	char response[SERVER_TEST_RESPONSE_SIZE];
	(void) server_test_read (parked, response);
	server_test_check_unavailable (response);

	(void) server_test_read (reading, response);
	server_test_check_unavailable (response);

	// closed without a response
	test_check_unsigned_eq (server_test_read (silent, response), 0, NULL);

	(void) server_test_read (queued, response);
	server_test_check_unavailable (response);

	server_test_gate_open ();
	server_test_expect (working, status_ok);

	(void) pthread_join (thread_id, NULL);

	(void) close (working);
	(void) close (queued);
	(void) close (parked);
	(void) close (reading);
	(void) close (silent);

}

static Cerver *server_test_events_stop_cerver = NULL;

static void server_test_events_stop_signal_handler (int signal_number) {

	(void) signal_number;

	cerver_stop_request (server_test_events_stop_cerver);

}

// the handler of a signal that arrives at another thread stops the cerver: the thread that waits in
// cerver_start () is not interrupted, it wakes up with the stop pipe, the only thing that the handler writes
static void test_server_events_stop_from_signal (void) {

	ServerTestOptions options = server_test_options_default ();
	ServerTest *server = server_test_start (&options);
	server_test_events_stop_cerver = server->cerver;

	struct sigaction action;
	(void) memset (&action, 0, sizeof (struct sigaction));
	action.sa_handler = server_test_events_stop_signal_handler;
	(void) sigemptyset (&action.sa_mask);
	(void) sigaction (SIGUSR1, &action, NULL);

	// a signal sent to the thread that calls pthread_kill () runs its handler before it returns
	test_check_int_eq (pthread_kill (pthread_self (), SIGUSR1), 0, NULL);

	server_test_join (server);
	test_check_false (cerver_is_running (server->cerver));
	test_check_unsigned_eq (server->start_result, 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

	(void) signal (SIGUSR1, SIG_DFL);
	server_test_events_stop_cerver = NULL;

}

// connects a socket that already has its fd, the one that the cerver accepts takes the lowest fd that is free
static void server_test_connect_socket (const int fd, const u16 port) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	(void) inet_pton (AF_INET, SERVER_TEST_ADDRESS, &address.sin_addr);

	test_check_int_eq (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);
	(void) sock_set_timeout (fd, SERVER_TEST_RECEIVE_TIMEOUT);

}

// a response of a connection that is kept
static void server_test_receive_kept (const int fd, const char *lost) {

	char response[SERVER_TEST_RESPONSE_SIZE] = { 0 };

	server_test_sleep (SERVER_TEST_SHORT_SLEEP);
	test_check (recv (fd, response, sizeof (response) - 1, 0) > 0, lost);
	test_check (server_test_starts_with (response, status_ok), "unexpected response status");
	test_check_null_ptr (strstr (response + strlen (status_ok), "HTTP/1.1"));

}

// the loop has the fd of a connection that another thread ends until its handler returns:
// a client that comes meanwhile does not get that fd, so the loop does not take its bytes as the ones of the other
static void test_server_events_end_other_thread (void) {

	server_test_gate_reset ();

	ServerTestOptions options = server_test_options_default ();
	options.threads = 2;
	options.io_threads = 1;
	options.keep_alive = true;
	ServerTest *server = server_test_start (&options);
	server_test_sleep (SERVER_TEST_SHORT_SLEEP);

	const int next = socket (AF_INET, SOCK_STREAM, 0);
	test_check (next > -1, "socket () failed");

	// it is kept once, and its second request already has its response when its handler waits
	const int ended = server_test_connect (server->port);
	server_test_send (ended, ok_request);
	server_test_receive_kept (ended, "no response before the end");
	server_test_send (ended, block_sent_request);
	server_test_gate_wait_for (1);
	server_test_receive_kept (ended, "no response before the end");

	connection_end (__atomic_load_n (&server_test_blocked, __ATOMIC_ACQUIRE));

	server_test_connect_socket (next, server->port);
	server_test_send (next, ok_request);
	server_test_receive_kept (next, "no response of the new connection");

	server_test_gate_open ();
	server_test_sleep (SERVER_TEST_SHORT_SLEEP);

	server_test_send (next, ok_request);
	server_test_receive_kept (next, "the loop lost the new connection when the other one ended");

	char response[SERVER_TEST_RESPONSE_SIZE];
	test_check_unsigned_eq (server_test_read (ended, response), 0, NULL);

	(void) close (next);
	(void) close (ended);

	server_test_stop (server);

}

// what only a cerver with event loops does
static void server_tests_events (void) {

	(void) printf ("Events only\n");

	server_test_handler_type = CERVER_HANDLER_TYPE_EVENTS;

	(void) alarm (SERVER_TEST_ALARM);

	test_run (test_server_events_requirements);
	test_run (test_server_events_end_other_thread);
	test_run (test_server_events_threads);
	test_run (test_server_events_rejected_drain);
	test_run (test_server_events_rejected_stop);
	test_run (test_server_events_authentication_body);
	test_run (test_server_events_inline);
	test_run (test_server_events_parked);
	test_run (test_server_events_wait_timeout);
	test_run (test_server_events_wait_disabled);
	test_run (test_server_events_reject_before_body);
	test_run (test_server_events_rejected_uploads);
	test_run (test_server_events_max_connections);
	test_run (test_server_events_loops);
	test_run (test_server_events_drain_parked);
	test_run (test_server_events_drain_parked_reject);
	test_run (test_server_events_stop_from_signal);

	(void) alarm (0);

	server_test_handler_type = CERVER_HANDLER_TYPE_THREADS;

}

#pragma endregion

// the tests of a cerver that handles its connections with a model: a thread for each one, or event loops
static void server_tests_model (const CerverHandlerType handler_type) {

	server_test_handler_type = handler_type;

	(void) printf ("%s\n", cerver_handler_type_to_string (handler_type));

	// a hang fails the suite instead of blocking it forever
	(void) alarm (SERVER_TEST_ALARM);

	test_run (test_server_ok);
	test_run (test_server_connection_ends);
	test_run (test_server_routes_error);
	test_run (test_server_large_response);
	test_run (test_server_reset_during_response);
	test_run (test_server_huge_body);
	test_run (test_server_slowloris);
	test_run (test_server_idle);
	test_run (test_server_slow_body);
	test_run (test_server_rejected_slow);
	test_run (test_server_rejected_large);
	test_run (test_server_rejected_upload);
	test_run (test_server_rejected_body);
	test_run (test_server_rejected_silent);
	test_run (test_server_rejected_timeouts);

	// an event loop keeps them with its other connections
	if (server_test_handler_type == CERVER_HANDLER_TYPE_THREADS) {
		test_run (test_server_rejected_again);
		test_run (test_server_rejected_stop);
		test_run (test_server_rejected_full);
		test_run (test_server_rejected_idle);
		test_run (test_server_rejected_no_fds);
	}

	test_run (test_server_idle_threads);
	test_run (test_server_idle_threads_busy);

	test_run (test_server_request_timeout);
	test_run (test_server_counters);
	test_run (test_server_send_timeout);
	test_run (test_server_send_timeout_ends);

	test_run (test_server_pieces);
	test_run (test_server_pieces_kept);
	test_run (test_server_pieces_large);
	test_run (test_server_pieces_continue);
	test_run (test_server_pieces_authentication);
	test_run (test_server_pieces_limited);
	test_run (test_server_pieces_unfinished);
	test_run (test_server_pieces_unread);
	test_run (test_server_pieces_timeout);
	test_run (test_server_pieces_drip);
	test_run (test_server_pieces_gone);

	test_run (test_server_unanswered);
	test_run (test_server_unanswered_gone);
	test_run (test_server_nonblocking);
	test_run (test_server_nonblocking_timeout);
	test_run (test_server_stream_failed);
	test_run (test_server_response_send_timeout);

	test_run (test_server_overload_reject);
	test_run (test_server_overload_wait);

	test_run (test_server_drain_run);
	test_run (test_server_drain_reject);
	test_run (test_server_drain_unread);
	test_run (test_server_drain_unread_file);
	test_run (test_server_drain_unread_stream);
	test_run (test_server_drain_read);
	test_run (test_server_drain_read_file);
	test_run (test_server_drain_endless);
	test_run (test_server_drain_endless_old);
	test_run (test_server_drain_endless_head);
	test_run (test_server_drain_upload);
	test_run (test_server_drain_late);
	test_run (test_server_drain_before);

	test_run (test_server_health_full);
	test_run (test_server_health_requests);
	test_run (test_server_health_drain);
	test_run (test_server_health_configuration);

	test_run (test_server_signal);

	test_run (test_server_two_cervers);
	test_run (test_server_default_headers);
	test_run (test_server_stop_before_start);

	(void) alarm (0);

	server_test_handler_type = CERVER_HANDLER_TYPE_THREADS;

}

static void server_tests_children_model (const CerverHandlerType handler_type) {

	server_test_handler_type = handler_type;

	test_run (test_server_out_of_fds);
	test_run (test_server_zero_fd);
	test_run (test_server_health_fork);

	server_test_handler_type = CERVER_HANDLER_TYPE_THREADS;

}

// a thread of a pool sends a piece of a stream that another thread started, in a connection whose request before it
// answered: what the client took of that response, that was slow, is not what it takes of the piece. Its client takes
// four times the least rate, a request waits for the only thread of the pool, and the piece arrives whole
#define SERVER_TEST_KEPT_MIN_RATE				((u64) 1 << 18)
#define SERVER_TEST_KEPT_SLOW_PACE				((size_t) 819)
#define SERVER_TEST_KEPT_PACE					((size_t) 52429)
#define SERVER_TEST_KEPT_READS					20
#define SERVER_TEST_KEPT_PATIENCE				30.0
#define SERVER_TEST_KEPT_HEAD					(1 << 9)

static const char *kept_first_request = { "GET /kept/first HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static const char *kept_stream_request = { "GET /kept/stream HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static const char *kept_piece_request = { "GET /kept/piece HTTP/1.1\r\nHost: localhost\r\n\r\n" };

// takes some bytes some times in a second, until it has all of them or the flag, that can be NULL, is set
static size_t server_test_kept_take (const int fd, const size_t pace, const size_t total, const unsigned int *done) {

	char *buffer = (char *) malloc (pace);
	test_check_ptr (buffer);

	size_t taken = 0;
	const double start = test_wait_now ();
	const double patience = SERVER_TEST_KEPT_PATIENCE * (double) test_time_scale ();

	bool ended = false;
	while (!ended && (taken < total) && ((test_wait_now () - start) < patience)) {
		size_t left = ((total - taken) < pace) ? (total - taken) : pace;
		while (left && !ended) {
			const ssize_t bytes = recv (fd, buffer, left, MSG_DONTWAIT);
			if (bytes > 0) {
				taken += (size_t) bytes;
				left -= (size_t) bytes;
			}

			else {
				if (!bytes || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) ended = true;
				left = 0;
			}
		}

		if (done && __atomic_load_n (done, __ATOMIC_SEQ_CST)) ended = true;

		if (!ended && (taken < total)) {
			server_test_sleep ((1000000000L / SERVER_TEST_KEPT_READS) * (long) test_time_scale ());
		}
	}

	free (buffer);

	return taken;

}

static void server_test_pressure_kept_stream (const bool reads) {

	// with threads, the one of a request that was deferred waits for its response: it can not send the piece
	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) return;

	__atomic_store_n (&kept_first, NULL, __ATOMIC_SEQ_CST);
	__atomic_store_n (&kept_stream, NULL, __ATOMIC_SEQ_CST);
	__atomic_store_n (&kept_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&kept_done, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&kept_failed, 0, __ATOMIC_SEQ_CST);

	ServerTestOptions options = server_test_options_default ();
	options.threads = 1;
	options.queue_size = SERVER_TEST_PRESSURE_QUEUE;
	// the client of the first response takes as many seconds more as the scale
	options.send_timeout = SERVER_TEST_PRESSURE_SEND_TIMEOUT * test_time_scale ();
	options.keep_alive = true;
	options.send_min_rate = SERVER_TEST_KEPT_MIN_RATE / (u64) test_time_scale ();
	options.send_relief = true;

	big_response = (char *) malloc (SERVER_TEST_BIG_RESPONSE_SIZE);
	test_check_ptr (big_response);
	(void) memset (big_response, 'a', SERVER_TEST_BIG_RESPONSE_SIZE);

	ServerTest *server = server_test_pressure_start_relieved (&options);

	// the first response, slow, without a request that waits
	const int client = server_test_pressure_connect (
		server->port, "127.0.0.2", kept_first_request, SERVER_TEST_PRESSURE_BUFFER
	);

	test_check (
		server_test_kept_take (client, SERVER_TEST_KEPT_SLOW_PACE, SERVER_TEST_KEPT_FIRST_SIZE, NULL)
			== SERVER_TEST_KEPT_FIRST_SIZE,
		"the first response did not arrive"
	);
	test_check_unsigned_eq (server_test_pressure_cuts (server), 0, "a response ended without pressure");
	test_check_unsigned_eq (
		__atomic_load_n (&kept_failed, __ATOMIC_SEQ_CST), 0, "the first response ended before its client took it"
	);

	// the head of that response is in what was taken: as many bytes of its body are left
	char rest[SERVER_TEST_KEPT_HEAD];
	struct timeval wait = { 1, 0 };
	(void) setsockopt (client, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof (struct timeval));
	while (recv (client, rest, sizeof (rest), 0) > 0);

	const int size = SERVER_TEST_KEPT_BUFFER;
	(void) setsockopt (client, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	server_test_send (client, kept_stream_request);

	const double deadline = test_wait_now () + ((double) TEST_WAIT_SECONDS * (double) test_time_scale ());
	while (!__atomic_load_n (&kept_stream, __ATOMIC_SEQ_CST) && (test_wait_now () < deadline)) {
		server_test_sleep (SERVER_TEST_CONNECT_INTERVAL);
	}

	const HttpReceive *stream = __atomic_load_n (&kept_stream, __ATOMIC_SEQ_CST);
	test_check_ptr (stream);
	test_check (
		stream == __atomic_load_n (&kept_first, __ATOMIC_SEQ_CST),
		"the two requests do not have the same receive: the test does not show anything"
	);

	// this thread, that is not one of the pool, starts the stream
	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_unsigned_eq (http_response_stream_begin (stream, response), 0, NULL);
	http_response_delete (response);

	const int piece = server_test_connect (server->port);
	server_test_send (piece, kept_piece_request);
	test_check_unsigned_eq (test_wait_counter (&kept_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	const int waiting = server_test_connect (server->port);
	server_test_send (waiting, ok_request);

	const double start = test_wait_now ();
	if (reads) {
		(void) server_test_kept_take (client, SERVER_TEST_KEPT_PACE, SERVER_TEST_KEPT_PIECE_SIZE * 2, &kept_done);
	}

	// a connection that ended is not the end of the piece: its handler says it
	test_check_unsigned_eq (test_wait_counter (&kept_done, 1, TEST_WAIT_SECONDS), 1, "the piece did not end");
	const double seconds = test_wait_now () - start;

	const u64 cuts = server_test_pressure_cuts (server);
	const unsigned int failed = __atomic_load_n (&kept_failed, __ATOMIC_SEQ_CST);

	if (reads) {
		test_check_unsigned_eq (
			cuts, 0, "a client that takes four times the least rate was judged by the response before"
		);
		test_check_unsigned_eq (failed, 0, NULL);
	}

	else {
		test_check_unsigned_eq (cuts, 1, "a client that does not read kept the only thread of its pool");
		test_check_unsigned_eq (failed, 1, NULL);
		test_check (
			seconds < (SERVER_TEST_PRESSURE_SOON * (double) test_time_scale ()), "its thread was not given back soon"
		);
	}

	(void) http_response_stream_end (stream);
	(void) http_receive_complete (stream);

	(void) close (client);
	(void) close (piece);
	(void) close (waiting);

	server_test_pressure_stop (server);

}

static void test_server_pressure_kept_stream (void) {

	server_test_pressure_kept_stream (true);

}

// the same connection with a client that does not read the piece: its thread goes back to its pool
static void test_server_pressure_kept_stream_stopped (void) {

	server_test_pressure_kept_stream (false);

}

// the relief of the pools is a group of its own, with its own alarm for each way of handling the connections: its
// tests are long, and with the other ones of a cerver they would leave no time for a hang to be told from them. It
// also runs alone, to be repeated
void http_tests_pressure (void) {

	(void) printf ("Testing HTTP pressure relief...\n");

	static const CerverHandlerType types[] = { CERVER_HANDLER_TYPE_THREADS, CERVER_HANDLER_TYPE_EVENTS };

	for (unsigned int idx = 0; idx < 2; idx++) {
		server_test_handler_type = types[idx];

		(void) printf ("%s\n", cerver_handler_type_to_string (types[idx]));

		// RELIEF_ONLY runs only the test of the renewal with the relief of the pools, to repeat it many times
		if (getenv ("RELIEF_ONLY")) {
			(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

			test_run (test_server_renew_relief);

			(void) alarm (0);

			continue;
		}

		// PIECES_ONLY runs only the tests of the renewal with the pieces of a stream
		if (getenv ("PIECES_ONLY")) {
			(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

			server_tests_renew_pieces ();

			(void) alarm (0);

			continue;
		}

		// RENEW_ONLY runs only the tests of the renewal of the send deadline, to repeat them: the parts of the relief
		// keep their alarms and run nothing
		const bool renewal = (getenv ("RENEW_ONLY") != NULL);

		// each part of the group has an alarm of its own, with the scale of the times of a slow machine: a test that
		// hangs still falls soon, and the ones that take long do not use the time of the other ones
		const double started = test_wait_now ();

		(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

		if (!renewal) {
			test_run (test_server_send_timeout);
			test_run (test_server_send_timeout_ends);
			test_run (test_server_pressure_settings);
			test_run (test_server_pressure_settings_places);
			test_run (test_server_pressure_settings_threads);
			test_run (test_server_pressure_settings_taken);
			test_run (test_server_pressure_relief);
			test_run (test_server_pressure_off);
			test_run (test_server_pressure_address);
			test_run (test_server_pressure_shared);
			test_run (test_server_pressure_reader);
			test_run (test_server_pressure_fast);
			test_run (test_server_pressure_one);
			test_run (test_server_pressure_stream);
			test_run (test_server_pressure_stream_first_wait);
			test_run (test_server_pressure_turns);
			test_run (test_server_pressure_started_fast);
			test_run (test_server_pressure_paid);
			test_run (test_server_pressure_paid_before);
			test_run (test_server_pressure_paid_between);
			test_run (test_server_pressure_paid_dear);
			test_run (test_server_pressure_large_buffer);
			test_run (test_server_pressure_stored);
			test_run (test_server_pressure_buffered);
			test_run (test_server_pressure_buffered_reader);
			test_run (test_server_pressure_held);
			test_run (test_server_pressure_full_reader);
			test_run (test_server_pressure_paused_reader);
			test_run (test_server_pressure_watched);
			test_run (test_server_pressure_watched_queued);
		}

		const double waited = test_wait_now ();

		// the ones of a cerver that stops, and of the time of its queue
		(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

		if (!renewal) {
			test_run (test_server_pressure_queued);
			test_run (test_server_pressure_queued_late);
			test_run (test_server_pressure_stop_late);
			test_run (test_server_pressure_stop_late_plain);
			test_run (test_server_pressure_idle);
			test_run (test_server_pressure_kept);
			test_run (test_server_pressure_late);
			test_run (test_server_pressure_again);
		}

		const double stopped = test_wait_now ();

		// the ones of the pause of a handler, whose client reads a whole large response
		(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

		if (!renewal) {
			test_run (test_server_pressure_pause);
			test_run (test_server_pressure_pause_stopped);
			test_run (test_server_pressure_single);
		}

		const double paused = test_wait_now ();

		// the ones of the clients that are far away, and of a thread that sends one response after another
		(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

		test_run (test_server_pressure_next);
		test_run (test_server_pressure_kept_stream);
		test_run (test_server_pressure_kept_stream_stopped);
		test_run (test_server_pressure_far);
		test_run (test_server_pressure_far_slow);
		test_run (test_server_pressure_far_unknown);
		test_run (test_server_pressure_far_stopped);
		test_run (test_server_pressure_far_longest);
		test_run (test_server_pressure_far_untold);
		#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)
		test_run (test_server_pressure_far_closed);
		test_run (test_server_pressure_far_closed_longest);
		#endif
		test_run (test_server_pressure_far_patient);

		(void) alarm (0);

		(void) printf (
			"the parts of the group took %.0f, %.0f, %.0f and %.0f seconds, with an alarm of %u\n",
			waited - started, stopped - waited, paused - stopped, test_wait_now () - paused,
			SERVER_TEST_ALARM * test_time_scale ()
		);

		// the renewal of the send deadline, in three parts more, each one with its alarm
		(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

		test_run (test_server_renew_defaults);
		test_run (test_server_renew_whole);
		test_run (test_server_renew_off);
		test_run (test_server_renew_default);
		test_run (test_server_renew_no_reader);
		test_run (test_server_renew_slow);

		(void) alarm (0);

		(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

		test_run (test_server_renew_max);
		test_run (test_server_renew_chosen_http);
		test_run (test_server_renew_chosen_cerver);
		test_run (test_server_renew_again);
		test_run (test_server_renew_stop);

		(void) alarm (0);

		// the same with the pieces of a stream. PIECES_ONE chooses one of them: each one stops its binary when it fails
		(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

		server_tests_renew_pieces ();

		(void) alarm (0);

		(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

		test_run (test_server_renew_relief);

		(void) alarm (0);
	}

	server_test_handler_type = CERVER_HANDLER_TYPE_THREADS;

	(void) printf (
		"Skipped the tests of the send deadline with the 32 seconds of the default, "
		"that PROGRESS_ONLY runs: test_server_progress_whole, _no_reader and _large_buffer\n"
	);

	(void) printf ("Done!\n");

}

// the send deadline that is renewed, with the 32 seconds of the default: about three minutes for each handler
void http_tests_progress (void) {

	(void) printf ("Testing the HTTP send deadline with its defaults...\n");

	static const CerverHandlerType types[] = { CERVER_HANDLER_TYPE_THREADS, CERVER_HANDLER_TYPE_EVENTS };

	for (unsigned int idx = 0; idx < 2; idx++) {
		server_test_handler_type = types[idx];

		(void) printf ("%s\n", cerver_handler_type_to_string (types[idx]));

		(void) alarm (SERVER_TEST_PROGRESS_ALARM * test_time_scale ());
		test_run (test_server_progress_whole);
		(void) alarm (0);

		(void) alarm (SERVER_TEST_PROGRESS_ALARM * test_time_scale ());
		test_run (test_server_progress_no_reader);
		test_run (test_server_progress_large_buffer);
		(void) alarm (0);
	}

	server_test_handler_type = CERVER_HANDLER_TYPE_THREADS;

	(void) printf ("Done!\n");

}

// the cervers that run in a child of the process: they are the first ones, because a child that is created while a
// thread of another test still ends can not create its own with TSan
void http_tests_server_children (void) {

	(void) printf ("Testing HTTP server in a child...\n");

	(void) alarm (SERVER_TEST_ALARM);

	server_tests_children_model (CERVER_HANDLER_TYPE_THREADS);
	server_tests_children_model (CERVER_HANDLER_TYPE_EVENTS);

	(void) alarm (0);

	(void) printf ("Done!\n");

}

void http_tests_server (void) {

	(void) printf ("Testing HTTP server...\n");

	// what does not depend on how the connections are handled, or is of one model
	(void) alarm (SERVER_TEST_ALARM);

	test_run (test_server_blocking);
	test_run (test_server_reusable);
	test_run (test_server_policies_strings);
	test_run (test_server_poll);

	(void) alarm (0);

	server_tests_model (CERVER_HANDLER_TYPE_THREADS);
	server_tests_model (CERVER_HANDLER_TYPE_EVENTS);

	server_tests_events ();

	(void) printf ("Done!\n");

}
