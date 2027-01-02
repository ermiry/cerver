#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/string.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>
#include "cerver/events/internal.h"
#include <cerver/network/network.h>

#include <cerver/http/core/admin.h>
#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include "cerver/http/core/connection.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pressure.h"
#include <cerver/http/core/limits.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include "cerver/http/websockets/internal.h"
#include <cerver/http/websockets/settings.h>

#include <cerver/threads/thpool.h>

#include "../far.h"
#include "../handler.h"
#include "../test.h"
#include "http.h"

// runs a real web cerver in a thread, with a named pool of threads next to its thpool, and talks to it with
// raw sockets, to test the pools of an HTTP cerver and its health and ready routes

// what this suite pins:
// - every request ran in the only thpool of its cerver: the handlers that take long kept the threads that the
//   fast ones needed, and a pool that was full rejected or delayed the requests of every route
// - a route must run in the pool that its endpoint or one of its groups chose, with the policy and the wait of
//   that pool, and a pool that no cerver has must stop the cerver when it starts
// - the health route must be answered when every thread is busy, and the ready route must tell that a pool has
//   no place for a request

#define POOLS_PORT_BASE						((1 << 13) + (1 << 10))
#define POOLS_ADDRESS						"127.0.0.1"

#define POOLS_RESPONSE_SIZE					(1 << 12)

#define POOLS_CONNECT_RETRIES				(1 << 8)
// 2^22 ns
#define POOLS_CONNECT_INTERVAL				4194304L

// secs that a client waits for a response
#define POOLS_RECEIVE_TIMEOUT				16

// secs that a cerver has to stop
#define POOLS_STOP_TIMEOUT					(1 << 4)
#define POOLS_DRAIN_TIMEOUT					(1 << 3)

// secs of a drain that is shorter than the grace of its rejection, and the 2^28 ns that a client takes to send the
// end of its request once the teardown of the cerver started: less than the part of the drain that waits for it
#define POOLS_SHORT_DRAIN_TIMEOUT			2
#define POOLS_LATE_INTERVAL					268435456L

// secs that the test waits for a state of its cerver
#define POOLS_WAIT_TIMEOUT					(1 << 4)

#define POOLS_ALARM							512

// the threads and the queue of the thpool of the cervers of the tests
#define POOLS_THREADS						4
#define POOLS_QUEUE_SIZE					(1 << 4)

// the pool of the routes that take long: its threads, the jobs that wait for them, and both
#define POOLS_SLOW_THREADS					2
#define POOLS_SLOW_QUEUE_SIZE				2
#define POOLS_SLOW_PLACES					(POOLS_SLOW_THREADS + POOLS_SLOW_QUEUE_SIZE)

// a thpool with one thread, to fill it with a few requests
#define POOLS_SINGLE_THREADS				1
#define POOLS_SINGLE_QUEUE_SIZE				2
#define POOLS_SINGLE_PLACES					(POOLS_SINGLE_THREADS + POOLS_SINGLE_QUEUE_SIZE)

// secs that a request waits for a place in the slow pool
#define POOLS_SLOW_WAIT						1

// the values of the setters
#define POOLS_SET_QUEUE_SIZE				(1 << 3)
#define POOLS_SET_WAIT						3

// what the options of a test do with the wait of the slow pool
#define POOLS_WAIT_NOT_SET					(-1)

#define POOLS_NAME_SIZE						(1 << 6)
#define POOLS_THREAD_NAME_SIZE				(1 << 4)

// the requests of the health route in its test: a GET, a HEAD and a GET with a query
#define POOLS_HEALTH_REQUESTS				3
// the responses of the requests that a client sends in one connection
#define POOLS_KEPT_REQUESTS					3
// the bucket of a connection that ended with those requests: up to 2^2 of them
#define POOLS_KEPT_BUCKET					2
// the bucket of a connection that ended with one request
#define POOLS_SINGLE_BUCKET					0

// a response that the sockets of both sides never take whole, more than 2^20 bytes, that its thread waited for: 2^23 bytes
#define POOLS_LARGE_SIZE					(1 << 23)
// its bytes repeat after a prime, so a piece that is lost or out of its order is found
#define POOLS_LARGE_PERIOD					251
// the pieces of the stream with the same bytes
#define POOLS_LARGE_PIECE					(1 << 16)
#define POOLS_LARGE_RECEIVE_BUFFER			(1 << 16)

// what a handler writes before it stops, less than what a connection keeps, and the ns that it stops; the requests that
// wait, more than twice the threads, and the ms after its first wait in which its response does not end
#define POOLS_LATE_SIZE						(POOLS_LARGE_PIECE * 14)
#define POOLS_LATE_PAUSE					600000000L
#define POOLS_LATE_WAITING					((2 * POOLS_SLOW_THREADS) + 1)
#define POOLS_LATE_WATCHED					1500

// the clients that do not read, more than the threads of the slow pool
#define POOLS_READERS						6

// the milliseconds that the clients that do not read have, far more than the waits of the tests: only a thread that does
// not wait for them ends before that
#define POOLS_READERS_NO_TIMEOUT			(1 << 20)

// the milliseconds that a client that does not read has, in the test of its timeout
#define POOLS_READERS_SEND_TIMEOUT			2000

// the secs without requests that wait, longer than the time before a response can be judged
#define POOLS_PRESSURE_QUIET				2
// the ones in which a response that is counted would end: it is watched for two after half of one, and there are more looks
#define POOLS_PRESSURE_HELD					5

// the least bytes per second of a client, and the secs that one that reads fast stops for
#define POOLS_PRESSURE_MIN_RATE				8192
#define POOLS_PRESSURE_STOP					2

// a client that reads a little at a time: its bytes per second, less and more than the least, the milliseconds between
// two reads, and the secs in which a response ends and in which none does
#define POOLS_DRIP_SLOW						3072
#define POOLS_DRIP_ENOUGH					65536
#define POOLS_DRIP_PACE						25
#define POOLS_DRIP_SECONDS					15
#define POOLS_DRIP_HEALTHY					6
// a connection that is kept: the size of its first response, more than what a connection keeps, and the bytes of its
// socket in that one and in the next one
#define POOLS_KEPT_SIZE						(5 << 18)
#define POOLS_KEPT_SMALL_BUFFER				(1 << 13)
// the first response of two that are asked for at once, that pays for more than ten seconds
#define POOLS_BEFORE_SIZE					800000
// the same when its kernel takes it whole, the least of it that has to be there, that pays for twelve seconds, the secs
// in which a response ends after its client took it, and the milliseconds in which each one is looked at before
#define POOLS_AHEAD_SIZE					(7 << 20)
#define POOLS_AHEAD_LEAST					(3 << 18)
#define POOLS_AHEAD_SOON					8.0
#define POOLS_AHEAD_LOOKED					300000000L
#define POOLS_KEPT_BUFFER					(1 << 18)
// the least bytes per second of a client, and the ones that it takes while the thread of its first response waits and
// after that; and the secs in which the next response does not end when it takes nothing
#define POOLS_KEPT_MIN_RATE					(1 << 20)
#define POOLS_KEPT_SLOW						(1 << 15)
#define POOLS_KEPT_FAST						(3 << 20)
#define POOLS_KEPT_WATCHED					1.5
// the milliseconds in which a client knows that its connection was reset
#define POOLS_RESET_WAIT					2000

// the pause of a client that reads slowly: 2^26 ns
#define POOLS_READER_PAUSE					67108864L

// the times that a value that must not change is read
#define POOLS_READERS_LOOKS					(1 << 6)

// the requests of a pipeline whose responses are too small to be counted in the memory of the cerver, and together more
// than the sockets of both sides take
#define POOLS_SMALL_SIZE					15000
#define POOLS_SMALL_REQUESTS				(1 << 9)

static const char *pools_large_name = { "/tmp/cerver-test-pools-large.bin" };
static const char *pools_large_other = { "/tmp/cerver-test-pools-other.bin" };

static const char *pools_cerver_name = { "pools" };
static const char *pools_slow_name = { "slow" };
static const char *pools_fast_name = { "fast" };
static const char *pools_missing_name = { "missing" };
static const char *pools_long_name = { "a-name-that-is-longer-than-a-pool-can-have" };
static const char *pools_words_name = { "two words" };

// the threads of a thpool are named after it
static const char *pools_default_thread = { "thpool-pools-" };
static const char *pools_slow_thread = { "thpool-slow-" };

static const char *pools_health_route = { "/health" };
static const char *pools_ready_route = { "/ready" };

static const char *pools_status_ok = { "HTTP/1.1 200" };
static const char *pools_status_not_found = { "HTTP/1.1 404" };
static const char *pools_status_unavailable = { "HTTP/1.1 503" };

static const char *pools_header_end = { "\r\n\r\n" };

static const char *pools_status_switching = { "HTTP/1.1 101" };

// the upgrade of a WebSocket that its client never closes, with the key of the example of the RFC 6455
static const char *pools_socket_request = {
	"GET /pools/socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
};

// a WebSocket that tells nothing
static const CerverHttpWebSocketHandlers pools_socket_handlers = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	NULL
};

// the upgrade of a WebSocket of the slow pool: its handlers are jobs of that pool
static const char *pools_slow_socket_request = {
	"GET /pools/slow/socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
};

// the messages that the test sends through that WebSocket, a text of one byte each
#define POOLS_SOCKET_MESSAGES				3
#define POOLS_SOCKET_FIRST					'1'

// a frame of a client with one byte: a final text, masked with a key of zeros that leaves its payload as it is
#define POOLS_SOCKET_FRAME_SIZE				7
#define POOLS_SOCKET_FRAME_TEXT				0x81
#define POOLS_SOCKET_FRAME_MASKED_ONE		0x81
#define POOLS_SOCKET_FRAME_PAYLOAD			6

// the seconds that a request waits for a place in the test of the WebSocket: longer than the test
#define POOLS_SOCKET_WAIT					(1 << 6)

// the messages that the handlers of the slow WebSocket got, in their order
static char pools_socket_received[POOLS_SOCKET_MESSAGES] = { 0 };
static unsigned int pools_socket_messages = 0;

static void pools_slow_socket_message (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) web_socket;
	(void) type;

	// the handlers of a connection never run at the same time
	const unsigned int position = __atomic_load_n (&pools_socket_messages, __ATOMIC_SEQ_CST);
	if (size && (position < POOLS_SOCKET_MESSAGES)) pools_socket_received[position] = ((const char *) data)[0];

	test_counter_add (&pools_socket_messages);

}

static const CerverHttpWebSocketHandlers pools_slow_socket_handlers = {
	NULL, NULL, pools_slow_socket_message, NULL, NULL, NULL, NULL, NULL,
	NULL
};
static const char *pools_retry_after = { "Retry-After: 1\r\n" };
static const char *pools_valid_authorization = { "valid" };

static const char *pools_ok_request = {
	"GET /pools/ok HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_block_request = {
	"GET /pools/block HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_slow_ok_request = {
	"GET /pools/slow/ok HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_slow_block_request = {
	"GET /pools/slow/block HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_slow_block_head_request = {
	"HEAD /pools/slow/block HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_slow_fast_request = {
	"GET /pools/slow/fast HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_slow_private_request = {
	"GET /pools/slow/private HTTP/1.1\r\nHost: localhost\r\nAuthorization: valid\r\nConnection: close\r\n\r\n"
};

static const char *pools_large_request = {
	"GET /pools/slow/large HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_held_request = {
	"GET /pools/slow/held HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_large_file_request = {
	"GET /pools/slow/file HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_large_video_request = {
	"GET /pools/slow/video HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_late_request = {
	"GET /pools/slow/late HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

// the handlers of the late route that went on
static unsigned int pools_late_resumed = 0;

static const char *pools_large_stream_request = {
	"GET /pools/slow/stream HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

// two responses of a connection that is kept, a small one and a large one, and the end of both
static const char *pools_kept_request = { "GET /pools/slow/kept HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static const char *pools_kept_next_request = { "GET /pools/slow/next HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static const char *pools_before_request = {
	"GET /pools/slow/before HTTP/1.1\r\nHost: localhost\r\n\r\nGET /pools/slow/after HTTP/1.1\r\nHost: localhost\r\n\r\n"
};
static const char *pools_piece_request = { "GET /pools/slow/piece HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static const char *pools_ahead_request = {
	"GET /pools/slow/ahead HTTP/1.1\r\nHost: localhost\r\n\r\nGET /pools/slow/after HTTP/1.1\r\nHost: localhost\r\n\r\n"
};
static const char *pools_kept_end = { "0\r\n\r\n" };

// a large response, and the ones of the requests that follow it in its connection
static const char *pools_large_pipeline = {
	"GET /pools/slow/large HTTP/1.1\r\nHost: localhost\r\n\r\n"
	"GET /pools/slow/file HTTP/1.1\r\nHost: localhost\r\n\r\n"
	"GET /pools/slow/ok HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_small_request = { "GET /pools/slow/small HTTP/1.1\r\nHost: localhost\r\n\r\n" };

static const char *pools_old_request = {
	"GET /old HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_health_request = {
	"GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_health_head_request = {
	"HEAD /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_health_query_request = {
	"GET /health?check=1 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_health_post_request = {
	"POST /health HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
};

static const char *pools_health_slash_request = {
	"GET /health/ HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

// two requests of a connection that is kept and the one that closes it
static const char *pools_health_kept_requests = {
	"GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n"
	"GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n"
	"GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *pools_ready_request = {
	"GET /ready HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

// the requests of one connection that is kept: a route of the slow pool, one of the default pool
// and the first one again, each one answered with the name of its thread
static const char *pools_kept_requests = {
	"GET /pools/slow/thread HTTP/1.1\r\nHost: localhost\r\n\r\n"
	"GET /pools/thread HTTP/1.1\r\nHost: localhost\r\n\r\n"
	"GET /pools/slow/thread HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

// the requests of a connection that is kept, sent one after the response of the other, each one answered
// with the name of its thread
static const char *pools_slow_thread_request = { "GET /pools/slow/thread HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static const char *pools_thread_request = { "GET /pools/thread HTTP/1.1\r\nHost: localhost\r\n\r\n" };

// how the name of every thread of a pool starts
static const char *pools_thread_prefix = { "thpool-" };

// a request of the ready route in two pieces: the cerver is asked to stop between them
static const char *pools_ready_start = { "GET /ready HTTP/1.1\r\nHost: local" };
static const char *pools_ready_end = { "host\r\nConnection: close\r\n\r\n" };

// a request in two pieces: the cerver starts its drain between them
static const char *pools_ok_start = { "GET /pools/ok HTTP/1.1\r\nHost: local" };
static const char *pools_ok_end = { "host\r\nConnection: close\r\n\r\n" };

static unsigned int pools_port = POOLS_PORT_BASE;

#pragma region gate

// keeps the block requests working until it is opened
static pthread_mutex_t pools_gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pools_gate_cond = PTHREAD_COND_INITIALIZER;
static bool pools_gate_is_open = false;
static unsigned int pools_gate_waiting = 0;

// the handlers that the gate lets through while it is closed, one for each
static unsigned int pools_gate_passes = 0;

static void pools_gate_reset (void) {

	(void) pthread_mutex_lock (&pools_gate_mutex);
	pools_gate_is_open = false;
	pools_gate_waiting = 0;
	pools_gate_passes = 0;
	(void) pthread_mutex_unlock (&pools_gate_mutex);

}

// one of the handlers that wait goes on, the others still wait
static void pools_gate_pass (void) {

	(void) pthread_mutex_lock (&pools_gate_mutex);
	pools_gate_passes += 1;
	(void) pthread_cond_broadcast (&pools_gate_cond);
	(void) pthread_mutex_unlock (&pools_gate_mutex);

}

static void pools_gate_open (void) {

	(void) pthread_mutex_lock (&pools_gate_mutex);
	pools_gate_is_open = true;
	(void) pthread_cond_broadcast (&pools_gate_cond);
	(void) pthread_mutex_unlock (&pools_gate_mutex);

}

static unsigned int pools_gate_count (void) {

	(void) pthread_mutex_lock (&pools_gate_mutex);
	const unsigned int waiting = pools_gate_waiting;
	(void) pthread_mutex_unlock (&pools_gate_mutex);

	return waiting;

}

static void pools_pause (void) {

	struct timespec interval = { 0, POOLS_CONNECT_INTERVAL };
	(void) nanosleep (&interval, NULL);

}

// waits until the block requests are working
static void pools_gate_wait_for (const unsigned int waiting) {

	const double deadline = test_wait_now () + (double) (POOLS_WAIT_TIMEOUT * test_time_scale ());
	while ((pools_gate_count () < waiting) && (test_wait_now () < deadline)) pools_pause ();

	test_check_unsigned_eq (pools_gate_count (), waiting, NULL);

}

#pragma endregion

#pragma region routes

// the requests that the ok routes handled, added by the threads of the cervers
static unsigned int pools_handled = 0;

// the names of the threads that ran the last handler and the last authentication
static pthread_mutex_t pools_threads_mutex = PTHREAD_MUTEX_INITIALIZER;
static char pools_handler_thread[POOLS_THREAD_NAME_SIZE] = { 0 };
static char pools_authentication_thread[POOLS_THREAD_NAME_SIZE] = { 0 };

static void pools_thread_save (char *name) {

	(void) pthread_mutex_lock (&pools_threads_mutex);
	(void) pthread_getname_np (pthread_self (), name, POOLS_THREAD_NAME_SIZE);
	(void) pthread_mutex_unlock (&pools_threads_mutex);

}

static void pools_thread_reset (void) {

	(void) pthread_mutex_lock (&pools_threads_mutex);
	(void) memset (pools_handler_thread, 0, POOLS_THREAD_NAME_SIZE);
	(void) memset (pools_authentication_thread, 0, POOLS_THREAD_NAME_SIZE);
	(void) pthread_mutex_unlock (&pools_threads_mutex);

}

static void pools_thread_expect (const char *name, const char *prefix) {

	char saved[POOLS_THREAD_NAME_SIZE] = { 0 };

	(void) pthread_mutex_lock (&pools_threads_mutex);
	(void) memcpy (saved, name, POOLS_THREAD_NAME_SIZE);
	(void) pthread_mutex_unlock (&pools_threads_mutex);

	if (strncmp (saved, prefix, strlen (prefix))) {
		(void) fprintf (stderr, "the thread \"%s\" is not one of \"%s\"\n", saved, prefix);
	}

	test_check_int_eq (strncmp (saved, prefix, strlen (prefix)), 0, NULL);

}

// answers and tells which thread did it
static void pools_ok_handler (CerverHttpContext *context) {

	pools_thread_save (pools_handler_thread);

	test_counter_add (&pools_handled);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

// answers with the name of the thread that handles the request
static void pools_thread_handler (CerverHttpContext *context) {

	char name[POOLS_THREAD_NAME_SIZE] = { 0 };
	(void) pthread_getname_np (pthread_self (), name, POOLS_THREAD_NAME_SIZE);

	(void) cerver_http_response_send_text (context, name, strlen (name));

}

// answers when the gate is opened
static void pools_block_handler (CerverHttpContext *context) {

	(void) pthread_mutex_lock (&pools_gate_mutex);
	pools_gate_waiting += 1;
	while (!pools_gate_is_open && !pools_gate_passes) (void) pthread_cond_wait (&pools_gate_cond, &pools_gate_mutex);
	if (!pools_gate_is_open) pools_gate_passes -= 1;
	(void) pthread_mutex_unlock (&pools_gate_mutex);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

// the requests whose responses were deferred, for the threads of the test that send them; the ones that were deferred, and
// the responses that failed
static CerverHttpContext *pools_held_contexts[POOLS_SLOW_THREADS] = { NULL };
static unsigned int pools_held_started = 0;
static unsigned int pools_held_failed = 0;
// the bytes of each piece of its stream
static size_t pools_held_piece = POOLS_LARGE_PIECE;
// when its stream failed
static double pools_held_end = 0;

static void pools_held_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);

	const unsigned int idx = __atomic_fetch_add (&pools_held_started, 1, __ATOMIC_SEQ_CST);
	if (idx < POOLS_SLOW_THREADS) __atomic_store_n (&pools_held_contexts[idx], context, __ATOMIC_SEQ_CST);

}

static char *pools_large_create (void) {

	char *large = (char *) malloc (POOLS_LARGE_SIZE);
	test_check_ptr (large);

	for (size_t idx = 0; idx < POOLS_LARGE_SIZE; idx++) large[idx] = (char) (idx % POOLS_LARGE_PERIOD);

	return large;

}

static void pools_large_handler (CerverHttpContext *context) {

	char *large = pools_large_create ();

	(void) cerver_http_response_send_text (context, large, POOLS_LARGE_SIZE);

	free (large);

}

static void pools_small_handler (CerverHttpContext *context) {

	char *large = pools_large_create ();

	(void) cerver_http_response_send_text (context, large, POOLS_SMALL_SIZE);

	free (large);

}

static void pools_large_file_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_file (context, pools_large_name);

}

static void pools_large_video_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_video (context, pools_large_name);

}

static void pools_stream_send (CerverHttpContext *context, const size_t size) {

	char *large = pools_large_create ();

	u8 failed = cerver_http_response_stream_begin (context);
	for (size_t sent = 0; !failed && (sent < size); sent += POOLS_LARGE_PIECE) {
		failed = cerver_http_response_stream_write (context, large + sent, POOLS_LARGE_PIECE);
	}

	(void) cerver_http_response_stream_end (context);

	free (large);

}

static void pools_large_stream_handler (CerverHttpContext *context) { pools_stream_send (context, POOLS_LARGE_SIZE); }

static void pools_kept_send (CerverHttpContext *context, const size_t size, const int buffer) {

	(void) setsockopt (cerver_http_context_socket (context), SOL_SOCKET, SO_SNDBUF, &buffer, sizeof (int));

	pools_stream_send (context, size);

}

// its loop sends it, and what the kernel does not take stays in the connection when the next request is read
static void pools_ahead_handler (CerverHttpContext *context) {

	char *large = pools_large_create ();
	(void) cerver_http_response_send_text (context, large, POOLS_AHEAD_SIZE);
	free (large);

}

// less than what a connection keeps, in a socket that takes little of it: most of it is still there when the next request
// of the same connection is read
static void pools_before_handler (CerverHttpContext *context) {

	const int buffer = POOLS_KEPT_SMALL_BUFFER;
	(void) setsockopt (cerver_http_context_socket (context), SOL_SOCKET, SO_SNDBUF, &buffer, sizeof (int));

	char *large = pools_large_create ();
	(void) cerver_http_response_send_text (context, large, POOLS_BEFORE_SIZE);
	free (large);

}

// what the kernel has of the response before, when the handler of the next one starts
static int pools_after_queued = 0;

static void pools_after_handler (CerverHttpContext *context) {

	int queued = 0;
	(void) ioctl (cerver_http_context_socket (context), TIOCOUTQ, &queued);
	__atomic_store_n (&pools_after_queued, queued, __ATOMIC_SEQ_CST);

	(void) pthread_mutex_lock (&pools_gate_mutex);
	pools_gate_waiting += 1;
	while (!pools_gate_is_open) (void) pthread_cond_wait (&pools_gate_cond, &pools_gate_mutex);
	(void) pthread_mutex_unlock (&pools_gate_mutex);

	pools_stream_send (context, POOLS_LARGE_SIZE);

}

// its thread sends the body of a response that was deferred, and that another thread started
static void pools_piece_handler (CerverHttpContext *context) {

	CerverHttpContext *held = __atomic_load_n (&pools_held_contexts[0], __ATOMIC_SEQ_CST);

	char *large = pools_large_create ();

	u8 failed = 0;
	const size_t piece = __atomic_load_n (&pools_held_piece, __ATOMIC_SEQ_CST);
	for (size_t sent = 0; !failed && (sent < POOLS_LARGE_SIZE); sent += piece) {
		failed = cerver_http_response_stream_write (held, large + sent, piece);
	}

	if (failed) {
		pools_held_end = test_wait_now ();
		test_counter_add (&pools_held_failed);
	}

	free (large);

	(void) cerver_http_response_stream_end (held);
	(void) cerver_http_context_complete (held);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

// little of it fits in its socket, so its thread waits for its client from the start
static void pools_kept_handler (CerverHttpContext *context) {

	pools_kept_send (context, POOLS_KEPT_SIZE, POOLS_KEPT_SMALL_BUFFER);

}

static void pools_kept_next_handler (CerverHttpContext *context) {

	pools_kept_send (context, POOLS_LARGE_SIZE, POOLS_KEPT_BUFFER);

}

// writes less than what a connection keeps, stops for a moment, and writes the rest: its first wait is after that
static void pools_late_handler (CerverHttpContext *context) {

	char *large = pools_large_create ();

	u8 failed = cerver_http_response_stream_begin (context);
	for (size_t sent = 0; !failed && (sent < POOLS_LARGE_SIZE); sent += POOLS_LARGE_PIECE) {
		if (sent == POOLS_LATE_SIZE) {
			const struct timespec pause = { 0, POOLS_LATE_PAUSE };
			(void) nanosleep (&pause, NULL);

			test_counter_add (&pools_late_resumed);
		}

		failed = cerver_http_response_stream_write (context, large + sent, POOLS_LARGE_PIECE);
	}

	(void) cerver_http_response_stream_end (context);

	free (large);

}

// only with the valid authorization, and tells which thread checked it
static unsigned int pools_authentication_handler (CerverHttpContext *context) {

	pools_thread_save (pools_authentication_thread);

	const CerverHttpView authorization = cerver_http_request_header (context, HTTP_HEADER_AUTHORIZATION);

	return cerver_http_view_equals (authorization, pools_valid_authorization) ? 0 : 1;

}

// GET /pools/ok and /pools/block in the thpool of the cerver;
// the group /pools/slow in the slow pool, with an endpoint that goes back to the default one;
// GET /old, the root endpoint of a top level group, in the slow pool
static void pools_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "pools");
	test_check_ptr (group);

	test_check_ptr (cerver_http_group_get (group, "ok", pools_ok_handler));
	test_check_ptr (cerver_http_group_get (group, "block", pools_block_handler));
	test_check_ptr (cerver_http_group_get (group, "thread", pools_thread_handler));
	test_check_ptr (cerver_http_group_web_socket_add (group, "socket", &pools_socket_handlers));

	CerverHttpGroup *slow = cerver_http_group_subgroup_add (group, "slow");
	test_check_ptr (slow);
	cerver_http_group_set_pool (slow, pools_slow_name);

	test_check_ptr (cerver_http_group_get (slow, "ok", pools_ok_handler));
	test_check_ptr (cerver_http_group_get (slow, "block", pools_block_handler));
	test_check_ptr (cerver_http_group_get (slow, "thread", pools_thread_handler));
	test_check_ptr (cerver_http_group_get (slow, "held", pools_held_handler));
	test_check_ptr (cerver_http_group_get (slow, "large", pools_large_handler));
	test_check_ptr (cerver_http_group_get (slow, "small", pools_small_handler));
	test_check_ptr (cerver_http_group_get (slow, "file", pools_large_file_handler));
	test_check_ptr (cerver_http_group_get (slow, "video", pools_large_video_handler));
	test_check_ptr (cerver_http_group_get (slow, "stream", pools_large_stream_handler));
	test_check_ptr (cerver_http_group_get (slow, "late", pools_late_handler));
	test_check_ptr (cerver_http_group_get (slow, "kept", pools_kept_handler));
	test_check_ptr (cerver_http_group_get (slow, "next", pools_kept_next_handler));

	// its loop handles it, and goes on with the next request of its connection before the response left
	CerverHttpEndpoint *before_endpoint = cerver_http_group_get (slow, "before", pools_before_handler);
	test_check_ptr (before_endpoint);
	cerver_http_endpoint_set_pool (before_endpoint, HTTP_POOL_LOOP_NAME);

	CerverHttpEndpoint *ahead_endpoint = cerver_http_group_get (slow, "ahead", pools_ahead_handler);
	test_check_ptr (ahead_endpoint);
	cerver_http_endpoint_set_pool (ahead_endpoint, HTTP_POOL_LOOP_NAME);

	test_check_ptr (cerver_http_group_get (slow, "after", pools_after_handler));
	test_check_ptr (cerver_http_group_get (slow, "piece", pools_piece_handler));
	test_check_ptr (cerver_http_group_web_socket_add (slow, "socket", &pools_slow_socket_handlers));

	CerverHttpEndpoint *fast_endpoint = cerver_http_group_get (slow, "fast", pools_ok_handler);
	test_check_ptr (fast_endpoint);
	cerver_http_endpoint_set_pool (fast_endpoint, NULL);

	CerverHttpEndpoint *private_endpoint = cerver_http_group_get (slow, "private", pools_ok_handler);
	test_check_ptr (private_endpoint);
	cerver_http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (private_endpoint, pools_authentication_handler);

	CerverHttpGroup *old = cerver_http_group_create (http_cerver, "/old");
	test_check_ptr (old);

	CerverHttpEndpoint *old_endpoint = cerver_http_group_root_add (old, REQUEST_METHOD_GET, pools_ok_handler);
	test_check_ptr (old_endpoint);
	cerver_http_endpoint_set_pool (old_endpoint, pools_slow_name);

}

#pragma endregion

#pragma region server

typedef struct PoolsOptions {

	// the thpool of the cerver, 0 for POOLS_THREADS and POOLS_QUEUE_SIZE
	unsigned int threads;
	unsigned int queue_size;

	// CERVER_OVERLOAD_POLICY_NONE keeps the default one
	CerverOverloadPolicy policy;

	// the slow pool, 0 for POOLS_SLOW_THREADS and POOLS_SLOW_QUEUE_SIZE
	unsigned int slow_threads;
	unsigned int slow_queue_size;

	// CERVER_OVERLOAD_POLICY_NONE does not set it: the pool uses the one of its cerver
	CerverOverloadPolicy slow_policy;

	// secs, POOLS_WAIT_NOT_SET does not set it
	int slow_wait;

	// CERVER_DRAIN_POLICY_NONE keeps the default one
	CerverDrainPolicy drain_policy;

	// the event loops of the cerver, 0 keeps the ones of the run of the tests
	unsigned int io_threads;

	// the milliseconds that the clients have to read their responses, 0 keeps the default ones
	unsigned int send_timeout;

	// the bytes of the responses that are not read, 0 keeps the default ones
	size_t max_output_memory;

	// the secs of the send timeout that nobody chose, 0 keeps the default ones
	u32 default_send_timeout;

	// the secs of the send timeout that is chosen for the cerver, 0 does not choose one
	u32 chosen_send_timeout;

	// the milliseconds that the requests have, 0 keeps the default ones
	unsigned int request_timeout;

} PoolsOptions;

typedef struct PoolsServer {

	Cerver *cerver;
	CerverHttp *http_cerver;
	HttpPool *slow;
	u16 port;

	pthread_t thread;

} PoolsServer;

static PoolsOptions pools_options_default (void) {

	PoolsOptions options = {
		0, 0, CERVER_OVERLOAD_POLICY_NONE,
		0, 0, CERVER_OVERLOAD_POLICY_NONE, POOLS_WAIT_NOT_SET,
		CERVER_DRAIN_POLICY_NONE,
		0,
		0, 0, 0, 0, 0
	};

	return options;

}

static void *pools_server_thread (void *server_ptr) {

	PoolsServer *server = (PoolsServer *) server_ptr;

	test_check_start (cerver_start (server->cerver));

	return NULL;

}

static Cerver *pools_cerver_create (const PoolsOptions *options) {

	Cerver *cerver = cerver_create_web (pools_cerver_name, (u16) pools_port++, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	if (options->io_threads) cerver_set_io_threads (cerver, options->io_threads);
	cerver_set_reusable_address_flags (cerver, true);

	cerver_set_thpool_n_threads (cerver, (u16) (options->threads ? options->threads : POOLS_THREADS));
	cerver_set_thpool_queue_size (cerver, options->queue_size ? options->queue_size : POOLS_QUEUE_SIZE);
	cerver_set_drain_timeout (cerver, POOLS_DRAIN_TIMEOUT);

	// without its setter: nobody chose it
	if (options->default_send_timeout) cerver->send_timeout = options->default_send_timeout;

	if (options->policy != CERVER_OVERLOAD_POLICY_NONE) cerver_set_overload_policy (cerver, options->policy);

	if (options->drain_policy != CERVER_DRAIN_POLICY_NONE) cerver_set_drain_policy (cerver, options->drain_policy);

	return cerver;

}

static HttpPool *pools_slow_create (CerverHttp *http_cerver, const PoolsOptions *options) {

	HttpPool *slow = cerver_http_pool_create (
		http_cerver, pools_slow_name, options->slow_threads ? options->slow_threads : POOLS_SLOW_THREADS
	);

	test_check_ptr (slow);

	cerver_http_pool_set_queue_size (slow, options->slow_queue_size ? options->slow_queue_size : POOLS_SLOW_QUEUE_SIZE);

	if (options->slow_policy != CERVER_OVERLOAD_POLICY_NONE) {
		cerver_http_pool_set_overload_policy (slow, options->slow_policy);
	}

	if (options->slow_wait != POOLS_WAIT_NOT_SET) {
		cerver_http_pool_set_wait_timeout (slow, (unsigned int) options->slow_wait);
	}

	return slow;

}

static int pools_connect (const u16 port);

// waits until the cerver is listening and one of its threads handled a complete request
static void pools_server_ready (const PoolsServer *server) {

	const unsigned int handled = __atomic_load_n (&pools_handled, __ATOMIC_SEQ_CST);

	const int fd = pools_connect (server->port);

	const size_t length = strlen (pools_ok_request);
	test_check (send (fd, pools_ok_request, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	char response[POOLS_RESPONSE_SIZE];
	while (recv (fd, response, sizeof (response), 0) > 0);

	(void) close (fd);

	test_check_unsigned_gt (test_wait_counter (&pools_handled, handled + 1, TEST_WAIT_SECONDS), handled);

}

static PoolsServer *pools_server_start (const PoolsOptions *options) {

	PoolsServer *server = (PoolsServer *) calloc (1, sizeof (PoolsServer));
	test_check_ptr (server);

	Cerver *cerver = pools_cerver_create (options);

	CerverHttp *http_cerver = cerver_http_get (cerver);

	// the handlers that did not choose a pool run in the thpool of the cerver, the default pool of these tests:
	// the block routes wait, and the tests count the jobs of each pool
	(void) cerver_http_set_handlers_pool (http_cerver, HTTP_POOL_DEFAULT_NAME);

	// a path without a route is answered with 404 by cerver
	cerver_http_set_not_found_handler (http_cerver);

	cerver_http_set_health_route (http_cerver, pools_health_route);
	cerver_http_set_ready_route (http_cerver, pools_ready_route);

	if (options->send_timeout) {
		cerver_http_set_send_timeout_milliseconds (http_cerver, options->send_timeout * (unsigned int) test_time_scale ());
	}

	if (options->chosen_send_timeout) {
		cerver_set_send_timeout (cerver, options->chosen_send_timeout * (u32) test_time_scale ());
	}

	if (options->request_timeout) {
		cerver_http_set_request_timeout_milliseconds (
			http_cerver, options->request_timeout * (unsigned int) test_time_scale ()
		);
	}

	if (options->max_output_memory) cerver_http_set_max_output_memory (http_cerver, options->max_output_memory);

	server->cerver = cerver;
	server->http_cerver = http_cerver;
	server->slow = pools_slow_create (http_cerver, options);
	server->port = (u16) (pools_port - 1);

	pools_routes (http_cerver);

	test_check_int_eq (pthread_create (&server->thread, NULL, pools_server_thread, server), 0, NULL);

	pools_server_ready (server);

	return server;

}

// cerver_start () must return in time after it was asked to stop
static void pools_server_join (PoolsServer *server) {

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (POOLS_STOP_TIMEOUT * test_time_scale ());

	const int result = pthread_timedjoin_np (server->thread, NULL, &deadline);
	if (result) (void) fprintf (stderr, "the cerver in port %u did not stop\n", (unsigned int) server->port);
	test_check_int_eq (result, 0, NULL);

}

static void pools_server_end (PoolsServer *server) {

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

static void pools_server_stop (PoolsServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	pools_server_join (server);

	pools_server_end (server);

}

static unsigned int pools_slow_queued (const PoolsServer *server) {

	return thpool_get_queued (server->slow->thpool);

}

static unsigned int pools_slow_parked (const PoolsServer *server) {

	return event_loop_group_lane_parked (server->cerver, server->slow->index);

}

static unsigned int pools_default_queued (const PoolsServer *server) {

	return thpool_get_queued (server->cerver->thpool);

}

static unsigned int pools_ready (const PoolsServer *server) {

	return cerver_http_is_ready (server->http_cerver) ? 1 : 0;

}

// the connections that the event loops of the cerver have
static unsigned int pools_loop_connections (const PoolsServer *server) {

	return event_loop_group_connections (server->cerver);

}

// the requests of the connections of the cerver that ended: the last thing that is counted of each one
static unsigned int pools_connection_requests (const PoolsServer *server) {

	return (unsigned int) CERVER_STATS_GET (server->http_cerver->n_connection_requests);

}

static unsigned int pools_completed (Thpool *thpool) {

	ThpoolStats stats;
	thpool_get_stats (thpool, &stats);

	return (unsigned int) stats.completed_jobs;

}

// the jobs that the threads of the slow pool finished, their time is counted with them
static unsigned int pools_slow_completed (const PoolsServer *server) {

	return pools_completed (server->slow->thpool);

}

static unsigned int pools_default_completed (const PoolsServer *server) {

	return pools_completed (server->cerver->thpool);

}

// waits until a value of the cerver is the expected one
static void pools_server_wait (
	const PoolsServer *server, unsigned int (*value) (const PoolsServer *), const unsigned int expected
) {

	const double deadline = test_wait_now () + (double) (POOLS_WAIT_TIMEOUT * test_time_scale ());
	while ((value (server) != expected) && (test_wait_now () < deadline)) pools_pause ();

	test_check_unsigned_eq (value (server), expected, NULL);

}

#pragma endregion

#pragma region client

static int pools_connect_once (const u16 port) {

	int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, "socket () failed");

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	(void) inet_pton (AF_INET, POOLS_ADDRESS, &address.sin_addr);

	if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
		(void) close (fd);
		fd = -1;
	}

	return fd;

}

static int pools_connect (const u16 port) {

	int fd = -1;
	for (unsigned int i = 0; (i < POOLS_CONNECT_RETRIES) && (fd < 0); i++) {
		fd = pools_connect_once (port);

		if (fd < 0) pools_pause ();
	}

	test_check (fd > -1, "failed to connect to the test cerver");

	(void) sock_set_timeout (fd, POOLS_RECEIVE_TIMEOUT);

	return fd;

}

// starts a request, its response is read later
static int pools_send (const PoolsServer *server, const char *request) {

	const int fd = pools_connect (server->port);

	const size_t length = strlen (request);
	test_check (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	return fd;

}

// reads everything that the cerver sends until it closes the connection, and closes it
static void pools_receive (const int fd, char *response) {

	size_t length = 0;

	ssize_t received = 0;
	while (
		(length < (POOLS_RESPONSE_SIZE - 1))
		&& ((received = recv (fd, response + length, POOLS_RESPONSE_SIZE - 1 - length, 0)) > 0)
	) {
		length += (size_t) received;
	}

	response[length] = '\0';

	(void) close (fd);

}

static void pools_request (const PoolsServer *server, const char *request, char *response) {

	pools_receive (pools_send (server, request), response);

}

static void pools_expect_status (const char *response, const char *status) {

	if (strncmp (response, status, strlen (status))) {
		(void) fprintf (stderr, "expected \"%s\", the response is:\n%s\n", status, response);
	}

	test_check_int_eq (strncmp (response, status, strlen (status)), 0, NULL);

}

// sends a request and checks the status of its response
static void pools_expect (const PoolsServer *server, const char *request, const char *status) {

	char response[POOLS_RESPONSE_SIZE];
	pools_request (server, request, response);

	pools_expect_status (response, status);

}

// reads the response of a request that was started and checks its status
static void pools_expect_answer (const int fd, const char *status) {

	char response[POOLS_RESPONSE_SIZE];
	pools_receive (fd, response);

	pools_expect_status (response, status);

}

static unsigned int pools_count (const char *response, const char *text) {

	unsigned int count = 0;

	const size_t length = strlen (text);
	for (const char *found = strstr (response, text); found; found = strstr (found + length, text)) count += 1;

	return count;

}

// the metrics of the cerver have a line, or they do not have it
static void pools_metrics_expect (const PoolsServer *server, const char *line, const bool expected) {

	String *metrics = cerver_http_metrics_generate (server->http_cerver);
	test_check_ptr (metrics);

	const bool found = (strstr (metrics->str, line) != NULL);
	if (found != expected) {
		(void) fprintf (stderr, "\"%s\" %s in the metrics:\n%s\n", line, found ? "is" : "is not", metrics->str);
	}

	test_check_bool_eq (found, expected, NULL);

	str_delete (metrics);

}

// the stats of the admin routes have a text
static void pools_admin_expect (const PoolsServer *server, const char *text) {

	char *stats = cerver_http_admin_generate_routes_stats_json (server->http_cerver);
	test_check_ptr (stats);

	const bool found = (strstr (stats, text) != NULL);
	if (!found) (void) fprintf (stderr, "\"%s\" is not in the stats:\n%s\n", text, stats);

	test_check (found, "the stats of the admin routes do not have the expected text");

	free (stats);

}

// the requests that fill the threads of the slow pool: they work until the gate is opened
static void pools_slow_fill_threads (const PoolsServer *server, int *fds, const unsigned int threads) {

	for (unsigned int idx = 0; idx < threads; idx++) {
		fds[idx] = pools_send (server, pools_slow_block_request);
	}

	pools_gate_wait_for (threads);

}

// the requests that fill the queue of the slow pool behind the ones that work
static void pools_slow_fill_queue (const PoolsServer *server, int *fds, const unsigned int queued) {

	for (unsigned int idx = 0; idx < queued; idx++) {
		fds[idx] = pools_send (server, pools_slow_block_request);
	}

	pools_server_wait (server, pools_slow_queued, queued);

}

#pragma endregion

#pragma region tests

static void pools_none_handler (CerverHttpContext *context) {

	(void) context;

}

static Cerver *pools_cerver_plain (void) {

	Cerver *cerver = cerver_create_web (pools_cerver_name, (u16) pools_port++, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	return cerver;

}

// a cerver has its default pool, and the pools that are created with a name that no other has
static void test_pools_create (void) {

	Cerver *cerver = pools_cerver_plain ();
	CerverHttp *http_cerver = cerver_http_get (cerver);

	const HttpPool *default_pool = cerver_http_pool_get_with_name (http_cerver, HTTP_POOL_DEFAULT_NAME);
	test_check_ptr (default_pool);
	test_check_str_eq (cerver_http_pool_get_name (default_pool), HTTP_POOL_DEFAULT_NAME, NULL);
	test_check_unsigned_eq (default_pool->index, 0, NULL);
	test_check_unsigned_eq (http_cerver->n_pools, 1, NULL);

	test_check_null_ptr (cerver_http_pool_create (NULL, pools_slow_name, POOLS_SLOW_THREADS));
	test_check_null_ptr (cerver_http_pool_create (http_cerver, NULL, POOLS_SLOW_THREADS));
	test_check_null_ptr (cerver_http_pool_create (http_cerver, pools_slow_name, 0));
	test_check_null_ptr (cerver_http_pool_create (http_cerver, "", POOLS_SLOW_THREADS));
	test_check_null_ptr (cerver_http_pool_create (http_cerver, pools_words_name, POOLS_SLOW_THREADS));
	test_check_null_ptr (cerver_http_pool_create (http_cerver, pools_long_name, POOLS_SLOW_THREADS));
	test_check_null_ptr (cerver_http_pool_create (http_cerver, HTTP_POOL_DEFAULT_NAME, POOLS_SLOW_THREADS));
	test_check_unsigned_eq (http_cerver->n_pools, 1, NULL);

	HttpPool *slow = cerver_http_pool_create (http_cerver, pools_slow_name, POOLS_SLOW_THREADS);
	test_check_ptr (slow);
	test_check_ptr_eq (cerver_http_pool_get_with_name (http_cerver, pools_slow_name), slow);
	test_check_str_eq (cerver_http_pool_get_name (slow), pools_slow_name, NULL);
	test_check_unsigned_eq (slow->index, 1, NULL);
	test_check_unsigned_eq (slow->n_threads, POOLS_SLOW_THREADS, NULL);

	// a name has one pool
	test_check_null_ptr (cerver_http_pool_create (http_cerver, pools_slow_name, POOLS_SLOW_THREADS));

	test_check_null_ptr (cerver_http_pool_get_with_name (http_cerver, pools_missing_name));
	test_check_null_ptr (cerver_http_pool_get_with_name (http_cerver, NULL));
	test_check_null_ptr (cerver_http_pool_get_with_name (NULL, pools_slow_name));
	test_check_null_ptr (cerver_http_pool_get_name (NULL));

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// a pool uses the policy and the wait of its cerver until its own are set
static void test_pools_setters (void) {

	Cerver *cerver = pools_cerver_plain ();
	CerverHttp *http_cerver = cerver_http_get (cerver);

	cerver_set_overload_policy (cerver, CERVER_OVERLOAD_POLICY_WAIT);
	cerver_set_overload_wait_timeout (cerver, POOLS_DRAIN_TIMEOUT);

	HttpPool *slow = cerver_http_pool_create (http_cerver, pools_slow_name, POOLS_SLOW_THREADS);
	test_check_ptr (slow);

	test_check_int_eq ((int) cerver_http_pool_overload_policy (cerver, slow), (int) CERVER_OVERLOAD_POLICY_WAIT, NULL);
	test_check_unsigned_eq (cerver_http_pool_wait_timeout (cerver, slow), POOLS_DRAIN_TIMEOUT, NULL);

	cerver_http_pool_set_queue_size (slow, POOLS_SET_QUEUE_SIZE);
	test_check_unsigned_eq (slow->queue_size, POOLS_SET_QUEUE_SIZE, NULL);

	cerver_http_pool_set_overload_policy (slow, CERVER_OVERLOAD_POLICY_REJECT);
	test_check_int_eq ((int) cerver_http_pool_overload_policy (cerver, slow), (int) CERVER_OVERLOAD_POLICY_REJECT, NULL);

	// a value that is not a policy is ignored
	cerver_http_pool_set_overload_policy (slow, CERVER_OVERLOAD_POLICY_MAX);
	cerver_http_pool_set_overload_policy (slow, CERVER_OVERLOAD_POLICY_NONE);
	test_check_int_eq ((int) cerver_http_pool_overload_policy (cerver, slow), (int) CERVER_OVERLOAD_POLICY_REJECT, NULL);

	cerver_http_pool_set_wait_timeout (slow, POOLS_SET_WAIT);
	test_check_unsigned_eq (cerver_http_pool_wait_timeout (cerver, slow), POOLS_SET_WAIT, NULL);

	// a wait of 0 secs is a value of the pool, not the one of its cerver
	cerver_http_pool_set_wait_timeout (slow, 0);
	test_check_unsigned_eq (cerver_http_pool_wait_timeout (cerver, slow), 0, NULL);

	// the default pool keeps the values of its cerver
	test_check_int_eq ((int) cerver_http_pool_overload_policy (cerver, NULL), (int) CERVER_OVERLOAD_POLICY_WAIT, NULL);
	test_check_unsigned_eq (cerver_http_pool_wait_timeout (cerver, NULL), POOLS_DRAIN_TIMEOUT, NULL);

	// nothing is done without a pool
	cerver_http_pool_set_queue_size (NULL, POOLS_SET_QUEUE_SIZE);
	cerver_http_pool_set_overload_policy (NULL, CERVER_OVERLOAD_POLICY_REJECT);
	cerver_http_pool_set_wait_timeout (NULL, POOLS_SET_WAIT);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// a cerver has CERVER_HTTP_POOLS_SIZE pools at most, with its default one
static void test_pools_limit (void) {

	Cerver *cerver = pools_cerver_plain ();
	CerverHttp *http_cerver = cerver_http_get (cerver);

	char name[POOLS_NAME_SIZE] = { 0 };
	for (unsigned int idx = 1; idx < CERVER_HTTP_POOLS_SIZE; idx++) {
		(void) snprintf (name, POOLS_NAME_SIZE, "pool-%u", idx);

		const HttpPool *pool = cerver_http_pool_create (http_cerver, name, POOLS_SLOW_THREADS);
		test_check_ptr (pool);
		test_check_unsigned_eq (pool->index, idx, NULL);
	}

	test_check_unsigned_eq (http_cerver->n_pools, CERVER_HTTP_POOLS_SIZE, NULL);

	test_check_null_ptr (cerver_http_pool_create (http_cerver, pools_slow_name, POOLS_SLOW_THREADS));
	test_check_unsigned_eq (http_cerver->n_pools, CERVER_HTTP_POOLS_SIZE, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// an endpoint runs in the pool that it chose, or in the one of the nearest of its groups that chose one
static void test_pools_resolve (void) {

	Cerver *cerver = pools_cerver_plain ();
	CerverHttp *http_cerver = cerver_http_get (cerver);

	const HttpPool *default_pool = cerver_http_pool_get_with_name (http_cerver, HTTP_POOL_DEFAULT_NAME);
	const HttpPool *slow = cerver_http_pool_create (http_cerver, pools_slow_name, POOLS_SLOW_THREADS);
	const HttpPool *fast = cerver_http_pool_create (http_cerver, pools_fast_name, POOLS_SLOW_THREADS);
	test_check_ptr (slow);
	test_check_ptr (fast);

	CerverHttpGroup *api = cerver_http_group_create (http_cerver, "api");
	CerverHttpGroup *work = cerver_http_group_subgroup_add (api, "work");
	CerverHttpGroup *inner = cerver_http_group_subgroup_add (work, "inner");
	test_check_ptr (inner);

	cerver_http_group_set_pool (work, pools_slow_name);

	const CerverHttpEndpoint *plain_endpoint = cerver_http_group_get (api, "plain", pools_none_handler);
	const CerverHttpEndpoint *work_endpoint = cerver_http_group_get (work, "job", pools_none_handler);
	const CerverHttpEndpoint *inner_endpoint = cerver_http_group_get (inner, "job", pools_none_handler);
	CerverHttpEndpoint *fast_endpoint = cerver_http_group_get (inner, "fast", pools_none_handler);
	CerverHttpEndpoint *default_endpoint = cerver_http_group_get (inner, "default", pools_none_handler);
	CerverHttpEndpoint *none_endpoint = cerver_http_group_get (inner, "none", pools_none_handler);
	test_check_ptr (none_endpoint);

	cerver_http_endpoint_set_pool (fast_endpoint, pools_fast_name);
	cerver_http_endpoint_set_pool (default_endpoint, HTTP_POOL_DEFAULT_NAME);
	cerver_http_endpoint_set_pool (none_endpoint, NULL);

	// the root endpoints of two top level groups, one that chose a pool and one that did not
	CerverHttpEndpoint *old_endpoint = cerver_http_group_root_add (
		cerver_http_group_create (http_cerver, "/old"), REQUEST_METHOD_GET, pools_none_handler
	);

	const CerverHttpEndpoint *old_plain_endpoint = cerver_http_group_root_add (
		cerver_http_group_create (http_cerver, "/plain"), REQUEST_METHOD_GET, pools_none_handler
	);

	test_check_ptr (old_endpoint);
	test_check_ptr (old_plain_endpoint);
	cerver_http_endpoint_set_pool (old_endpoint, pools_slow_name);

	// nothing is done without a group or an endpoint
	cerver_http_group_set_pool (NULL, pools_slow_name);
	cerver_http_endpoint_set_pool (NULL, pools_slow_name);

	test_check_unsigned_eq (http_tree_compile (http_cerver->tree), 0, NULL);

	test_check_null_ptr (plain_endpoint->resolved.pool);
	test_check_ptr_eq (work_endpoint->resolved.pool, slow);
	test_check_ptr_eq (inner_endpoint->resolved.pool, slow);
	test_check_ptr_eq (fast_endpoint->resolved.pool, fast);
	test_check_ptr_eq (default_endpoint->resolved.pool, default_pool);
	test_check_null_ptr (none_endpoint->resolved.pool);

	// the endpoints of the top level groups
	test_check_ptr_eq (old_endpoint->resolved.pool, slow);
	test_check_null_ptr (old_plain_endpoint->resolved.pool);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static void pools_unknown_expect (Cerver *cerver, const char *text) {

	const HttpTree *tree = cerver_http_get (cerver)->tree;

	test_check_unsigned_eq (http_tree_compile (cerver_http_get (cerver)->tree), 1, NULL);

	test_check_unsigned_gt (tree->n_errors, 0);
	test_check_ptr (strstr (tree->error, text));

	// the cerver does not start with a route that has no pool
	test_check_unsigned_ne (cerver_start (cerver), 0);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// a pool that the cerver does not have is an error of its routes: of an endpoint, of a group
// and of a route of the first routes API
static void test_pools_unknown_endpoint (void) {

	Cerver *cerver = pools_cerver_plain ();
	CerverHttp *http_cerver = cerver_http_get (cerver);

	CerverHttpGroup *api = cerver_http_group_create (http_cerver, "api");
	cerver_http_endpoint_set_pool (cerver_http_group_get (api, "job", pools_none_handler), pools_missing_name);

	pools_unknown_expect (cerver, pools_missing_name);

}

static void test_pools_unknown_group (void) {

	Cerver *cerver = pools_cerver_plain ();
	CerverHttp *http_cerver = cerver_http_get (cerver);

	CerverHttpGroup *api = cerver_http_group_create (http_cerver, "api");
	cerver_http_group_set_pool (api, pools_missing_name);
	test_check_ptr (cerver_http_group_get (api, "job", pools_none_handler));

	pools_unknown_expect (cerver, pools_missing_name);

}

static void test_pools_unknown_route (void) {

	Cerver *cerver = pools_cerver_plain ();
	CerverHttp *http_cerver = cerver_http_get (cerver);

	CerverHttpGroup *old = cerver_http_group_create (http_cerver, "/old");
	cerver_http_endpoint_set_pool (
		cerver_http_group_root_add (old, REQUEST_METHOD_GET, pools_none_handler), pools_missing_name
	);

	pools_unknown_expect (cerver, pools_missing_name);

}

// a name that no pool can have is an error when it is set
static void test_pools_unknown_long (void) {

	Cerver *cerver = pools_cerver_plain ();
	CerverHttp *http_cerver = cerver_http_get (cerver);

	CerverHttpGroup *api = cerver_http_group_create (http_cerver, "api");
	test_check_unsigned_eq (http_cerver->tree->n_errors, 0, NULL);

	cerver_http_group_set_pool (api, pools_long_name);
	test_check_unsigned_eq (http_cerver->tree->n_errors, 1, NULL);

	cerver_http_endpoint_set_pool (cerver_http_group_get (api, "job", pools_none_handler), pools_long_name);
	test_check_unsigned_eq (http_cerver->tree->n_errors, 2, NULL);

	CerverHttpGroup *old = cerver_http_group_create (http_cerver, "/old");
	cerver_http_endpoint_set_pool (
		cerver_http_group_root_add (old, REQUEST_METHOD_GET, pools_none_handler), pools_long_name
	);

	test_check_unsigned_eq (http_tree_compile (http_cerver->tree), 1, NULL);
	test_check_unsigned_eq (http_cerver->tree->n_errors, 3, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// each route runs in the threads of its pool: its handler and its custom authentication
static void test_pools_threads (void) {

	pools_gate_reset ();

	const PoolsOptions options = pools_options_default ();
	PoolsServer *server = pools_server_start (&options);

	test_check_ptr (server->slow->thpool);
	test_check_ptr_ne (server->slow->thpool, server->cerver->thpool);

	pools_expect (server, pools_ok_request, pools_status_ok);
	pools_thread_expect (pools_handler_thread, pools_default_thread);

	pools_expect (server, pools_slow_ok_request, pools_status_ok);
	pools_thread_expect (pools_handler_thread, pools_slow_thread);

	// an endpoint of the group that went back to the default pool
	pools_expect (server, pools_slow_fast_request, pools_status_ok);
	pools_thread_expect (pools_handler_thread, pools_default_thread);

	// the root endpoint of a top level group
	pools_expect (server, pools_old_request, pools_status_ok);
	pools_thread_expect (pools_handler_thread, pools_slow_thread);

	pools_thread_reset ();
	pools_expect (server, pools_slow_private_request, pools_status_ok);
	pools_thread_expect (pools_authentication_thread, pools_slow_thread);
	pools_thread_expect (pools_handler_thread, pools_slow_thread);

	pools_server_stop (server);

}

// sends a request of a connection that stays open and reads its response: its headers,
// and the name of the thread that answered it
static void pools_exchange (const int fd, const char *request, char *response) {

	const size_t request_length = strlen (request);
	test_check (send (fd, request, request_length, MSG_NOSIGNAL) == (ssize_t) request_length, "send () failed");

	size_t length = 0;
	bool complete = false;

	ssize_t received = 0;
	while (
		!complete && (length < (POOLS_RESPONSE_SIZE - 1))
		&& ((received = recv (fd, response + length, POOLS_RESPONSE_SIZE - 1 - length, 0)) > 0)
	) {
		length += (size_t) received;
		response[length] = '\0';

		const char *body = strstr (response, pools_header_end);
		complete = body && strstr (body, pools_thread_prefix);
	}

	test_check (complete, "the response with the name of its thread did not arrive");

}

// each request of a kept connection that arrives after the response of the one before it goes to the pool of
// its route: the same pool twice, another one, and back
static void test_pools_alternate (void) {

	pools_gate_reset ();

	const PoolsOptions options = pools_options_default ();
	PoolsServer *server = pools_server_start (&options);

	const int fd = pools_connect (server->port);

	char response[POOLS_RESPONSE_SIZE];

	pools_exchange (fd, pools_slow_thread_request, response);
	test_check_ptr (strstr (response, pools_slow_thread));

	pools_exchange (fd, pools_slow_thread_request, response);
	test_check_ptr (strstr (response, pools_slow_thread));

	pools_exchange (fd, pools_thread_request, response);
	test_check_ptr (strstr (response, pools_default_thread));

	pools_exchange (fd, pools_thread_request, response);
	test_check_ptr (strstr (response, pools_default_thread));

	pools_exchange (fd, pools_slow_thread_request, response);
	test_check_ptr (strstr (response, pools_slow_thread));

	(void) close (fd);

	pools_server_stop (server);

}

// a connection that is kept gives each of its requests to the pool of its route:
// the pool is chosen for a request, not for its connection
static void test_pools_kept (void) {

	pools_gate_reset ();

	const PoolsOptions options = pools_options_default ();
	PoolsServer *server = pools_server_start (&options);

	char response[POOLS_RESPONSE_SIZE];
	pools_request (server, pools_kept_requests, response);

	test_check_unsigned_eq (pools_count (response, pools_status_ok), POOLS_KEPT_REQUESTS, NULL);
	test_check_unsigned_eq (pools_count (response, pools_slow_thread), POOLS_KEPT_REQUESTS - 1, NULL);
	test_check_unsigned_eq (pools_count (response, pools_default_thread), 1, NULL);

	// in the order of the requests: the slow pool, the default one, the slow pool
	const char *first = strstr (response, pools_slow_thread);
	const char *middle = strstr (response, pools_default_thread);
	test_check_ptr (first);
	test_check_ptr (middle);
	test_check (first < middle, "the first request was not answered by the slow pool");
	test_check_ptr (strstr (middle, pools_slow_thread));

	// two connections ended: the one that waited for the cerver with one request, and this one with three
	pools_server_wait (server, pools_connection_requests, POOLS_KEPT_REQUESTS + 1);

	const CerverHttp *http_cerver = server->http_cerver;
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->connection_requests[POOLS_SINGLE_BUCKET]), 1, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->connection_requests[POOLS_KEPT_BUCKET]), 1, NULL);

	pools_metrics_expect (server, "cerver_http_connection_requests_bucket{le=\"1\"} 1\n", true);
	pools_metrics_expect (server, "cerver_http_connection_requests_bucket{le=\"2\"} 1\n", true);
	pools_metrics_expect (server, "cerver_http_connection_requests_bucket{le=\"4\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_connection_requests_bucket{le=\"1024\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_connection_requests_bucket{le=\"+Inf\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_connection_requests_sum 4\n", true);
	pools_metrics_expect (server, "cerver_http_connection_requests_count 2\n", true);

	// each pool has the time that its requests waited for a thread and the time that they took
	pools_server_wait (server, pools_slow_completed, POOLS_KEPT_REQUESTS - 1);
	pools_server_wait (server, pools_default_completed, 2);

	pools_metrics_expect (server, "cerver_http_pool_wait_seconds_bucket{pool=\"slow\",le=\"+Inf\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_pool_wait_seconds_count{pool=\"slow\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_pool_run_seconds_bucket{pool=\"slow\",le=\"+Inf\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_pool_run_seconds_count{pool=\"slow\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_pool_run_seconds_sum{pool=\"slow\"} ", true);
	pools_metrics_expect (server, "cerver_http_pool_run_seconds_count{pool=\"default\"} 2\n", true);

	// no upload was written
	pools_metrics_expect (server, "cerver_http_uploads_write_seconds_total 0.000000\n", true);
	pools_metrics_expect (server, "cerver_http_uploads_write_bytes_total 0\n", true);

	// the stats of the admin routes have them too
	pools_admin_expect (server, "\"name\": \"slow\"");
	pools_admin_expect (server, "\"n_ended\": 2");
	pools_admin_expect (server, "\"n_requests\": 4");
	pools_admin_expect (server, "\"n_reused\": 2");
	pools_admin_expect (server, "\"uploads_write_bytes\": 0");

	pools_server_stop (server);

}

// a pool that is full rejects its requests and the other pools answer theirs: the slow handlers
// do not keep the threads of the fast ones; its policy is its own, the cerver waits by default
static void test_pools_isolation (void) {

	pools_gate_reset ();

	PoolsOptions options = pools_options_default ();
	options.slow_policy = CERVER_OVERLOAD_POLICY_REJECT;
	PoolsServer *server = pools_server_start (&options);

	int fds[POOLS_SLOW_PLACES];
	pools_slow_fill_threads (server, fds, POOLS_SLOW_THREADS);
	pools_slow_fill_queue (server, fds + POOLS_SLOW_THREADS, POOLS_SLOW_QUEUE_SIZE);

	// the slow pool has no place: its next request is answered with 503 at once
	pools_expect (server, pools_slow_ok_request, pools_status_unavailable);
	test_check_unsigned_eq (__atomic_load_n (&server->slow->n_unavailable, __ATOMIC_ACQUIRE), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server->slow->n_parked, __ATOMIC_ACQUIRE), 0, NULL);

	// the default pool has its threads
	pools_expect (server, pools_ok_request, pools_status_ok);
	pools_expect (server, pools_slow_fast_request, pools_status_ok);

	// the cerver is alive, and it can not take every request
	pools_expect (server, pools_health_request, pools_status_ok);

	char response[POOLS_RESPONSE_SIZE];
	pools_request (server, pools_ready_request, response);
	pools_expect_status (response, pools_status_unavailable);
	test_check_ptr (strstr (response, pools_retry_after));

	// the metrics tell which pool is full
	pools_metrics_expect (server, "cerver_http_pool_threads{pool=\"slow\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_pool_threads_working{pool=\"slow\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_pool_queued{pool=\"slow\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_pool_parked{pool=\"slow\"} 0\n", true);
	pools_metrics_expect (server, "cerver_http_pool_unavailable_total{pool=\"slow\"} 1\n", true);
	pools_metrics_expect (server, "cerver_http_pool_threads{pool=\"default\"} 4\n", true);
	pools_metrics_expect (server, "cerver_http_pool_queued{pool=\"default\"} 0\n", true);
	pools_metrics_expect (server, "cerver_http_pool_unavailable_total{pool=\"default\"} 0\n", true);
	pools_metrics_expect (server, "cerver_http_health_requests_total 1\n", true);
	pools_metrics_expect (server, "cerver_http_ready_requests_total 0\n", true);
	pools_metrics_expect (server, "cerver_http_not_ready_requests_total 1\n", true);
	pools_metrics_expect (server, "cerver_http_connections_accepted_total ", true);
	pools_metrics_expect (server, "cerver_http_connections_idle 0\n", true);

	pools_gate_open ();

	for (unsigned int idx = 0; idx < POOLS_SLOW_PLACES; idx++) pools_expect_answer (fds[idx], pools_status_ok);

	pools_server_wait (server, pools_ready, 1);
	pools_expect (server, pools_ready_request, pools_status_ok);
	pools_expect (server, pools_slow_ok_request, pools_status_ok);

	pools_server_stop (server);

}

// the requests of a pool that is full wait for a place in its lane of the loop, for the time of the pool:
// they do not wait in the lane of the default pool, and the cerver of the test rejects by default
static void test_pools_wait (void) {

	pools_gate_reset ();

	PoolsOptions options = pools_options_default ();
	options.policy = CERVER_OVERLOAD_POLICY_REJECT;
	options.slow_threads = POOLS_SINGLE_THREADS;
	options.slow_queue_size = POOLS_SINGLE_QUEUE_SIZE;
	options.slow_policy = CERVER_OVERLOAD_POLICY_WAIT;
	options.slow_wait = POOLS_SLOW_WAIT;
	PoolsServer *server = pools_server_start (&options);

	int fds[POOLS_SINGLE_PLACES];
	pools_slow_fill_threads (server, fds, POOLS_SINGLE_THREADS);
	pools_slow_fill_queue (server, fds + POOLS_SINGLE_THREADS, POOLS_SINGLE_QUEUE_SIZE);

	// the next request waits in the lane of the slow pool
	const int late_fd = pools_send (server, pools_slow_block_request);
	pools_server_wait (server, pools_slow_parked, 1);
	test_check_unsigned_eq (event_loop_group_lane_parked (server->cerver, EVENT_LOOP_LANE_DEFAULT), 0, NULL);
	test_check_unsigned_eq (event_loop_group_parked (server->cerver), 1, NULL);

	// the default pool answers while that request waits
	pools_expect (server, pools_ok_request, pools_status_ok);

	pools_metrics_expect (server, "cerver_http_pool_parked{pool=\"slow\"} 1\n", true);
	pools_metrics_expect (server, "cerver_http_pool_parked{pool=\"default\"} 0\n", true);
	pools_metrics_expect (server, "cerver_http_pool_parked_total{pool=\"slow\"} 1\n", true);

	// no place in the time of the pool
	pools_expect_answer (late_fd, pools_status_unavailable);
	test_check_unsigned_eq (pools_slow_parked (server), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server->slow->n_parked, __ATOMIC_ACQUIRE), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server->slow->n_unavailable, __ATOMIC_ACQUIRE), 1, NULL);

	// a request that waits takes the place that the pool frees
	const int next_fd = pools_send (server, pools_slow_ok_request);
	pools_server_wait (server, pools_slow_parked, 1);

	pools_gate_open ();

	for (unsigned int idx = 0; idx < POOLS_SINGLE_PLACES; idx++) pools_expect_answer (fds[idx], pools_status_ok);

	pools_expect_answer (next_fd, pools_status_ok);
	test_check_unsigned_eq (__atomic_load_n (&server->slow->n_parked, __ATOMIC_ACQUIRE), 2, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server->slow->n_unavailable, __ATOMIC_ACQUIRE), 1, NULL);

	// the time that each one waited: the one whose wait ended waited the time of the pool
	pools_metrics_expect (server, "cerver_http_pool_parked_seconds_count{pool=\"slow\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_pool_parked_seconds_bucket{pool=\"slow\",le=\"+Inf\"} 2\n", true);
	pools_metrics_expect (server, "cerver_http_pool_parked_seconds_count{pool=\"default\"} 0\n", true);
	test_check (
		__atomic_load_n (&server->slow->parked_total_microseconds, __ATOMIC_ACQUIRE)
			>= ((u64) POOLS_SLOW_WAIT * THPOOL_MICROSECONDS_PER_SECOND),
		"the time that the requests waited is less than the wait of the pool"
	);

	pools_admin_expect (server, "\"n_parked\": 2");

	pools_server_stop (server);

}

// stops a cerver and tears it down: the teardown drains its pools, so it waits for the requests that run
static void *pools_stop_thread (void *server_ptr) {

	pools_server_stop ((PoolsServer *) server_ptr);

	return NULL;

}

// waits until the cerver was asked to stop: it is not ready from then on
static void pools_wait_stopping (const PoolsServer *server) {

	const double deadline = test_wait_now () + (double) (POOLS_WAIT_TIMEOUT * test_time_scale ());
	while (cerver_http_is_ready (server->http_cerver) && (test_wait_now () < deadline)) pools_pause ();

	test_check_bool_eq (cerver_http_is_ready (server->http_cerver), false, NULL);

}

// a cerver that stops ends the requests of every pool, the ones that run and the ones that wait in a queue,
// and it is not ready from then on
static void test_pools_drain (void) {

	pools_gate_reset ();

	const PoolsOptions options = pools_options_default ();
	PoolsServer *server = pools_server_start (&options);

	test_check_bool_eq (cerver_http_is_ready (server->http_cerver), true, NULL);

	int fds[POOLS_SLOW_THREADS];
	pools_slow_fill_threads (server, fds, POOLS_SLOW_THREADS);

	const int default_fd = pools_send (server, pools_block_request);
	pools_gate_wait_for (POOLS_SLOW_THREADS + 1);

	int queued_fd = -1;
	pools_slow_fill_queue (server, &queued_fd, 1);

	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, pools_stop_thread, server), 0, NULL);

	pools_wait_stopping (server);

	pools_gate_open ();

	pools_expect_answer (default_fd, pools_status_ok);
	pools_expect_answer (queued_fd, pools_status_ok);

	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) pools_expect_answer (fds[idx], pools_status_ok);

	test_check_int_eq (pthread_join (thread_id, NULL), 0, NULL);

}

static void *pools_end_thread (void *server_ptr) {

	pools_server_end ((PoolsServer *) server_ptr);

	return NULL;

}

// a cerver whose drain is shorter than the grace of its rejection also waits for the request that its loop is
// reading: only a part of what is left of its timeout is kept for the rejection, so the request whose end arrives
// before that is answered, not rejected with 503
static void test_pools_drain_short (void) {

	pools_gate_reset ();

	const PoolsOptions options = pools_options_default ();
	PoolsServer *server = pools_server_start (&options);
	cerver_set_drain_timeout (server->cerver, POOLS_SHORT_DRAIN_TIMEOUT);

	// the connection that waited for the cerver ended, and the loop has the one of the request
	// before the cerver is asked to stop
	pools_server_wait (server, pools_loop_connections, 0);

	const int fd = pools_send (server, pools_ok_start);
	pools_server_wait (server, pools_loop_connections, 1);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	pools_server_join (server);

	// the drain is of the teardown, that also releases the cerver: nothing of it is used here from now on
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, pools_end_thread, server), 0, NULL);

	const struct timespec interval = { 0, POOLS_LATE_INTERVAL };
	(void) nanosleep (&interval, NULL);

	const size_t length = strlen (pools_ok_end);
	test_check (send (fd, pools_ok_end, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	pools_expect_answer (fd, pools_status_ok);

	test_check_int_eq (pthread_join (thread_id, NULL), 0, NULL);

}

// a cerver that was asked to stop is not ready, although the threads of its pools still take requests:
// it waits for the request that it is reading, the one of the ready route, and answers it with 503
static void test_pools_ready_stopping (void) {

	pools_gate_reset ();

	const PoolsOptions options = pools_options_default ();
	PoolsServer *server = pools_server_start (&options);

	// the connection that waited for the cerver ended, and the loop has the one of the request
	// before the cerver is asked to stop
	pools_server_wait (server, pools_loop_connections, 0);

	const int fd = pools_send (server, pools_ready_start);
	pools_server_wait (server, pools_loop_connections, 1);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	const size_t length = strlen (pools_ready_end);
	test_check (send (fd, pools_ready_end, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	char response[POOLS_RESPONSE_SIZE];
	pools_receive (fd, response);

	pools_expect_status (response, pools_status_unavailable);
	test_check_ptr (strstr (response, pools_retry_after));

	pools_server_join (server);

	pools_server_end (server);

}

// the 503 of a HEAD ends with its header
static void pools_expect_head (const int fd) {

	char response[POOLS_RESPONSE_SIZE];
	pools_receive (fd, response);

	pools_expect_status (response, pools_status_unavailable);

	const char *end = strstr (response, pools_header_end);
	test_check_ptr (end);
	test_check_str_eq (end, pools_header_end, "the answer to a HEAD has a body");

}

static void pools_drain_reject (const char *queued_request, const bool head) {

	pools_gate_reset ();

	PoolsOptions options = pools_options_default ();
	options.drain_policy = CERVER_DRAIN_POLICY_REJECT;
	PoolsServer *server = pools_server_start (&options);

	int fds[POOLS_SLOW_THREADS];
	pools_slow_fill_threads (server, fds, POOLS_SLOW_THREADS);

	const int queued_fd = pools_send (server, queued_request);
	pools_server_wait (server, pools_slow_queued, 1);

	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, pools_stop_thread, server), 0, NULL);

	// the request that waited for a thread is answered while the ones that run still do
	if (head) pools_expect_head (queued_fd);
	else pools_expect_answer (queued_fd, pools_status_unavailable);

	pools_gate_open ();

	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) pools_expect_answer (fds[idx], pools_status_ok);

	test_check_int_eq (pthread_join (thread_id, NULL), 0, NULL);

}

// a cerver that stops with the reject policy drops the requests that wait in the queue of every pool,
// also in the one of a named pool: they are answered with 503, and the ones that run end
static void test_pools_drain_reject (void) {

	pools_drain_reject (pools_slow_block_request, false);
	pools_drain_reject (pools_slow_block_head_request, true);

}

// a WebSocket of the cerver, open: its client reads the 101 and says nothing else
static int pools_socket_open (const PoolsServer *server, const char *request) {

	const int fd = pools_send (server, request);

	char response[POOLS_RESPONSE_SIZE] = { 0 };
	size_t length = 0;

	ssize_t received = 0;
	while (
		!strstr (response, pools_header_end) && (length < (POOLS_RESPONSE_SIZE - 1))
		&& ((received = recv (fd, response + length, POOLS_RESPONSE_SIZE - 1 - length, 0)) > 0)
	) {
		length += (size_t) received;
		response[length] = '\0';
	}

	pools_expect_status (response, pools_status_switching);

	return fd;

}

// the policy that rejects does it right away also with a WebSocket that is open: the drain waits for its
// close after the requests that waited for a thread were answered, never before
static void test_pools_drain_reject_web_socket (void) {

	pools_gate_reset ();

	PoolsOptions options = pools_options_default ();
	options.drain_policy = CERVER_DRAIN_POLICY_REJECT;
	PoolsServer *server = pools_server_start (&options);

	// its client never answers the close of the drain
	const int socket_fd = pools_socket_open (server, pools_socket_request);

	int fds[POOLS_SLOW_THREADS];
	pools_slow_fill_threads (server, fds, POOLS_SLOW_THREADS);

	int queued_fd = -1;
	pools_slow_fill_queue (server, &queued_fd, 1);

	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, pools_stop_thread, server), 0, NULL);

	pools_expect_answer (queued_fd, pools_status_unavailable);

	// the order, without a clock: the WebSocket that the drain waits for is still there when the answer came
	test_check (
		cerver_http_web_sockets_left (server->cerver) >= 1,
		"the request that waited was rejected after the wait for the WebSocket"
	);

	pools_gate_open ();

	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) pools_expect_answer (fds[idx], pools_status_ok);

	(void) close (socket_fd);

	test_check_int_eq (pthread_join (thread_id, NULL), 0, NULL);

}

static void pools_socket_send (const int fd, const char byte) {

	const u8 frame[POOLS_SOCKET_FRAME_SIZE] = {
		POOLS_SOCKET_FRAME_TEXT, POOLS_SOCKET_FRAME_MASKED_ONE, 0, 0, 0, 0, (u8) byte
	};

	test_check (send (fd, frame, POOLS_SOCKET_FRAME_SIZE, MSG_NOSIGNAL) == POOLS_SOCKET_FRAME_SIZE, "send () failed");

}

static unsigned int pools_socket_got (const PoolsServer *server) {

	(void) server;

	return __atomic_load_n (&pools_socket_messages, __ATOMIC_SEQ_CST);

}

// the handlers of a WebSocket of a pool are jobs of it, and they let the requests that already wait for the
// pool go first: the place that the pool frees is of the request that waited, and the messages wait in their
// order, none is lost, until the pool has a place that no request waits for
static void test_pools_wait_web_socket (void) {

	pools_gate_reset ();

	__atomic_store_n (&pools_socket_messages, 0, __ATOMIC_SEQ_CST);
	(void) memset (pools_socket_received, 0, POOLS_SOCKET_MESSAGES);

	// one loop: the requests that wait and the WebSocket are of the same lane
	PoolsOptions options = pools_options_default ();
	options.policy = CERVER_OVERLOAD_POLICY_REJECT;
	options.slow_threads = POOLS_SINGLE_THREADS;
	options.slow_queue_size = POOLS_SINGLE_QUEUE_SIZE;
	options.slow_policy = CERVER_OVERLOAD_POLICY_WAIT;
	options.slow_wait = POOLS_SOCKET_WAIT;
	options.io_threads = 1;
	PoolsServer *server = pools_server_start (&options);

	const int socket_fd = pools_socket_open (server, pools_slow_socket_request);

	int fds[POOLS_SINGLE_PLACES];
	pools_slow_fill_threads (server, fds, POOLS_SINGLE_THREADS);
	pools_slow_fill_queue (server, fds + POOLS_SINGLE_THREADS, POOLS_SINGLE_QUEUE_SIZE);

	const int late_fd = pools_send (server, pools_slow_block_request);
	pools_server_wait (server, pools_slow_parked, 1);

	for (unsigned int idx = 0; idx < POOLS_SOCKET_MESSAGES; idx++) {
		pools_socket_send (socket_fd, (char) (POOLS_SOCKET_FIRST + (char) idx));
	}

	// the thread of the pool ends one request: its place is taken by the one that waited, not by the messages
	pools_gate_pass ();

	pools_server_wait (server, pools_slow_parked, 0);
	pools_expect_answer (fds[0], pools_status_ok);
	pools_gate_wait_for (POOLS_SINGLE_THREADS + 1);
	pools_server_wait (server, pools_slow_queued, POOLS_SINGLE_QUEUE_SIZE);

	test_check_unsigned_eq (pools_socket_got (server), 0, "a message took the place of the request that waited");

	pools_gate_open ();

	for (unsigned int idx = 1; idx < POOLS_SINGLE_PLACES; idx++) pools_expect_answer (fds[idx], pools_status_ok);
	pools_expect_answer (late_fd, pools_status_ok);

	// every message arrives, in its order
	pools_server_wait (server, pools_socket_got, POOLS_SOCKET_MESSAGES);
	for (unsigned int idx = 0; idx < POOLS_SOCKET_MESSAGES; idx++) {
		test_check_int_eq (pools_socket_received[idx], POOLS_SOCKET_FIRST + (int) idx, NULL);
	}

	(void) close (socket_fd);

	pools_server_stop (server);

}

// the health and the ready routes: a GET or a HEAD of their exact path, answered by cerver
static void test_pools_health (void) {

	pools_gate_reset ();

	const PoolsOptions options = pools_options_default ();
	PoolsServer *server = pools_server_start (&options);

	char response[POOLS_RESPONSE_SIZE];

	pools_expect (server, pools_health_request, pools_status_ok);
	pools_expect (server, pools_health_query_request, pools_status_ok);

	// a HEAD has no body
	pools_request (server, pools_health_head_request, response);
	pools_expect_status (response, pools_status_ok);
	test_check_ptr (strstr (response, pools_header_end));
	test_check_str_eq (strstr (response, pools_header_end), pools_header_end, NULL);

	// another method and another path are requests like any other
	pools_expect (server, pools_health_post_request, pools_status_not_found);
	pools_expect (server, pools_health_slash_request, pools_status_not_found);

	pools_expect (server, pools_ready_request, pools_status_ok);

	const CerverHttp *http_cerver = server->http_cerver;
	test_check_unsigned_eq (__atomic_load_n (&http_cerver->n_health_requests, __ATOMIC_RELAXED), POOLS_HEALTH_REQUESTS, NULL);
	test_check_unsigned_eq (__atomic_load_n (&http_cerver->n_ready_requests, __ATOMIC_RELAXED), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&http_cerver->n_not_ready_requests, __ATOMIC_RELAXED), 0, NULL);

	pools_server_stop (server);

}

// the routes are removed with a NULL path
static void test_pools_health_removed (void) {

	pools_gate_reset ();

	Cerver *cerver = pools_cerver_plain ();
	CerverHttp *http_cerver = cerver_http_get (cerver);

	// a cerver that has not started can take requests, one that does not exist can not
	test_check_bool_eq (cerver_http_is_ready (http_cerver), true, NULL);
	test_check_bool_eq (cerver_http_is_ready (NULL), false, NULL);

	cerver_http_set_health_route (http_cerver, pools_health_route);
	cerver_http_set_ready_route (http_cerver, pools_ready_route);
	test_check_str_eq (http_cerver->health_route->str, pools_health_route, NULL);
	test_check_str_eq (http_cerver->ready_route->str, pools_ready_route, NULL);

	cerver_http_set_health_route (http_cerver, pools_ready_route);
	test_check_str_eq (http_cerver->health_route->str, pools_ready_route, NULL);

	cerver_http_set_health_route (http_cerver, NULL);
	cerver_http_set_ready_route (http_cerver, NULL);
	test_check_null_ptr (http_cerver->health_route);
	test_check_null_ptr (http_cerver->ready_route);

	// nothing is done without a cerver
	cerver_http_set_health_route (NULL, pools_health_route);
	cerver_http_set_ready_route (NULL, pools_ready_route);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// an event loop answers the health route by itself: with every thread of every pool busy and their
// queues full, the requests of the routes wait and the health route is answered, in a connection that is kept
static void test_pools_health_busy (void) {

	pools_gate_reset ();

	PoolsOptions options = pools_options_default ();
	options.threads = POOLS_SINGLE_THREADS;
	options.queue_size = POOLS_SINGLE_QUEUE_SIZE;
	options.slow_threads = POOLS_SINGLE_THREADS;
	options.slow_queue_size = POOLS_SINGLE_QUEUE_SIZE;
	PoolsServer *server = pools_server_start (&options);

	int slow_fds[POOLS_SINGLE_PLACES];
	pools_slow_fill_threads (server, slow_fds, POOLS_SINGLE_THREADS);
	pools_slow_fill_queue (server, slow_fds + POOLS_SINGLE_THREADS, POOLS_SINGLE_QUEUE_SIZE);

	int fds[POOLS_SINGLE_PLACES];
	fds[0] = pools_send (server, pools_block_request);
	pools_gate_wait_for (POOLS_SINGLE_THREADS + 1);

	for (unsigned int idx = POOLS_SINGLE_THREADS; idx < POOLS_SINGLE_PLACES; idx++) {
		fds[idx] = pools_send (server, pools_block_request);
	}

	pools_server_wait (server, pools_default_queued, POOLS_SINGLE_QUEUE_SIZE);

	char response[POOLS_RESPONSE_SIZE];
	pools_request (server, pools_health_kept_requests, response);
	test_check_unsigned_eq (pools_count (response, pools_status_ok), POOLS_KEPT_REQUESTS, NULL);

	pools_request (server, pools_ready_request, response);
	pools_expect_status (response, pools_status_unavailable);
	test_check_ptr (strstr (response, pools_retry_after));

	test_check_unsigned_eq (
		__atomic_load_n (&server->http_cerver->n_not_ready_requests, __ATOMIC_RELAXED), 1, NULL
	);

	pools_gate_open ();

	for (unsigned int idx = 0; idx < POOLS_SINGLE_PLACES; idx++) {
		pools_expect_answer (slow_fds[idx], pools_status_ok);
		pools_expect_answer (fds[idx], pools_status_ok);
	}

	pools_server_wait (server, pools_ready, 1);
	pools_expect (server, pools_ready_request, pools_status_ok);

	pools_server_stop (server);

}

#pragma region readers

static void pools_large_file_create (void) {

	char *large = pools_large_create ();

	FILE *file = fopen (pools_large_name, "wb");
	test_check_ptr (file);
	test_check_unsigned_eq (fwrite (large, 1, POOLS_LARGE_SIZE, file), POOLS_LARGE_SIZE, NULL);
	test_check_int_eq (fclose (file), 0, NULL);

	free (large);

}

// the bytes of the responses that their clients did not read, and their files
static unsigned int pools_held_memory (const PoolsServer *server) {

	return (unsigned int) __atomic_load_n (&server->http_cerver->output.memory, __ATOMIC_SEQ_CST);

}

static unsigned int pools_held_files (const PoolsServer *server) {

	return (unsigned int) __atomic_load_n (&server->http_cerver->output.files, __ATOMIC_SEQ_CST);

}

static unsigned int pools_slow_working (const PoolsServer *server) {

	return thpool_get_num_threads_working (server->slow->thpool);

}

// a value of the cerver stays as it is
static void pools_server_stays (
	const PoolsServer *server, unsigned int (*value) (const PoolsServer *), const unsigned int expected
) {

	for (unsigned int look = 0; look < POOLS_READERS_LOOKS; look++) {
		test_check_unsigned_eq (value (server), expected, NULL);

		pools_pause ();
	}

}

// asks and does not read
static int pools_large_ask (const PoolsServer *server, const char *request) {

	const int fd = pools_connect (server->port);

	const int size = POOLS_LARGE_RECEIVE_BUFFER;
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);

	const size_t length = strlen (request);
	test_check (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	return fd;

}

// reads the header of a response, and leaves its body in the socket
static void pools_large_header (const int fd, const char *status) {

	char header[POOLS_RESPONSE_SIZE] = { 0 };
	size_t length = 0;

	while (!strstr (header, pools_header_end)) {
		test_check (length < (POOLS_RESPONSE_SIZE - 1), "the header of the response is too long");
		test_check (recv (fd, header + length, 1, 0) == 1, "the response ended in its header");

		length += 1;
	}

	pools_expect_status (header, status);

}

// reads a large response, whole and in its order
static void pools_large_read_size (const int fd, const size_t size) {

	pools_large_header (fd, pools_status_ok);

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	size_t received = 0;
	while (received < size) {
		const size_t left = size - received;

		const ssize_t bytes = recv (fd, piece, (left < POOLS_LARGE_PIECE) ? left : POOLS_LARGE_PIECE, 0);
		test_check (bytes > 0, "the response is not whole");

		size_t wrong = 0;
		for (size_t idx = 0; idx < (size_t) bytes; idx++) {
			if (piece[idx] != (char) ((received + idx) % POOLS_LARGE_PERIOD)) wrong += 1;
		}

		test_check_unsigned_eq (wrong, 0, NULL);

		received += (size_t) bytes;
	}

	free (piece);

}

static void pools_large_read (const int fd) {

	pools_large_read_size (fd, POOLS_LARGE_SIZE);

}

// more clients than threads ask for a response and do not read it: the threads are free for the other requests, and
// each client gets its whole response when it reads
static void pools_readers_free (const char *request, unsigned int (*held) (const PoolsServer *)) {

	pools_large_file_create ();

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);

	int fds[POOLS_READERS];
	for (unsigned int idx = 0; idx < POOLS_READERS; idx++) {
		fds[idx] = pools_large_ask (server, request);

		pools_server_wait (server, pools_slow_completed, idx + 1);
	}

	test_check_unsigned_gt (held (server), 0);

	pools_expect (server, pools_slow_ok_request, pools_status_ok);

	for (unsigned int idx = 0; idx < POOLS_READERS; idx++) {
		pools_large_read (fds[idx]);

		(void) close (fds[idx]);
	}

	// nothing of them is left
	pools_server_wait (server, pools_held_memory, 0);
	pools_server_wait (server, pools_held_files, 0);

	pools_server_stop (server);

	(void) remove (pools_large_name);

}

static void test_pools_readers_body (void) {

	pools_readers_free (pools_large_request, pools_held_memory);

}

static void test_pools_readers_file (void) {

	pools_readers_free (pools_large_file_request, pools_held_files);

}

// a stream still keeps its thread while its client does not read: its handler has more to write
static void test_pools_readers_stream (void) {

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);

	const int fd = pools_large_ask (server, pools_large_stream_request);

	pools_server_wait (server, pools_slow_working, 1);
	pools_server_stays (server, pools_slow_completed, 0);

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	while (recv (fd, piece, POOLS_LARGE_PIECE, 0) > 0);

	free (piece);

	(void) close (fd);

	pools_server_wait (server, pools_slow_completed, 1);
	pools_server_wait (server, pools_held_memory, 0);

	pools_server_stop (server);

}

// over the limit of the memory the thread of a response stays with it until its client reads
static void test_pools_readers_limit (void) {

	PoolsOptions options = pools_options_default ();
	options.max_output_memory = POOLS_LARGE_SIZE / 2;
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);

	// the first one was under the limit when it was written
	const int first = pools_large_ask (server, pools_large_request);
	pools_server_wait (server, pools_slow_completed, 1);

	const int second = pools_large_ask (server, pools_large_request);
	pools_server_wait (server, pools_slow_working, 1);
	pools_server_stays (server, pools_slow_completed, 1);

	pools_large_read (second);
	pools_server_wait (server, pools_slow_completed, 2);

	pools_large_read (first);
	pools_server_wait (server, pools_held_memory, 0);

	// and there is place again
	const int third = pools_large_ask (server, pools_large_request);
	pools_server_wait (server, pools_slow_completed, 3);
	pools_large_read (third);

	(void) close (first);
	(void) close (second);
	(void) close (third);

	pools_server_stop (server);

}

// another file takes the name of the one that is sent, with other bytes and the same size
static void pools_large_file_replace (void) {

	char *other = (char *) malloc (POOLS_LARGE_SIZE);
	test_check_ptr (other);
	(void) memset (other, POOLS_LARGE_PERIOD, POOLS_LARGE_SIZE);

	FILE *file = fopen (pools_large_other, "wb");
	test_check_ptr (file);
	test_check_unsigned_eq (fwrite (other, 1, POOLS_LARGE_SIZE, file), POOLS_LARGE_SIZE, NULL);
	test_check_int_eq (fclose (file), 0, NULL);
	test_check_int_eq (rename (pools_large_other, pools_large_name), 0, NULL);

	free (other);

}

// its connection ends before the whole response, and all that came are bytes of the first file
static void pools_large_read_cut (const int fd) {

	pools_large_header (fd, pools_status_ok);

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	size_t received = 0;
	ssize_t bytes = 0;
	while ((bytes = recv (fd, piece, POOLS_LARGE_PIECE, 0)) > 0) {
		size_t wrong = 0;
		for (size_t idx = 0; idx < (size_t) bytes; idx++) {
			if (piece[idx] != (char) ((received + idx) % POOLS_LARGE_PERIOD)) wrong += 1;
		}

		test_check_unsigned_eq (wrong, 0, "bytes of another file");

		received += (size_t) bytes;
	}

	test_check_unsigned_gt (received, 0);
	test_check (received < POOLS_LARGE_SIZE, "a response of a file that is not there is whole");

	free (piece);

}

// over the files that can stay open the next ones are opened each time that some of them is sent: no thread waits. One
// that was replaced ends its response, and one that stays open does not know about it
static void pools_readers_limit (const char *request) {

	pools_large_file_create ();

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);

	test_check_unsigned_gt (server->http_cerver->output.max_files, 0);
	__atomic_store_n (&server->http_cerver->output.max_files, 1, __ATOMIC_SEQ_CST);

	const int first = pools_large_ask (server, request);
	pools_server_wait (server, pools_slow_completed, 1);
	pools_server_wait (server, pools_held_files, 1);

	const int second = pools_large_ask (server, request);
	pools_server_wait (server, pools_slow_completed, 2);
	const int third = pools_large_ask (server, request);
	pools_server_wait (server, pools_slow_completed, 3);
	test_check_unsigned_eq (pools_held_files (server), 1, NULL);

	pools_large_read (second);

	pools_large_file_replace ();
	pools_large_read_cut (third);

	pools_large_read (first);
	pools_server_wait (server, pools_held_files, 0);

	(void) close (first);
	(void) close (second);
	(void) close (third);

	pools_server_stop (server);

	(void) remove (pools_large_name);

}

static void test_pools_readers_limit_files (void) { pools_readers_limit (pools_large_file_request); }

static void test_pools_readers_limit_video (void) { pools_readers_limit (pools_large_video_request); }

// two cervers share the descriptors of their process: the files of one count in the limit of the other
static void test_pools_readers_limit_cervers (void) {

	pools_large_file_create ();

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);
	PoolsServer *other = pools_server_start (&options);
	__atomic_store_n (&other->http_cerver->output.max_files, 1, __ATOMIC_SEQ_CST);

	const int first = pools_large_ask (server, pools_large_file_request);
	pools_server_wait (server, pools_slow_completed, 1);
	pools_server_wait (server, pools_held_files, 1);

	const int second = pools_large_ask (other, pools_large_file_request);
	pools_server_wait (other, pools_slow_completed, 1);
	test_check_unsigned_eq (pools_held_files (other), 0, "the files of the other cerver are not counted");

	pools_large_read (second);
	pools_large_read (first);
	pools_server_wait (server, pools_held_files, 0);

	// with the ones of the other cerver closed, it keeps its own
	const int third = pools_large_ask (other, pools_large_file_request);
	pools_server_wait (other, pools_slow_completed, 2);
	pools_server_wait (other, pools_held_files, 1);
	pools_large_read (third);
	pools_server_wait (other, pools_held_files, 0);

	(void) close (first);
	(void) close (second);
	(void) close (third);
	pools_server_stop (other);
	pools_server_stop (server);

	(void) remove (pools_large_name);

}

// the requests that follow a large response in its connection wait for it: every response is whole and in its order
static void test_pools_readers_pipeline (void) {

	pools_large_file_create ();

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);

	const int fd = pools_large_ask (server, pools_large_pipeline);

	// the second one does not start before the first one left
	pools_server_wait (server, pools_slow_completed, 1);
	pools_server_stays (server, pools_slow_completed, 1);

	pools_large_read (fd);
	pools_large_read (fd);
	pools_expect_answer (fd, pools_status_ok);

	pools_server_stop (server);

	(void) remove (pools_large_name);

}

// the same with small responses, that no limit counts: only the ones that left let the next ones start
static void test_pools_readers_pipeline_small (void) {

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);

	const size_t length = strlen (pools_small_request);
	char *requests = (char *) malloc ((length * POOLS_SMALL_REQUESTS) + 1);
	test_check_ptr (requests);
	for (size_t idx = 0; idx < POOLS_SMALL_REQUESTS; idx++) (void) memcpy (requests + (idx * length), pools_small_request, length);
	requests[length * POOLS_SMALL_REQUESTS] = '\0';

	const int fd = pools_large_ask (server, requests);
	free (requests);

	// the ones that the sockets took ended: it is over when nothing changes in some looks
	unsigned int completed = 0;
	unsigned int looks = 0;
	while (looks < POOLS_READERS_LOOKS) {
		const unsigned int now = pools_slow_completed (server);

		looks = (now && (now == completed)) ? (looks + 1) : 0;
		completed = now;

		pools_pause ();
	}

	test_check (completed < POOLS_SMALL_REQUESTS, "the responses that nobody reads did not stop the next ones");

	for (unsigned int idx = 0; idx < POOLS_SMALL_REQUESTS; idx++) pools_large_read_size (fd, POOLS_SMALL_SIZE);

	pools_server_wait (server, pools_slow_completed, POOLS_SMALL_REQUESTS);

	(void) close (fd);

	pools_server_stop (server);

}

// a client that never reads loses its connection after the send timeout, and what it kept is released
static void test_pools_readers_timeout (void) {

	pools_large_file_create ();

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_SEND_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);

	const int body = pools_large_ask (server, pools_large_request);
	const int file = pools_large_ask (server, pools_large_file_request);

	pools_server_wait (server, pools_slow_completed, 2);
	test_check_unsigned_eq (pools_held_files (server), 1, NULL);
	test_check_unsigned_gt (pools_held_memory (server), 0);

	pools_server_wait (server, pools_held_files, 0);
	pools_server_wait (server, pools_held_memory, 0);
	pools_server_wait (server, pools_loop_connections, 0);

	(void) close (body);
	(void) close (file);

	pools_server_stop (server);

	(void) remove (pools_large_name);

}

// a cerver that stops waits for the client of a response whose thread ended: it reads all of it
static void test_pools_readers_drain (void) {

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);

	const int fd = pools_large_ask (server, pools_large_request);
	pools_server_wait (server, pools_slow_completed, 1);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	pools_server_join (server);

	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, pools_end_thread, server), 0, NULL);

	const struct timespec interval = { 0, POOLS_LATE_INTERVAL };
	(void) nanosleep (&interval, NULL);

	pools_large_read (fd);

	(void) close (fd);

	test_check_int_eq (pthread_join (thread_id, NULL), 0, NULL);

}

static unsigned int pools_cuts (const PoolsServer *server) {

	return (unsigned int) cerver_http_get_send_pressure_cuts (server->http_cerver);

}

// every thread of the slow pool sends a stream to a client that does not read it
static PoolsServer *pools_pressure_start (const unsigned int send_timeout, const bool relief, int *fds) {

	PoolsOptions options = pools_options_default ();
	options.send_timeout = send_timeout;
	PoolsServer *server = pools_server_start (&options);

	// it is off until it is told
	test_check_false (cerver_http_get_send_pressure_relief (server->http_cerver));
	cerver_http_set_send_pressure_relief (server->http_cerver, relief);
	test_check_bool_eq (cerver_http_get_send_pressure_relief (server->http_cerver), relief, NULL);

	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		fds[idx] = pools_large_ask (server, pools_large_stream_request);

		pools_server_wait (server, pools_slow_working, idx + 1);
	}

	return server;

}

static void pools_pressure_stop (PoolsServer *server, const int *fds) {

	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) (void) close (fds[idx]);

	pools_server_stop (server);

}

// a client that does not read keeps its thread while no request waits for it, and leaves it when one does
static void test_pools_pressure (void) {

	int fds[POOLS_SLOW_THREADS];
	PoolsServer *server = pools_pressure_start (POOLS_READERS_NO_TIMEOUT, true, fds);

	const struct timespec quiet = { POOLS_PRESSURE_QUIET, 0 };
	(void) nanosleep (&quiet, NULL);
	test_check_unsigned_eq (pools_cuts (server), 0, "a response ended and nobody waited");
	test_check_unsigned_eq (pools_slow_working (server), POOLS_SLOW_THREADS, NULL);

	// one request waits for a thread, so one response ends, and the other client keeps its own
	pools_expect (server, pools_slow_ok_request, pools_status_ok);
	test_check_unsigned_eq (pools_cuts (server), 1, NULL);

	pools_pressure_stop (server, fds);

}

// without the relief the request waits for the send timeout of the ones that do not read
static void test_pools_pressure_off (void) {

	int fds[POOLS_SLOW_THREADS];
	PoolsServer *server = pools_pressure_start (POOLS_READERS_SEND_TIMEOUT, false, fds);

	pools_expect (server, pools_slow_ok_request, pools_status_ok);
	test_check_unsigned_eq (pools_cuts (server), 0, NULL);

	pools_pressure_stop (server, fds);

	cerver_http_set_send_pressure_relief (NULL, true);
	test_check_false (cerver_http_get_send_pressure_relief (NULL));
	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (NULL), 0, NULL);

}

static void test_pools_pressure_min_rate (void) {

	PoolsOptions options = pools_options_default ();
	PoolsServer *server = pools_server_start (&options);

	test_check_true (cerver_http_get_send_pressure_min_rate (server->http_cerver) == POOLS_PRESSURE_MIN_RATE);
	cerver_http_set_send_pressure_min_rate (server->http_cerver, POOLS_PRESSURE_MIN_RATE * 2);
	test_check_true (cerver_http_get_send_pressure_min_rate (server->http_cerver) == (POOLS_PRESSURE_MIN_RATE * 2));
	cerver_http_set_send_pressure_min_rate (server->http_cerver, 0);
	test_check_true (cerver_http_get_send_pressure_min_rate (server->http_cerver) == POOLS_PRESSURE_MIN_RATE);

	cerver_http_set_send_pressure_min_rate (NULL, 1);
	test_check_true (!cerver_http_get_send_pressure_min_rate (NULL));

	pools_server_stop (server);

}

typedef struct PoolsReader {

	int fd;
	size_t read;

	// the bytes after which it stops once, for longer than the time before a response can be judged, 0 for never
	size_t stops;

} PoolsReader;

// takes 2^16 bytes, the piece of a stream, each 2^26 ns: far more than the least speed, and it ends after many judgements
static void *pools_reader_thread (void *reader_ptr) {

	PoolsReader *reader = (PoolsReader *) reader_ptr;

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	const struct timespec pause = { 0, POOLS_READER_PAUSE };

	ssize_t bytes = 0;
	while ((bytes = recv (reader->fd, piece, POOLS_LARGE_PIECE, 0)) > 0) {
		reader->read += (size_t) bytes;

		if (reader->stops && (reader->read >= reader->stops)) {
			reader->stops = 0;

			const struct timespec stop = { POOLS_PRESSURE_STOP, 0 };
			(void) nanosleep (&stop, NULL);
		}

		(void) nanosleep (&pause, NULL);
	}

	free (piece);

	return NULL;

}

// the connection of a response that ends is reset: its client has no room, so a FIN would wait behind what its socket has
// a response with its length only keeps its thread over a limit, that the first one takes
static void pools_pressure_reset (const char *request, const bool keeps) {

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	options.max_output_memory = 1;
	PoolsServer *server = pools_server_start (&options);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	int first = -1;
	if (!keeps) {
		first = pools_large_ask (server, request);
		pools_server_wait (server, pools_slow_completed, 1);
	}

	struct pollfd waits[POOLS_SLOW_THREADS];
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		waits[idx].fd = pools_large_ask (server, request);
		waits[idx].events = 0;
		waits[idx].revents = 0;

		pools_server_wait (server, pools_slow_working, idx + 1);
	}

	pools_expect (server, pools_slow_ok_request, pools_status_ok);
	test_check_unsigned_eq (pools_cuts (server), 1, NULL);

	// nobody reads: only a reset is told
	test_check_int_eq (
		poll (waits, POOLS_SLOW_THREADS, (int) test_milliseconds (POOLS_RESET_WAIT)), 1, "no connection was reset"
	);

	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		int error = 0;
		socklen_t size = sizeof (int);
		test_check_int_eq (getsockopt (waits[idx].fd, SOL_SOCKET, SO_ERROR, &error, &size), 0, NULL);
		test_check_int_eq (error, waits[idx].revents ? ECONNRESET : 0, NULL);

		(void) close (waits[idx].fd);
	}

	if (first >= 0) (void) close (first);

	pools_server_stop (server);

}

static void test_pools_pressure_reset (void) { pools_pressure_reset (pools_large_stream_request, true); }

static void test_pools_pressure_reset_length (void) { pools_pressure_reset (pools_large_request, false); }

// the first wait of each thread comes when its client had no room for a while, as its handler took a moment to write
// more: the clients are watched for two seconds all the same, however many requests wait, and one of the responses ends
// after them
static void test_pools_pressure_late (void) {

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	options.slow_queue_size = POOLS_LATE_WAITING;
	PoolsServer *server = pools_server_start (&options);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);
	__atomic_store_n (&pools_late_resumed, 0, __ATOMIC_SEQ_CST);

	int fds[POOLS_SLOW_THREADS];
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) fds[idx] = pools_large_ask (server, pools_late_request);
	pools_server_wait (server, pools_slow_working, POOLS_SLOW_THREADS);

	int waiting[POOLS_LATE_WAITING];
	for (unsigned int idx = 0; idx < POOLS_LATE_WAITING; idx++) waiting[idx] = pools_send (server, pools_slow_ok_request);
	pools_server_wait (server, pools_slow_queued, POOLS_LATE_WAITING);

	test_check (test_wait_counter (&pools_late_resumed, 1, TEST_WAIT_SECONDS) >= 1, NULL);
	const struct timespec watched = { POOLS_LATE_WATCHED / 1000, (POOLS_LATE_WATCHED % 1000) * 1000000L };
	(void) nanosleep (&watched, NULL);
	test_check_unsigned_eq (pools_cuts (server), 0, "a response ended before its client was watched");

	for (unsigned int idx = 0; idx < POOLS_LATE_WAITING; idx++) pools_expect_answer (waiting[idx], pools_status_ok);
	test_check (pools_cuts (server) >= 1, NULL);

	pools_pressure_stop (server, fds);

}

// the round trips of the clients that are far away, in microseconds: one that is near, one that is not, and one that is
// longer than what a response waits for
#define POOLS_FAR_NEAR						1000
#define POOLS_FAR_ROUND_TRIP				900000
#define POOLS_FAR_LONGEST					10000000
// the secs after which something is confirmed: with room, after a second of waiting and before the two and a half of the
// most; without it, after the two and a half in which one that is near is judged and before the four of one that is far
#define POOLS_FAR_CONFIRMS					2.0
#define POOLS_FAR_CLOSED_CONFIRMS			3.2
#define POOLS_FAR_NEVER						3600.0
// the secs before which the response of one that confirms nothing does not end, and the ones in which it does
#define POOLS_FAR_LEAST						3.5
#define POOLS_FAR_MOST						7.0

// the clients of a pool under pressure read, and what they take is only known later: no response ends before it is, and
// one does when nothing is ever confirmed
static void pools_pressure_far (const unsigned int round_trip, const bool known, const bool room, const double confirms) {

	const bool reads = (confirms < POOLS_FAR_NEVER);

	test_far_window = room ? TEST_FAR_WINDOW : 0;
	test_far_start (round_trip, known, confirms);

	int fds[POOLS_SLOW_THREADS];
	PoolsServer *server = pools_pressure_start (POOLS_READERS_NO_TIMEOUT, true, fds);
	const double start = test_wait_now ();
	const int waiting = pools_send (server, pools_slow_ok_request);

	PoolsReader readers[POOLS_SLOW_THREADS];
	pthread_t threads[POOLS_SLOW_THREADS];

	if (reads) {
		while (test_wait_now () < test_far_until) pools_pause ();
		test_check_unsigned_eq (pools_cuts (server), 0, "a response ended before what its client took was known");

		for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
			readers[idx].fd = fds[idx];
			readers[idx].read = 0;
			readers[idx].stops = 0;
			test_check_int_eq (pthread_create (&threads[idx], NULL, pools_reader_thread, &readers[idx]), 0, NULL);
		}
	}

	pools_expect_answer (waiting, pools_status_ok);
	const double took = test_wait_now () - start;

	for (unsigned int idx = 0; reads && (idx < POOLS_SLOW_THREADS); idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
		test_check_unsigned_gt (readers[idx].read, POOLS_LARGE_SIZE);
	}

	test_check_unsigned_eq (pools_cuts (server), reads ? 0 : 1, NULL);
	if (!reads) {
		test_check (took >= POOLS_FAR_LEAST, "a client that is far away was judged as one that is near");
		test_check (took < (POOLS_FAR_MOST * test_time_scale ()), "a response waited for all the distance of its client");
	}

	pools_pressure_stop (server, fds);

	// its threads read it until they end
	test_far_end ();
	test_far_window = TEST_FAR_WINDOW;

}

// the network of a client that is near is slow: it has room, and what it took is on its way
static void test_pools_pressure_far_room (void) {

	pools_pressure_far (POOLS_FAR_NEAR, true, true, POOLS_FAR_CONFIRMS);

}

static void test_pools_pressure_far (void) {

	pools_pressure_far (POOLS_FAR_ROUND_TRIP, true, false, POOLS_FAR_CLOSED_CONFIRMS);

}

// a distance that was not measured yet is the longest one
static void test_pools_pressure_far_unknown (void) {

	pools_pressure_far (POOLS_FAR_ROUND_TRIP, false, false, POOLS_FAR_CLOSED_CONFIRMS);

}

static void test_pools_pressure_far_stopped (void) {

	pools_pressure_far (POOLS_FAR_ROUND_TRIP, true, false, POOLS_FAR_NEVER);

}

// a client can not keep its thread with the distance that it tells
static void test_pools_pressure_far_longest (void) {

	pools_pressure_far (POOLS_FAR_LONGEST, true, false, POOLS_FAR_NEVER);

}

// a thread of the application, that is not one of any pool: it sends a large response and completes its request
static void *pools_held_thread (void *context_ptr) {

	CerverHttpContext *context = (CerverHttpContext *) context_ptr;

	char *large = pools_large_create ();
	if (cerver_http_response_send_text (context, large, POOLS_LARGE_SIZE)) {
		(void) __atomic_add_fetch (&pools_held_failed, 1, __ATOMIC_SEQ_CST);
	}
	free (large);

	(void) cerver_http_context_complete (context);

	return NULL;

}

// threads of the application send deferred responses to clients that do not read. The ones of the pool are busy in their
// handlers, that wait for no client, and a request waits: to end one of those responses would free none of them, so
// their waits are not counted with the ones of the pool
static void test_pools_pressure_held (void) {

	pools_gate_reset ();
	__atomic_store_n (&pools_held_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pools_held_failed, 0, __ATOMIC_SEQ_CST);

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	options.max_output_memory = 1;
	PoolsServer *server = pools_server_start (&options);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	// a whole response only keeps its thread over the limit, that this one takes
	const int first = pools_large_ask (server, pools_large_request);
	pools_server_wait (server, pools_slow_completed, 1);

	int fds[POOLS_SLOW_THREADS];
	pthread_t threads[POOLS_SLOW_THREADS];
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		__atomic_store_n (&pools_held_contexts[idx], NULL, __ATOMIC_SEQ_CST);
		fds[idx] = pools_large_ask (server, pools_held_request);
		test_check_unsigned_eq (test_wait_counter (&pools_held_started, idx + 1, TEST_WAIT_SECONDS), idx + 1, NULL);

		CerverHttpContext *context = NULL;
		while (!context) context = __atomic_load_n (&pools_held_contexts[idx], __ATOMIC_SEQ_CST);
		test_check_int_eq (pthread_create (&threads[idx], NULL, pools_held_thread, context), 0, NULL);
	}

	int busy[POOLS_SLOW_THREADS];
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) busy[idx] = pools_send (server, pools_slow_block_request);
	pools_gate_wait_for (POOLS_SLOW_THREADS);

	const int waiting = pools_send (server, pools_slow_ok_request);
	pools_server_wait (server, pools_slow_queued, 1);

	const struct timespec looked = { POOLS_PRESSURE_HELD, 0 };
	(void) nanosleep (&looked, NULL);
	test_check_unsigned_eq (pools_cuts (server), 0, "a response that a thread of the application sends ended");
	test_check_unsigned_eq (__atomic_load_n (&pools_held_failed, __ATOMIC_SEQ_CST), 0, NULL);

	pools_gate_open ();
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) pools_expect_answer (busy[idx], pools_status_ok);
	pools_expect_answer (waiting, pools_status_ok);

	// their clients leave, and the threads of the application complete their requests
	(void) close (first);
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) (void) close (fds[idx]);
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
	}

	pools_server_stop (server);

}

// the response that ends is the one of the client that does not read, never the one of who reads slowly
static void test_pools_pressure_reader (void) {

	int fds[POOLS_SLOW_THREADS];
	PoolsServer *server = pools_pressure_start (POOLS_READERS_NO_TIMEOUT, true, fds);

	PoolsReader reader = { fds[0], 0, 0 };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, pools_reader_thread, &reader), 0, NULL);

	pools_expect (server, pools_slow_ok_request, pools_status_ok);
	test_check_unsigned_eq (pools_cuts (server), 1, NULL);

	// its stream has its chunks too
	test_check_int_eq (pthread_join (thread_id, NULL), 0, NULL);
	test_check_unsigned_gt (reader.read, POOLS_LARGE_SIZE);

	pools_pressure_stop (server, fds);

}

// clients that read fast and stop for a moment keep all the threads of the pool: the request waits, and no response ends
static void test_pools_pressure_healthy (void) {

	int fds[POOLS_SLOW_THREADS];
	PoolsServer *server = pools_pressure_start (POOLS_READERS_NO_TIMEOUT, true, fds);

	PoolsReader readers[POOLS_SLOW_THREADS];
	pthread_t threads[POOLS_SLOW_THREADS];
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		readers[idx].fd = fds[idx];
		readers[idx].read = 0;
		readers[idx].stops = POOLS_LARGE_SIZE / 4;
		test_check_int_eq (pthread_create (&threads[idx], NULL, pools_reader_thread, &readers[idx]), 0, NULL);
	}

	pools_expect (server, pools_slow_ok_request, pools_status_ok);

	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
		test_check_unsigned_gt (readers[idx].read, POOLS_LARGE_SIZE);
	}

	test_check_unsigned_eq (pools_cuts (server), 0, "a client that reads lost its response");

	pools_pressure_stop (server, fds);

}

// each client reads a little at a time, many times in a second, from the start: under the least that is asked, a response
// ends for the request that waits, and over it none does
static void pools_pressure_drip (const size_t speed, const bool ends) {

	int fds[POOLS_SLOW_THREADS];
	PoolsServer *server = pools_pressure_start (POOLS_READERS_NO_TIMEOUT, true, fds);

	const int fd = pools_connect (server->port);
	test_check_true (send (fd, pools_slow_ok_request, strlen (pools_slow_ok_request), MSG_NOSIGNAL) > 0);

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	const double start = test_wait_now ();
	const double end = start + (ends ? (POOLS_DRIP_SECONDS * test_time_scale ()) : POOLS_DRIP_HEALTHY);

	size_t read = 0;
	bool answered = false;
	while (!answered && (test_wait_now () < end)) {
		const size_t due = (size_t) ((test_wait_now () - start) * (double) speed) - read;
		const size_t bytes = (due < POOLS_LARGE_PIECE) ? due : POOLS_LARGE_PIECE;

		for (unsigned int idx = 0; bytes && (idx < POOLS_SLOW_THREADS); idx++) {
			(void) recv (fds[idx], piece, bytes, MSG_DONTWAIT);
		}
		read += bytes;

		struct pollfd waits = { fd, POLLIN, 0 };
		answered = poll (&waits, 1, POOLS_DRIP_PACE) > 0;
	}

	test_check_bool_eq (answered, ends, "the request was answered");
	test_check_unsigned_eq (pools_cuts (server), ends ? 1 : 0, NULL);

	free (piece);
	(void) close (fd);

	pools_pressure_stop (server, fds);

}

static void test_pools_pressure_drip (void) { pools_pressure_drip (POOLS_DRIP_SLOW, true); }

static void test_pools_pressure_drip_enough (void) { pools_pressure_drip (POOLS_DRIP_ENOUGH, false); }

// takes a whole response of a connection that is kept: nothing comes after its end. It can be slow while its thread
// waits, and it is fast after that
static void pools_kept_take (const PoolsServer *server, const int fd, const size_t size, bool slow) {

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	const size_t length = strlen (pools_kept_end);
	double last = test_wait_now ();
	double due = 0;

	// what was left of the piece before is at the start of the next one, as the end can be in two of them
	size_t left = 0;
	size_t read = 0;
	bool ended = false;
	bool open = true;
	while (!ended && open) {
		slow = slow && (pools_slow_working (server) == POOLS_SLOW_THREADS);

		const double now = test_wait_now ();
		due += (now - last) * (slow ? POOLS_KEPT_SLOW : POOLS_KEPT_FAST);
		last = now;

		const size_t room = POOLS_LARGE_PIECE - left;
		const size_t takes = ((size_t) due > read) ? ((size_t) due - read) : 0;

		if (takes) {
			const ssize_t bytes = recv (fd, piece + left, (takes < room) ? takes : room, 0);
			open = (bytes > 0);

			if (open) {
				const size_t taken = left + (size_t) bytes;
				read += (size_t) bytes;

				left = (taken < length) ? taken : length;
				(void) memmove (piece, piece + taken - left, left);

				ended = (read > size) && (left == length) && !memcmp (piece, pools_kept_end, length);
			}
		}

		else pools_pause ();
	}

	free (piece);

	test_check (ended, "a client that takes its response of a connection that is kept lost it");

}

// a thread sends a response to a client that is slow, and then the next one of the same connection: it is watched from
// its own start, never with what its client took of the one before. The other thread of the pool is busy in its handler
static void pools_pressure_kept (const bool reads, const bool deferred) {

	pools_gate_reset ();
	__atomic_store_n (&pools_held_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pools_held_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pools_held_contexts[0], NULL, __ATOMIC_SEQ_CST);

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);
	cerver_http_set_send_pressure_min_rate (server->http_cerver, POOLS_KEPT_MIN_RATE);

	const int busy = pools_send (server, pools_slow_block_request);
	pools_gate_wait_for (1);

	const int fd = pools_large_ask (server, pools_kept_request);
	pools_server_wait (server, pools_slow_working, POOLS_SLOW_THREADS);

	// it is slow, and no request waits for its thread
	const double asked = test_wait_now ();
	pools_kept_take (server, fd, POOLS_KEPT_SIZE, true);
	test_check ((test_wait_now () - asked) >= POOLS_KEPT_WATCHED, "the first response did not wait for its client");
	pools_server_wait (server, pools_slow_working, 1);
	test_check_unsigned_eq (pools_cuts (server), 0, NULL);

	const char *next = deferred ? pools_held_request : pools_kept_next_request;
	const size_t length = strlen (next);
	test_check (send (fd, next, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	// this thread, that is not one of the pool, starts the response that was deferred: no one watches it until a thread of
	// the pool sends its body
	int piece = -1;
	if (deferred) {
		CerverHttpContext *held = NULL;
		const double end = test_wait_now () + (TEST_WAIT_SECONDS * test_time_scale ());
		while (!held && (test_wait_now () < end)) {
			held = __atomic_load_n (&pools_held_contexts[0], __ATOMIC_SEQ_CST);
			pools_pause ();
		}
		test_check_ptr (held);
		pools_server_wait (server, pools_slow_working, 1);

		test_check_unsigned_eq (cerver_http_response_stream_begin (held), 0, NULL);
		piece = pools_send (server, pools_piece_request);
	}

	pools_server_wait (server, pools_slow_working, POOLS_SLOW_THREADS);

	const double start = test_wait_now ();
	const int waiting = pools_send (server, pools_slow_ok_request);

	if (reads) pools_kept_take (server, fd, POOLS_LARGE_SIZE, false);

	pools_expect_answer (waiting, pools_status_ok);
	const double took = test_wait_now () - start;

	test_check_unsigned_eq (pools_cuts (server), reads ? 0 : 1, NULL);
	if (!reads) test_check (took >= POOLS_KEPT_WATCHED, "a response ended before its own client was watched");

	if (deferred) {
		pools_expect_answer (piece, pools_status_ok);
		test_check_unsigned_eq (__atomic_load_n (&pools_held_failed, __ATOMIC_SEQ_CST), reads ? 0 : 1, NULL);
	}

	(void) close (fd);

	pools_gate_open ();
	pools_expect_answer (busy, pools_status_ok);

	pools_server_stop (server);

}

static void test_pools_pressure_kept (void) { pools_pressure_kept (true, false); }

static void test_pools_pressure_kept_stopped (void) { pools_pressure_kept (false, false); }

static void test_pools_pressure_kept_deferred (void) { pools_pressure_kept (true, true); }

static void test_pools_pressure_kept_deferred_stopped (void) { pools_pressure_kept (false, true); }

// what each client takes of its response before it stops, that pays for a minute, and the secs that are watched then
#define POOLS_PAID_SIZE						(1 << 22)
#define POOLS_PAID_WATCHED					7
// a least rate with which the same bytes pay for less than half a second, and the secs in which a response ends then
#define POOLS_PAID_DEAR_RATE				(1 << 21)
#define POOLS_PAID_SOON						6.0

static void pools_paid_take (const int fd, const size_t size) {

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	size_t taken = 0;
	while (taken < size) {
		const size_t left = size - taken;
		const ssize_t bytes = recv (fd, piece, (left < POOLS_LARGE_PIECE) ? left : POOLS_LARGE_PIECE, 0);
		test_check (bytes > 0, "the start of a response did not arrive");
		taken += (size_t) bytes;
	}

	free (piece);

}

// the clients take a large part of their responses and stop, as the ones that use what they took: it pays for their
// silence, and no response ends, unless the cerver asks for more
static void pools_pressure_paid (const bool dear) {

	int fds[POOLS_SLOW_THREADS];
	PoolsServer *server = pools_pressure_start (POOLS_READERS_NO_TIMEOUT, true, fds);
	if (dear) cerver_http_set_send_pressure_min_rate (server->http_cerver, POOLS_PAID_DEAR_RATE);

	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) pools_paid_take (fds[idx], POOLS_PAID_SIZE);

	const double start = test_wait_now ();
	const int waiting = pools_send (server, pools_slow_ok_request);

	if (dear) {
		pools_expect_answer (waiting, pools_status_ok);
		test_check (
			(test_wait_now () - start) < (POOLS_PAID_SOON * test_time_scale ()),
			"a request waited for a client that did not pay what its cerver asks for"
		);
		test_check_unsigned_eq (pools_cuts (server), 1, NULL);
	}

	else {
		const struct timespec watched = { POOLS_PAID_WATCHED, 0 };
		(void) nanosleep (&watched, NULL);
		test_check_unsigned_eq (pools_cuts (server), 0, "a client lost its response in the time that it paid for");

		(void) close (waiting);
	}

	pools_pressure_stop (server, fds);

}

static void test_pools_pressure_paid (void) { pools_pressure_paid (false); }

static void test_pools_pressure_paid_dear (void) { pools_pressure_paid (true); }

// each client takes the first of its two responses, that leaves after the second request arrived: what it took of the one
// before gives no time to the one that it does not read
static void test_pools_pressure_paid_before (void) {

	pools_gate_reset ();

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	int fds[POOLS_SLOW_THREADS];
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) fds[idx] = pools_large_ask (server, pools_before_request);

	// the handler of the second one starts when the first one left
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) pools_paid_take (fds[idx], POOLS_BEFORE_SIZE);

	pools_gate_wait_for (POOLS_SLOW_THREADS);
	pools_gate_open ();

	const double start = test_wait_now ();
	pools_expect (server, pools_slow_ok_request, pools_status_ok);
	test_check (
		(test_wait_now () - start) < (POOLS_PAID_SOON * test_time_scale ()), "the response before paid for the next one"
	);
	test_check_unsigned_eq (pools_cuts (server), 1, NULL);

	pools_pressure_stop (server, fds);

}

// the end of the first response is in the kernel when the second one is looked at for the first time, and its client takes
// it after that: it does not pay for the second one either
static void test_pools_pressure_paid_behind (void) {

	pools_gate_reset ();

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);
	cerver_http_set_send_pressure_relief (server->http_cerver, true);

	int fds[POOLS_SLOW_THREADS];
	size_t taken[POOLS_SLOW_THREADS] = { 0 };
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		fds[idx] = pools_large_ask (server, pools_ahead_request);

		// a little at a time, until all of it left the cerver
		const double end = test_wait_now () + (TEST_WAIT_SECONDS * test_time_scale ());
		while ((pools_gate_count () == idx) && (test_wait_now () < end)) {
			if (taken[idx] < (POOLS_AHEAD_SIZE - POOLS_AHEAD_LEAST)) {
				pools_paid_take (fds[idx], POOLS_LARGE_PIECE);
				taken[idx] += POOLS_LARGE_PIECE;
			}

			pools_pause ();
		}
		pools_gate_wait_for (idx + 1);
		test_check (
			__atomic_load_n (&pools_after_queued, __ATOMIC_SEQ_CST) >= POOLS_AHEAD_LEAST,
			"the kernel has too little of the response before: the test does not show anything"
		);
	}

	pools_gate_open ();
	const int waiting = pools_send (server, pools_slow_ok_request);

	const struct timespec looked = { 0, POOLS_AHEAD_LOOKED };
	(void) nanosleep (&looked, NULL);

	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) pools_paid_take (fds[idx], POOLS_AHEAD_SIZE - taken[idx]);

	const double start = test_wait_now ();
	pools_expect_answer (waiting, pools_status_ok);
	test_check (
		(test_wait_now () - start) < (POOLS_AHEAD_SOON * test_time_scale ()),
		"the end of the response before paid for the next one"
	);
	test_check_unsigned_eq (pools_cuts (server), 1, NULL);

	pools_pressure_stop (server, fds);

}

// the send timeouts that the client of a large response takes to read it, the ones that it reads for when it is slow or it
// stops, and the most of them that a response takes
#define POOLS_RENEW_TIMES					5
#define POOLS_RENEW_MOST					2
#define POOLS_RENEW_PACE					10
// in send timeouts: when a request starts to wait and when it leaves, around the first look, and until when it is seen
#define POOLS_RENEW_PASSES_ASKS				0.5
#define POOLS_RENEW_PASSES_LEAVES			(1 + ((HTTP_CONNECTION_RENEW_LOOK / 2000.0) / test_time_scale ()))
#define POOLS_RENEW_PASSES					4.5
// and for how long a client reads before it stops, and the most that its response goes on then
#define POOLS_RENEW_STOPS					1.5
#define POOLS_RENEW_STOPS_LEFT				2.5
// the time of the request of a deferred response, between two send timeouts, and the one that its end is over by
#define POOLS_RENEW_DEFERRED				1250
#define POOLS_RENEW_DEFERRED_END			1.75

// who chose the send timeout of the cerver
typedef enum PoolsRenew {

	POOLS_RENEW_NOBODY			= 0,
	POOLS_RENEW_CERVER			= 1,
	POOLS_RENEW_HTTP			= 2

} PoolsRenew;

static void test_pools_renew_settings (void) {

	PoolsOptions options = pools_options_default ();
	PoolsServer *server = pools_server_start (&options);

	test_check_true (cerver_http_get_send_progress (server->http_cerver));
	cerver_http_set_send_progress (server->http_cerver, false);
	test_check_false (cerver_http_get_send_progress (server->http_cerver));

	test_check_unsigned_eq (
		cerver_http_get_send_max_milliseconds (server->http_cerver), CERVER_HTTP_DEFAULT_SEND_MAX_MILLISECONDS, NULL
	);
	cerver_http_set_send_max_milliseconds (server->http_cerver, 1000);
	test_check_unsigned_eq (cerver_http_get_send_max_milliseconds (server->http_cerver), 1000, NULL);
	cerver_http_set_send_max_milliseconds (server->http_cerver, 0);
	test_check_unsigned_eq (
		cerver_http_get_send_max_milliseconds (server->http_cerver), CERVER_HTTP_DEFAULT_SEND_MAX_MILLISECONDS, NULL
	);

	cerver_http_set_send_progress (NULL, true);
	test_check_false (cerver_http_get_send_progress (NULL));
	cerver_http_set_send_max_milliseconds (NULL, 1);
	test_check_unsigned_eq (cerver_http_get_send_max_milliseconds (NULL), 0, NULL);

	pools_server_stop (server);

}

// with a send timeout of a second
static PoolsServer *pools_renew_start_options (PoolsOptions *options, const bool relief, const unsigned int most) {

	options->default_send_timeout = (u32) test_time_scale ();

	PoolsServer *server = pools_server_start (options);
	cerver_http_set_send_pressure_relief (server->http_cerver, relief);
	if (most) cerver_http_set_send_max_milliseconds (server->http_cerver, most * 1000 * test_time_scale ());

	return server;

}

static PoolsServer *pools_renew_start (const bool relief, const unsigned int most) {

	PoolsOptions options = pools_options_default ();

	return pools_renew_start_options (&options, relief, most);

}

// a client reads the body of a response at some bytes per send timeout, until it ends or some of them pass
// returns what it read
static size_t pools_renew_read (const int fd, const size_t speed, const double times, double *took) {

	pools_large_header (fd, pools_status_ok);

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	const double scale = (double) test_time_scale ();
	const double start = test_wait_now ();

	size_t read = 0;
	bool open = true;
	while (open && (read < POOLS_LARGE_SIZE) && ((test_wait_now () - start) < (times * scale))) {
		const size_t due = (size_t) (((test_wait_now () - start) / scale) * (double) speed);

		if (due > read) {
			const size_t left = due - read;
			const ssize_t bytes = recv (fd, piece, (left < POOLS_LARGE_PIECE) ? left : POOLS_LARGE_PIECE, MSG_DONTWAIT);

			open = (bytes > 0) || ((bytes < 0) && (errno == EAGAIN));
			if (bytes > 0) read += (size_t) bytes;
			else (void) usleep (POOLS_RENEW_PACE * 1000);
		}

		else (void) usleep (POOLS_RENEW_PACE * 1000);
	}

	*took = (test_wait_now () - start) / scale;

	free (piece);

	return read;

}

// a client takes a large response for several send timeouts, much over the least that is asked
static void pools_renew (const char *request, const bool relief, const PoolsRenew chosen, const unsigned int most, const bool whole) {

	// chosen before the cerver starts: its loops read them
	PoolsOptions options = pools_options_default ();
	if (chosen == POOLS_RENEW_CERVER) options.chosen_send_timeout = 1;
	else if (chosen == POOLS_RENEW_HTTP) options.send_timeout = 1000;

	PoolsServer *server = pools_renew_start_options (&options, relief, most);

	const int fd = pools_large_ask (server, request);

	double took = 0;
	const size_t read = pools_renew_read (fd, POOLS_LARGE_SIZE / POOLS_RENEW_TIMES, 2 * POOLS_RENEW_TIMES, &took);

	// the pieces of a stream have bytes of their own too
	test_check_bool_eq (read >= POOLS_LARGE_SIZE, whole, "the response was whole");
	if (whole) test_check (took > (POOLS_RENEW_TIMES - 1), "the client did not take its time");

	(void) close (fd);

	pools_server_stop (server);

}

static void test_pools_renew (void) { pools_renew (pools_large_request, true, POOLS_RENEW_NOBODY, 0, true); }

// a file is sent by its loop too
static void test_pools_renew_file (void) {

	pools_large_file_create ();

	pools_renew (pools_large_file_request, true, POOLS_RENEW_NOBODY, 0, true);

	(void) remove (pools_large_name);

}

static void test_pools_renew_stream (void) { pools_renew (pools_large_stream_request, true, POOLS_RENEW_NOBODY, 0, true); }

// a client that takes its response, in less than the least that is asked
static void test_pools_renew_least (void) {

	PoolsServer *server = pools_renew_start (true, 0);
	cerver_http_set_send_pressure_min_rate (server->http_cerver, 4 * (POOLS_LARGE_SIZE / POOLS_RENEW_TIMES));

	const int fd = pools_large_ask (server, pools_large_request);

	double took = 0;
	const size_t read = pools_renew_read (fd, POOLS_LARGE_SIZE / POOLS_RENEW_TIMES, 2 * POOLS_RENEW_TIMES, &took);
	test_check (read < POOLS_LARGE_SIZE, "less than the least was enough");

	(void) close (fd);

	pools_server_stop (server);

}

// without the relief the send timeout is all the time of the response
static void test_pools_renew_off (void) { pools_renew (pools_large_request, false, POOLS_RENEW_NOBODY, 0, false); }

// and also when somebody chose it
static void test_pools_renew_chosen (void) {

	pools_renew (pools_large_request, true, POOLS_RENEW_CERVER, 0, false);
	pools_renew (pools_large_stream_request, true, POOLS_RENEW_HTTP, 0, false);

}

// a response that is not by pieces has a most time, and a stream does not while no request waits
static void test_pools_renew_most (void) {

	pools_renew (pools_large_request, true, POOLS_RENEW_NOBODY, POOLS_RENEW_MOST, false);

}

static void test_pools_renew_most_stream (void) {

	pools_renew (pools_large_stream_request, true, POOLS_RENEW_NOBODY, 1, true);

}

// a client that reads nothing has its time once more at the most, for what its kernel took
static void test_pools_renew_slow (void) {

	PoolsServer *server = pools_renew_start (true, 0);

	const int fd = pools_large_ask (server, pools_large_stream_request);
	pools_server_wait (server, pools_slow_working, 1);

	const double start = test_wait_now ();
	pools_server_wait (server, pools_slow_working, 0);
	const double took = (test_wait_now () - start) / test_time_scale ();
	test_check (took < 3.5, "a client that does not read had its time again and again");

	(void) close (fd);

	pools_server_stop (server);

}

// another thread sends a response that was deferred, for longer than its request has: it ends then, although its client
// takes it
static void test_pools_renew_deferred (void) {

	__atomic_store_n (&pools_held_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pools_held_contexts[0], NULL, __ATOMIC_SEQ_CST);
	__atomic_store_n (&pools_held_failed, 0, __ATOMIC_SEQ_CST);

	PoolsOptions options = pools_options_default ();
	options.request_timeout = POOLS_RENEW_DEFERRED;

	PoolsServer *server = pools_renew_start_options (&options, true, 0);

	const double start = test_wait_now ();
	const int fd = pools_large_ask (server, pools_held_request);
	(void) test_wait_counter (&pools_held_started, 1, TEST_WAIT_SECONDS);

	// its stream starts before the other thread writes in it
	CerverHttpContext *held = NULL;
	while (!(held = __atomic_load_n (&pools_held_contexts[0], __ATOMIC_SEQ_CST))) (void) usleep (1000);
	test_check_unsigned_eq (cerver_http_response_stream_begin (held), 0, NULL);

	// one piece that is as long as the response: its send has its time again more than once. The other thread reads it
	// before it writes, so it sees all of what this one did
	__atomic_store_n (&pools_held_piece, POOLS_LARGE_SIZE, __ATOMIC_SEQ_CST);
	const int piece = pools_send (server, pools_piece_request);

	double took = 0;
	const size_t read = pools_renew_read (fd, POOLS_LARGE_SIZE / POOLS_RENEW_TIMES, 2 * POOLS_RENEW_TIMES, &took);
	test_check (read < POOLS_LARGE_SIZE, "a deferred response was longer than its request");

	// its last time was not the one of a send
	(void) test_wait_counter (&pools_held_failed, 1, TEST_WAIT_SECONDS);
	test_check_unsigned_eq (__atomic_load_n (&pools_held_failed, __ATOMIC_SEQ_CST), 1, NULL);
	test_check (
		(pools_held_end - start) < (POOLS_RENEW_DEFERRED_END * (double) test_time_scale ()),
		"a deferred response went on after the time of its request"
	);

	__atomic_store_n (&pools_held_piece, POOLS_LARGE_PIECE, __ATOMIC_SEQ_CST);

	(void) close (piece);
	(void) close (fd);

	pools_server_stop (server);

}

static void *pools_renew_stop_thread (void *cerver_ptr) {

	(void) cerver_shutdown ((Cerver *) cerver_ptr);

	return NULL;

}

// a cerver that stops does not give its time again to a response, also when its client takes it
static void pools_renew_stop (const char *request) {

	PoolsServer *server = pools_renew_start (true, 0);
	cerver_set_drain_timeout (server->cerver, POOLS_STOP_TIMEOUT * (u32) test_time_scale ());

	const int fd = pools_large_ask (server, request);

	// one that was not taken yet has no response
	char first = 0;
	test_check (recv (fd, &first, 1, MSG_PEEK) == 1, "the response did not start");

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, pools_renew_stop_thread, server->cerver), 0, NULL);

	double took = 0;
	const size_t read = pools_renew_read (fd, POOLS_LARGE_SIZE / (2 * POOLS_RENEW_TIMES), 3 * POOLS_RENEW_TIMES, &took);
	test_check (read < POOLS_LARGE_SIZE, "a response had its time again in a cerver that stops");

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	(void) close (fd);

	pools_server_join (server);
	pools_server_end (server);

}

static void test_pools_renew_stop (void) {

	pools_renew_stop (pools_large_request);
	// the thread that waits for its client ends too
	pools_renew_stop (pools_large_stream_request);

}

// once the most time of the streams passed, one of them ends for the request that waits for its thread, and no client was
// under the least
static void test_pools_renew_most_waits (void) {

	PoolsServer *server = pools_renew_start (true, 1);
	// a request waits for as long as it has to
	cerver_http_pool_set_wait_timeout (server->slow, POOLS_READERS_NO_TIMEOUT);

	int fds[POOLS_SLOW_THREADS];
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		fds[idx] = pools_large_ask (server, pools_large_stream_request);
		pools_server_wait (server, pools_slow_working, idx + 1);
	}

	const int fd = pools_connect (server->port);
	test_check_true (send (fd, pools_slow_ok_request, strlen (pools_slow_ok_request), MSG_NOSIGNAL) > 0);

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	const double scale = (double) test_time_scale ();
	const double start = test_wait_now ();

	size_t read = 0;
	bool answered = false;
	while (!answered && ((test_wait_now () - start) < (POOLS_RENEW_TIMES * scale))) {
		const size_t due = (size_t) (((test_wait_now () - start) / scale) * (POOLS_LARGE_SIZE / (4 * POOLS_RENEW_TIMES))) - read;
		const size_t bytes = (due < POOLS_LARGE_PIECE) ? due : POOLS_LARGE_PIECE;

		for (unsigned int idx = 0; bytes && (idx < POOLS_SLOW_THREADS); idx++) (void) recv (fds[idx], piece, bytes, MSG_DONTWAIT);
		read += bytes;

		struct pollfd waits = { fd, POLLIN, 0 };
		answered = poll (&waits, 1, POOLS_RENEW_PACE) > 0;
	}

	test_check (answered, "no stream ended for the request that waits");
	test_check_unsigned_eq (pools_cuts (server), 0, NULL);

	free (piece);
	(void) close (fd);

	pools_pressure_stop (server, fds);

}

static bool pools_renew_needs_held = false;

static void pools_renew_needs_work (void *started_ptr) {

	test_counter_add ((unsigned int *) started_ptr);

	while (__atomic_load_n (&pools_renew_needs_held, __ATOMIC_SEQ_CST)) (void) usleep (1000);

}

// a request that is in the queue waits for a thread only when none of them is free
static void test_pools_renew_needs (void) {

	Thpool *thpool = thpool_create (POOLS_SLOW_THREADS);
	test_check_ptr (thpool);

	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);
	test_check_false (http_pressure_needs_thread (thpool));

	unsigned int started = 0;
	__atomic_store_n (&pools_renew_needs_held, true, __ATOMIC_SEQ_CST);
	for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
		test_check_int_eq (thpool_add_work (thpool, pools_renew_needs_work, &started), 0, NULL);
	}
	test_check_unsigned_eq (test_wait_counter (&started, POOLS_SLOW_THREADS, TEST_WAIT_SECONDS), POOLS_SLOW_THREADS, NULL);
	test_check_false (http_pressure_needs_thread (thpool));

	test_check_int_eq (thpool_add_work (thpool, pools_renew_needs_work, &started), 0, NULL);
	test_check_true (http_pressure_needs_thread (thpool));

	// with one thread more, that is free and did not take it yet
	thpool->n_threads += 1;
	test_check_false (http_pressure_needs_thread (thpool));
	thpool->n_threads -= 1;

	__atomic_store_n (&pools_renew_needs_held, false, __ATOMIC_SEQ_CST);
	(void) test_wait_counter (&started, POOLS_SLOW_THREADS + 1, TEST_WAIT_SECONDS);
	thpool_destroy (thpool);

}

// a stream passed its most time while another job has the last thread and one more waits, only until the first look was
// done: it does not end for it
static void test_pools_renew_most_passes (void) {

	PoolsServer *server = pools_renew_start (true, 1);

	const int fd = pools_large_ask (server, pools_large_stream_request);
	pools_server_wait (server, pools_slow_working, 1);

	char *piece = (char *) malloc (POOLS_LARGE_PIECE);
	test_check_ptr (piece);

	const double scale = (double) test_time_scale ();
	const double start = test_wait_now ();

	unsigned int started = 0;
	size_t read = 0;
	bool asked = false;
	bool left = false;
	double now = 0;
	while ((now = ((test_wait_now () - start) / scale)) < POOLS_RENEW_PASSES) {
		const size_t due = (size_t) (now * (POOLS_LARGE_SIZE / (2 * POOLS_RENEW_TIMES)));
		if (due > read) {
			const ssize_t bytes = recv (fd, piece, ((due - read) < POOLS_LARGE_PIECE) ? (due - read) : POOLS_LARGE_PIECE, MSG_DONTWAIT);
			if (bytes > 0) read += (size_t) bytes;
		}

		if (!asked && (now > POOLS_RENEW_PASSES_ASKS)) {
			__atomic_store_n (&pools_renew_needs_held, true, __ATOMIC_SEQ_CST);
			for (unsigned int idx = 0; idx < POOLS_SLOW_THREADS; idx++) {
				test_check_int_eq (thpool_add_work (server->slow->thpool, pools_renew_needs_work, &started), 0, NULL);
			}
			asked = true;
		}

		else if (!left && (now > POOLS_RENEW_PASSES_LEAVES)) {
			test_check_unsigned_eq (pools_slow_queued (server), 1, "nobody waited at the first look");
			__atomic_store_n (&pools_renew_needs_held, false, __ATOMIC_SEQ_CST);
			left = true;
		}

		(void) usleep (POOLS_RENEW_PACE * 1000);
	}

	test_check_unsigned_eq (pools_slow_working (server), 1, "a stream ended for a request that waited for a while");

	free (piece);
	(void) close (fd);

	pools_server_stop (server);

}

// a client that took a part of its response in time and then stops has one more send timeout at the most
static void test_pools_renew_stops_reading (void) {

	PoolsServer *server = pools_renew_start (true, 0);

	const int fd = pools_large_ask (server, pools_large_stream_request);
	pools_server_wait (server, pools_slow_working, 1);

	double took = 0;
	const size_t read = pools_renew_read (fd, POOLS_LARGE_SIZE / POOLS_RENEW_TIMES, POOLS_RENEW_STOPS, &took);
	test_check (read < POOLS_LARGE_SIZE, "the response ended before its client stopped");

	const double start = test_wait_now ();
	pools_server_wait (server, pools_slow_working, 0);
	const double left = (test_wait_now () - start) / test_time_scale ();
	test_check (left < POOLS_RENEW_STOPS_LEFT, "a client that stopped had its time again and again");

	(void) close (fd);

	pools_server_stop (server);

}

static unsigned int pools_descriptors (void) {

	unsigned int count = 0;

	DIR *directory = opendir ("/proc/self/fd");
	test_check_ptr (directory);

	while (readdir (directory)) count += 1;

	(void) closedir (directory);

	return count;

}

// a cerver that stops ends in the time of its drain with clients that never read: their files are closed, and what they
// kept is released before their connections are closed by them
static void test_pools_readers_stop (void) {

	pools_large_file_create ();

	const unsigned int descriptors = pools_descriptors ();

	PoolsOptions options = pools_options_default ();
	options.send_timeout = POOLS_READERS_NO_TIMEOUT;
	PoolsServer *server = pools_server_start (&options);
	cerver_set_drain_timeout (server->cerver, POOLS_SHORT_DRAIN_TIMEOUT);

	int fds[POOLS_READERS];
	for (unsigned int idx = 0; idx < POOLS_READERS; idx++) {
		fds[idx] = pools_large_ask (server, (idx & 1) ? pools_large_file_request : pools_large_request);

		pools_server_wait (server, pools_slow_completed, idx + 1);
	}

	test_check_unsigned_eq (pools_held_files (server), POOLS_READERS / 2, NULL);

	const double started = test_wait_now ();
	pools_server_stop (server);
	test_check_true ((test_wait_now () - started) < (double) (
		POOLS_SHORT_DRAIN_TIMEOUT + CERVER_DRAIN_GRACE_TIMEOUT + (POOLS_WAIT_TIMEOUT * test_time_scale ())
	));

	// only the sockets of the clients are left
	test_check_unsigned_eq (pools_descriptors (), descriptors + POOLS_READERS, NULL);

	for (unsigned int idx = 0; idx < POOLS_READERS; idx++) (void) close (fds[idx]);

	(void) remove (pools_large_name);

}

#pragma endregion

// the tests of the clients that ask for a large response and do not read it
static void pools_tests_readers (void) {

	(void) alarm (POOLS_ALARM * test_time_scale ());

	test_run (test_pools_readers_body);
	test_run (test_pools_readers_file);
	test_run (test_pools_readers_stream);
	test_run (test_pools_readers_limit);
	test_run (test_pools_readers_limit_files);
	test_run (test_pools_readers_limit_video);
	test_run (test_pools_readers_limit_cervers);
	test_run (test_pools_readers_pipeline);
	test_run (test_pools_readers_pipeline_small);
	test_run (test_pools_readers_timeout);
	test_run (test_pools_readers_drain);
	test_run (test_pools_readers_stop);
	test_run (test_pools_pressure);
	test_run (test_pools_pressure_reset);
	test_run (test_pools_pressure_reset_length);
	test_run (test_pools_pressure_held);
	test_run (test_pools_pressure_off);
	test_run (test_pools_pressure_min_rate);
	test_run (test_pools_pressure_late);
	test_run (test_pools_pressure_far_room);
	test_run (test_pools_pressure_far);
	test_run (test_pools_pressure_far_unknown);
	test_run (test_pools_pressure_far_stopped);
	test_run (test_pools_pressure_far_longest);
	test_run (test_pools_pressure_reader);
	test_run (test_pools_pressure_healthy);
	test_run (test_pools_pressure_drip);
	test_run (test_pools_pressure_drip_enough);
	test_run (test_pools_pressure_kept);
	test_run (test_pools_pressure_kept_stopped);
	test_run (test_pools_pressure_kept_deferred);
	test_run (test_pools_pressure_kept_deferred_stopped);
	test_run (test_pools_pressure_paid);
	test_run (test_pools_pressure_paid_dear);
	test_run (test_pools_pressure_paid_before);
	test_run (test_pools_pressure_paid_behind);

	test_run (test_pools_renew_settings);
	test_run (test_pools_renew);
	test_run (test_pools_renew_stream);
	test_run (test_pools_renew_least);
	test_run (test_pools_renew_off);
	test_run (test_pools_renew_chosen);
	test_run (test_pools_renew_slow);
	test_run (test_pools_renew_most);
	test_run (test_pools_renew_most_stream);
	test_run (test_pools_renew_most_waits);
	test_run (test_pools_renew_deferred);
	test_run (test_pools_renew_stop);
	test_run (test_pools_renew_file);
	test_run (test_pools_renew_needs);
	test_run (test_pools_renew_most_passes);
	test_run (test_pools_renew_stops_reading);

	(void) alarm (0);

}

// the tests of the routes that cerver answers
static void pools_tests_routes (void) {

	// a hang fails the suite instead of blocking it forever
	(void) alarm (POOLS_ALARM * test_time_scale ());

	test_run (test_pools_health);

	(void) alarm (0);

}

// the tests of the pools of the event loops
static void pools_tests_events (void) {

	(void) alarm (POOLS_ALARM * test_time_scale ());

	test_run (test_pools_threads);
	test_run (test_pools_kept);
	test_run (test_pools_alternate);
	test_run (test_pools_isolation);
	test_run (test_pools_wait);
	test_run (test_pools_drain);
	test_run (test_pools_drain_short);
	test_run (test_pools_ready_stopping);
	test_run (test_pools_drain_reject);
	test_run (test_pools_drain_reject_web_socket);
	test_run (test_pools_wait_web_socket);
	test_run (test_pools_health_busy);

	(void) alarm (0);

}

void http_tests_pools (void) {

	(void) printf ("Testing HTTP pools...\n");

	(void) alarm (POOLS_ALARM * test_time_scale ());

	test_run (test_pools_create);
	test_run (test_pools_setters);
	test_run (test_pools_limit);
	test_run (test_pools_resolve);
	test_run (test_pools_unknown_endpoint);
	test_run (test_pools_unknown_group);
	test_run (test_pools_unknown_route);
	test_run (test_pools_unknown_long);
	test_run (test_pools_health_removed);

	(void) alarm (0);

	pools_tests_events ();

	pools_tests_readers ();

	pools_tests_routes ();

	(void) printf ("Done!\n");

}
