#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <netinet/in.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <cerver/types/string.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>

#include <cerver/connection/connection.h>
#include <cerver/handler/handler.h>
#include <cerver/network/socket.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limiter.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/middleware.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "http.h"

// the deferred responses (http_receive_defer ()): the handlers of the test leave their requests to the threads of an
// application, that answer them while their handlers return, long after them, or never in time. Every response has the
// number of its request, so the bytes of another one are always seen

// the ports after the ones of the remote authentication
#define DEFERRED_PORT_BASE					((1 << 13) + (1 << 12) + (1 << 11) + (1 << 7))

#define DEFERRED_THREADS					(1 << 3)
#define DEFERRED_WORKERS					(1 << 4)
#define DEFERRED_JOBS						(1 << 12)

// the requests of the race of the return of the handler with the completion
#define DEFERRED_RACE_CLIENTS				(1 << 3)
#define DEFERRED_RACE_ROUNDS				(1 << 9)
#define DEFERRED_RACE_ROUNDS_THREADS		(1 << 7)
// the requests that a client sends at once
#define DEFERRED_PIPELINED					3

// the requests that wait together, many more than the threads
#define DEFERRED_WAITING					1000
// the fds of both sides of them, and the other ones of the process
#define DEFERRED_FDS						(1 << 12)

// the race of the deadline with a writer
// one for each thread of the application: their responses are written at the same time, none waits for a thread
#define DEFERRED_WRITERS					DEFERRED_WORKERS
#define DEFERRED_WRITER_ROUNDS				(1 << 3)
#define DEFERRED_WRITER_PIECES				(1 << 4)
// the microseconds between two pieces of the slowest writer: the deadline is seen in the ticks of the loop
#define DEFERRED_WRITER_PAUSE				(1 << 15)
#define DEFERRED_WRITER_TIMEOUT				(1 << 5)
#define DEFERRED_NEIGHBORS					(1 << 2)

// each request is answered from the start to after its deadline, and one of each two clients leaves then;
// an event loop sees a deadline in the next one of its ticks, that do not have the scale of the slow tests
#define DEFERRED_EDGE_CLIENTS				DEFERRED_WORKERS
#define DEFERRED_EDGE_ROUNDS				(1 << 5)
#define DEFERRED_EDGE_TIMEOUT				(1 << 5)
#define DEFERRED_EDGE_LATE					(1 << 9)
#define DEFERRED_EDGE_STEP					37
// a busy machine can answer all of them late: they are sent again until some of them are in time
#define DEFERRED_EDGE_ATTEMPTS				(1 << 2)
// the most of them whose connection is closed without an answer
#define DEFERRED_EDGE_UNANSWERED			(1 << 3)

#define DEFERRED_SHORT_TIMEOUT				(1 << 6)
#define DEFERRED_LATE_MILLISECONDS			(1 << 9)
#define DEFERRED_SETTLE_MILLISECONDS		(1 << 8)
#define DEFERRED_DRAIN_TIMEOUT				1
// the seconds that a stop takes after its notice, less than the grace of the cerver
#define DEFERRED_STOP_SECONDS				3
// after the time that the 503 of a stop has
#define DEFERRED_STOP_LATE_MILLISECONDS		1500

// the response that a client does not read: its socket has no place for the one behind it
#define DEFERRED_BEHIND_SIZE				(1 << 18)
#define DEFERRED_BEHIND_BUFFER				(1 << 20)
#define DEFERRED_FULL_BUFFER				(1 << 12)

#define DEFERRED_PIECE_SIZE					(1 << 6)
#define DEFERRED_REQUEST_SIZE				(1 << 10)
#define DEFERRED_RESPONSE_SIZE				(1 << 14)
#define DEFERRED_HEADERS_SIZE				(1 << 12)

#define DEFERRED_LISTEN_ATTEMPTS			(1 << 9)
#define DEFERRED_LISTEN_INTERVAL			(1 << 12)
#define DEFERRED_MICROSECONDS				1000
#define DEFERRED_NANOSECONDS				1e9

#define DEFERRED_STATUS_OFFSET				9

typedef enum DeferredWork {

	// answers and completes at once
	DEFERRED_WORK_ANSWER		= 0,
	// completes without an answer
	DEFERRED_WORK_NOTHING		= 1,
	// writes a stream slowly, around the deadline of its request
	DEFERRED_WORK_STREAM		= 2,
	// answer with the functions that write the header without the list of a response
	DEFERRED_WORK_JSON			= 3,
	DEFERRED_WORK_TEXT			= 4,
	// like them, around the deadline of its request
	DEFERRED_WORK_EDGE			= 5,
	// answers with a body that its client takes for longer than the send timeout
	DEFERRED_WORK_LARGE			= 6

} DeferredWork;

typedef struct DeferredJob {

	const HttpReceive *receive;
	unsigned int id;
	DeferredWork work;

} DeferredJob;

typedef struct DeferredServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} DeferredServer;

typedef struct DeferredClient {

	u16 port;
	unsigned int id;
	unsigned int rounds;
	bool *running;

} DeferredClient;

static u16 deferred_port = DEFERRED_PORT_BASE;

// the threads of the pool of the next cervers
static unsigned int deferred_threads = DEFERRED_THREADS;

static unsigned int deferred_held = 0;
static unsigned int deferred_answered = 0;
static unsigned int deferred_after = 0;
static unsigned int deferred_completed = 0;
static unsigned int deferred_late = 0;
static unsigned int deferred_unanswered = 0;
static unsigned int deferred_deleted = 0;
static unsigned int deferred_notices[HTTP_DEFERRED_ABANDON_STOP + 1] = { 0 };

#pragma region application

// the queue of the threads of the application
static DeferredJob deferred_jobs[DEFERRED_JOBS];
static unsigned int deferred_first = 0;
static unsigned int deferred_last = 0;
static bool deferred_working = false;
static pthread_mutex_t deferred_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t deferred_cond = PTHREAD_COND_INITIALIZER;
static pthread_t deferred_workers[DEFERRED_WORKERS];

// the requests that wait until the test completes them
static DeferredJob deferred_waiting[DEFERRED_WAITING];

// how the notice of the time answers, only in its test
static DeferredWork deferred_notice_work = DEFERRED_WORK_NOTHING;

static void deferred_push (const HttpReceive *receive, const unsigned int id, const DeferredWork work) {

	(void) pthread_mutex_lock (&deferred_mutex);

	const DeferredJob job = { receive, id, work };
	deferred_jobs[deferred_last % DEFERRED_JOBS] = job;
	deferred_last += 1;

	(void) pthread_cond_signal (&deferred_cond);
	(void) pthread_mutex_unlock (&deferred_mutex);

}

static void deferred_sleep (const unsigned int milliseconds) {

	(void) usleep ((useconds_t) (test_milliseconds (milliseconds) * DEFERRED_MICROSECONDS));

}

static void deferred_answer (const HttpReceive *receive, const unsigned int id) {

	char json[DEFERRED_PIECE_SIZE];
	(void) snprintf (json, sizeof (json), "{\"id\": %u}", id);

	(void) http_response_json_custom_send (receive, HTTP_STATUS_OK, json);

}

static void deferred_render (const HttpReceive *receive, const unsigned int id, const DeferredWork work) {

	char json[DEFERRED_PIECE_SIZE];
	const size_t length = (size_t) snprintf (json, sizeof (json), "{\"id\": %u}", id);

	if (work == DEFERRED_WORK_JSON) (void) http_response_render_json (receive, HTTP_STATUS_OK, json, length);
	else (void) http_response_render_text (receive, HTTP_STATUS_OK, json, length);

}

// a body that a client takes for some send timeouts: a thread of the application sends it, and not the one that
// handled its request
#define DEFERRED_LARGE_SIZE					((size_t) 1 << 24)

static unsigned int deferred_large_sent = 0;
static unsigned int deferred_large_failed = 0;

static void deferred_large (const HttpReceive *receive) {

	char *body = (char *) malloc (DEFERRED_LARGE_SIZE);
	test_check_ptr (body);
	(void) memset (body, 'a', DEFERRED_LARGE_SIZE);

	if (http_response_render_text (receive, HTTP_STATUS_OK, body, DEFERRED_LARGE_SIZE)) {
		test_counter_add (&deferred_large_failed);
	}

	else {
		test_counter_add (&deferred_large_sent);
	}

	free (body);

}

static void deferred_complete (const HttpReceive *receive) {

	if (http_receive_complete (receive)) test_counter_add (&deferred_late);
	else test_counter_add (&deferred_completed);

}

static void deferred_stream (const HttpReceive *receive, const unsigned int id) {

	char piece[DEFERRED_PIECE_SIZE];
	const int length = snprintf (piece, sizeof (piece), "id=%u;", id);

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	(void) http_response_stream_begin (receive, response);
	http_response_delete (response);

	for (unsigned int idx = 0; idx < DEFERRED_WRITER_PIECES; idx++) {
		(void) http_response_stream_write (receive, piece, (size_t) length);
		(void) usleep ((useconds_t) (
			(DEFERRED_WRITER_PAUSE / DEFERRED_WRITER_PIECES) * (id % DEFERRED_WRITER_PIECES) * test_time_scale ()
		));
	}

	(void) http_response_stream_end (receive);

}

static void deferred_edge_sleep (const unsigned int id) {

	const unsigned int milliseconds = (id * DEFERRED_EDGE_STEP)
		% (unsigned int) (test_milliseconds (DEFERRED_EDGE_TIMEOUT) + DEFERRED_EDGE_LATE);

	(void) usleep ((useconds_t) (milliseconds * DEFERRED_MICROSECONDS));

}

static void deferred_job_run (const DeferredJob *job) {

	switch (job->work) {
		case DEFERRED_WORK_ANSWER: deferred_answer (job->receive, job->id); break;
		case DEFERRED_WORK_STREAM: deferred_stream (job->receive, job->id); break;
		case DEFERRED_WORK_JSON:
		case DEFERRED_WORK_TEXT: deferred_render (job->receive, job->id, job->work); break;
		case DEFERRED_WORK_EDGE:
			deferred_edge_sleep (job->id);
			deferred_render (job->receive, job->id, (job->id % DEFERRED_PIPELINED) ? DEFERRED_WORK_JSON : DEFERRED_WORK_TEXT);
			break;
		case DEFERRED_WORK_LARGE: deferred_large (job->receive); break;
		default: break;
	}

	deferred_complete (job->receive);

}

static void *deferred_worker (void *args) {

	(void) args;

	(void) pthread_mutex_lock (&deferred_mutex);

	while (deferred_working || (deferred_first != deferred_last)) {
		if (deferred_first != deferred_last) {
			const DeferredJob job = deferred_jobs[deferred_first % DEFERRED_JOBS];
			deferred_first += 1;

			(void) pthread_mutex_unlock (&deferred_mutex);
			deferred_job_run (&job);
			(void) pthread_mutex_lock (&deferred_mutex);
		}

		else {
			(void) pthread_cond_wait (&deferred_cond, &deferred_mutex);
		}
	}

	(void) pthread_mutex_unlock (&deferred_mutex);

	return NULL;

}

static void deferred_workers_start (void) {

	deferred_working = true;

	for (unsigned int idx = 0; idx < DEFERRED_WORKERS; idx++) {
		test_check_int_eq (pthread_create (&deferred_workers[idx], NULL, deferred_worker, NULL), 0, NULL);
	}

}

static void deferred_workers_end (void) {

	(void) pthread_mutex_lock (&deferred_mutex);
	deferred_working = false;
	(void) pthread_cond_broadcast (&deferred_cond);
	(void) pthread_mutex_unlock (&deferred_mutex);

	for (unsigned int idx = 0; idx < DEFERRED_WORKERS; idx++) {
		test_check_int_eq (pthread_join (deferred_workers[idx], NULL), 0, NULL);
	}

}

static void deferred_counters_reset (void) {

	__atomic_store_n (&deferred_held, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&deferred_answered, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&deferred_after, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&deferred_completed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&deferred_late, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&deferred_deleted, 0, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; idx <= HTTP_DEFERRED_ABANDON_STOP; idx++) {
		__atomic_store_n (&deferred_notices[idx], 0, __ATOMIC_SEQ_CST);
	}

}

#pragma endregion

#pragma region handlers

static unsigned int deferred_request_id (const HttpRequest *request) {

	const String *id = http_request_get_param_at_idx (request, 0);

	return id ? (unsigned int) atoi (id->str) : 0;

}

static void deferred_open (const HttpReceive *receive, const HttpRequest *request) {

	deferred_answer (receive, deferred_request_id (request));

}

static void *deferred_other_thread_work (void *receive_ptr) {

	return http_receive_defer ((const HttpReceive *) receive_ptr) ? receive_ptr : NULL;

}

static void deferred_notice (const HttpDeferredAbandon reason, void *args);
static void deferred_delete (void *args);

// its response is sent later, by a thread of the application
static void deferred_large_handler (const HttpReceive *receive, const HttpRequest *request) {

	void *args = malloc (sizeof (unsigned int));
	test_check_unsigned_eq (http_receive_defer_with (receive, deferred_notice, args, deferred_delete), 0, NULL);

	deferred_push (receive, deferred_request_id (request), DEFERRED_WORK_LARGE);

}

// only the thread of the handler defers its response
static void deferred_other_thread (const HttpReceive *receive, const HttpRequest *request) {

	pthread_t thread;
	void *rejected = NULL;
	test_check_int_eq (pthread_create (&thread, NULL, deferred_other_thread_work, (void *) receive), 0, NULL);
	test_check_int_eq (pthread_join (thread, &rejected), 0, NULL);
	test_check (rejected == (const void *) receive, "another thread deferred the response");

	deferred_answer (receive, deferred_request_id (request));

}

// the response of a body that is read by pieces is not deferred
static void deferred_pieces (const HttpReceive *receive, const HttpRequest *request) {

	test_check_unsigned_eq (http_receive_defer (receive), 1, "a body by pieces");

	char piece[DEFERRED_PIECE_SIZE];
	while (http_request_body_read ((HttpRequest *) request, piece, sizeof (piece)) > 0);

	deferred_answer (receive, deferred_request_id (request));

}

// the handler completes its own request before it returns
static void deferred_inline (const HttpReceive *receive, const HttpRequest *request) {

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	test_check_unsigned_eq (http_receive_defer (receive), 1, "a second time");

	deferred_answer (receive, deferred_request_id (request));
	deferred_complete (receive);

}

// the application completes it before, while or after the handler returns
static void deferred_race (const HttpReceive *receive, const HttpRequest *request) {

	const unsigned int id = deferred_request_id (request);

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	const DeferredWork works[] = { DEFERRED_WORK_ANSWER, DEFERRED_WORK_JSON, DEFERRED_WORK_TEXT };
	deferred_push (receive, id, works[(id / DEFERRED_PIPELINED) % (sizeof (works) / sizeof (DeferredWork))]);

	if (id % DEFERRED_PIPELINED) {
		for (volatile unsigned int spin = 0; spin < ((id * DEFERRED_PIECE_SIZE) % DEFERRED_RESPONSE_SIZE); spin = spin + 1);
	}

}

static void deferred_nothing (const HttpReceive *receive, const HttpRequest *request) {

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	deferred_push (receive, deferred_request_id (request), DEFERRED_WORK_NOTHING);

}

static void deferred_writer (const HttpReceive *receive, const HttpRequest *request) {

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	deferred_push (receive, deferred_request_id (request), DEFERRED_WORK_STREAM);

}

static void deferred_edge (const HttpReceive *receive, const HttpRequest *request) {

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	deferred_push (receive, deferred_request_id (request), DEFERRED_WORK_EDGE);

}

// cerver already took the output when it tells that the time ended, but its 503 can still wait: with threads it is
// written after the notice, and with event loops when the socket has place; an answer from here would leave before it
static void deferred_notice (const HttpDeferredAbandon reason, void *args) {

	test_check_ptr (args);

	if ((reason == HTTP_DEFERRED_ABANDON_TIMEOUT) && (deferred_notice_work != DEFERRED_WORK_NOTHING)) {
		deferred_render (deferred_waiting[1].receive, 1, deferred_notice_work);
	}

	test_counter_add (&deferred_notices[reason]);

}

static void deferred_delete (void *args) {

	free (args);
	test_counter_add (&deferred_deleted);

}

// the test completes it
static void deferred_hold (const HttpReceive *receive, const HttpRequest *request) {

	const unsigned int id = deferred_request_id (request);

	void *args = malloc (sizeof (unsigned int));
	test_check_unsigned_eq (http_receive_defer_with (receive, deferred_notice, args, deferred_delete), 0, NULL);

	const DeferredJob job = { receive, id, DEFERRED_WORK_ANSWER };
	deferred_waiting[id] = job;

	test_counter_add (&deferred_held);

}

static unsigned int deferred_relayed = 0;

// deferred without a notice, for the handler of another request: without event loops, the thread that waits for one with
// a notice looks at its socket, and ThreadSanitizer takes the reset of a connection for the creation of its socket
static void deferred_kept (const HttpReceive *receive, const HttpRequest *request) {

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	const DeferredJob job = { receive, deferred_request_id (request), DEFERRED_WORK_LARGE };
	deferred_waiting[job.id] = job;

	test_counter_add (&deferred_held);

}

// the handler of another request, in a thread of the pool, sends the response of the first one, that was deferred, and
// completes it; then it answers its own
static void deferred_relay (const HttpReceive *receive, const HttpRequest *request) {

	test_counter_add (&deferred_relayed);

	const HttpReceive *held = deferred_waiting[1].receive;
	deferred_large (held);
	deferred_complete (held);

	deferred_answer (receive, deferred_request_id (request));

}

// the deadline of the request comes before its handler returns
static void deferred_slow (const HttpReceive *receive, const HttpRequest *request) {

	deferred_hold (receive, request);

	deferred_sleep (DEFERRED_LATE_MILLISECONDS);

	// the notice waits for the handler
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 0, NULL);

}

// its response started before it was deferred: cerver does not answer in the middle of it
static void deferred_started (const HttpReceive *receive, const HttpRequest *request) {

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_unsigned_eq (http_response_stream_begin (receive, response), 0, NULL);
	http_response_delete (response);

	test_check_unsigned_eq (http_response_stream_write (receive, "started", strlen ("started")), 0, NULL);

	deferred_hold (receive, request);

}

static void deferred_send_buffer (const HttpReceive *receive, const int size) {

	test_check_int_eq (setsockopt (
		receive->cr->connection->socket->sock_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (int)
	), 0, NULL);

}

// a response that its client does not read: what is left of it takes all the place that the socket has from then on
static void deferred_behind (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	deferred_send_buffer (receive, DEFERRED_BEHIND_BUFFER);

	char *body = (char *) malloc (DEFERRED_BEHIND_SIZE);
	test_check_ptr (body);
	(void) memset (body, 'x', DEFERRED_BEHIND_SIZE);

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, body, DEFERRED_BEHIND_SIZE);
	test_check_unsigned_eq (http_response_add_content_length_header (response, DEFERRED_BEHIND_SIZE), 0, NULL);
	test_check_unsigned_eq (http_response_compile (response), 0, NULL);
	test_check_unsigned_eq (http_response_send (response, receive), 0, NULL);
	http_response_delete (response);

	free (body);

	deferred_send_buffer (receive, DEFERRED_FULL_BUFFER);

}

// the kernel still takes some bytes in the last block of a full socket: these ones leave it without any place, and they
// are the same as the body before them
static void deferred_full (const HttpReceive *receive, const HttpRequest *request) {

	char bytes[DEFERRED_PIECE_SIZE];
	(void) memset (bytes, 'x', sizeof (bytes));

	for (size_t length = sizeof (bytes); length; length /= 2) {
		while (send (receive->cr->connection->socket->sock_fd, bytes, length, MSG_DONTWAIT | MSG_NOSIGNAL) > 0);
	}

	deferred_hold (receive, request);

}

// the whole response is sent and its request is not completed
static void deferred_sent (const HttpReceive *receive, const HttpRequest *request) {

	deferred_hold (receive, request);

	deferred_answer (receive, deferred_request_id (request));

	// it is only completed by the test
	test_counter_add (&deferred_answered);

}

// the notice of a request can also complete it
static void deferred_notice_completes (const HttpDeferredAbandon reason, void *args) {

	test_counter_add (&deferred_notices[reason]);

	deferred_complete ((const HttpReceive *) args);

}

static void deferred_completes (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (
		http_receive_defer_with (receive, deferred_notice_completes, (void *) receive, NULL), 0, NULL
	);

}

static void deferred_middleware_after (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	// it is not the handler
	test_check_unsigned_eq (http_receive_defer (receive), 1, NULL);

	test_counter_add (&deferred_after);

}

static HttpMiddlewareResult deferred_middleware_before (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 1, NULL);

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

#pragma endregion

#pragma region server

static void *deferred_server_thread (void *server_ptr) {

	(void) cerver_start (((DeferredServer *) server_ptr)->cerver);

	return NULL;

}

static int deferred_connect_try (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_gt (fd, -1);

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

static int deferred_connect (const u16 port) {

	const int fd = deferred_connect_try (port);
	test_check_int_gt (fd, -1);

	// a response that never comes fails the read
	struct timeval timeout = { (time_t) (TEST_WAIT_SECONDS * test_time_scale ()), 0 };
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)), 0, NULL);

	return fd;

}

static void deferred_wait_listen (const u16 port) {

	int fd = -1;
	for (unsigned int attempt = 0; (fd < 0) && (attempt < DEFERRED_LISTEN_ATTEMPTS); attempt++) {
		fd = deferred_connect_try (port);
		if (fd < 0) (void) usleep (DEFERRED_LISTEN_INTERVAL);
	}

	test_check_int_gt (fd, -1);
	(void) close (fd);

}

static HttpCerver *deferred_server_prepare (DeferredServer *server, const CerverHandlerType type, const u32 timeout) {

	deferred_counters_reset ();

	server->port = deferred_port++;
	server->cerver = cerver_create_web ("deferred-test", server->port, DEFERRED_WAITING);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, (u16) deferred_threads);
	cerver_set_drain_timeout (server->cerver, DEFERRED_DRAIN_TIMEOUT * test_time_scale ());

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_keep_alive (http_cerver, true);
	if (timeout) http_cerver_set_deferred_timeout (http_cerver, test_milliseconds (timeout));

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "open/:id", deferred_open);
	(void) http_group_get (root, "behind/:id", deferred_behind);

	HttpGroup *group = http_cerver_group_create (http_cerver, "deferred");
	http_group_add_before (group, deferred_middleware_before);
	http_group_add_after (group, deferred_middleware_after);
	(void) http_group_get (group, "thread/:id", deferred_other_thread);
	(void) http_group_get (group, "large/:id", deferred_large_handler);
	http_endpoint_set_body_streaming (http_group_post (group, "pieces/:id", deferred_pieces), true);
	(void) http_group_get (group, "inline/:id", deferred_inline);
	(void) http_group_get (group, "race/:id", deferred_race);
	(void) http_group_get (group, "nothing/:id", deferred_nothing);
	(void) http_group_get (group, "writer/:id", deferred_writer);
	(void) http_group_get (group, "edge/:id", deferred_edge);
	(void) http_group_get (group, "hold/:id", deferred_hold);
	(void) http_group_post (group, "hold/:id", deferred_hold);
	(void) http_group_get (group, "full/:id", deferred_full);
	(void) http_group_get (group, "kept/:id", deferred_kept);
	(void) http_group_get (group, "relay/:id", deferred_relay);
	(void) http_group_get (group, "slow/:id", deferred_slow);
	(void) http_group_get (group, "started/:id", deferred_started);
	(void) http_group_get (group, "sent/:id", deferred_sent);
	(void) http_group_get (group, "notice/:id", deferred_completes);

	return http_cerver;

}

static void deferred_server_run (DeferredServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, deferred_server_thread, server), 0, NULL);
	deferred_wait_listen (server->port);

}

static HttpCerver *deferred_server_start (DeferredServer *server, const CerverHandlerType type, const u32 timeout) {

	HttpCerver *http_cerver = deferred_server_prepare (server, type, timeout);

	deferred_server_run (server);

	return http_cerver;

}

// the threads of the application count a request after its server can already stop
static void deferred_check_total (const unsigned int expected) {

	unsigned int found = 0;
	for (unsigned int attempt = 0; (found < expected) && (attempt < DEFERRED_LISTEN_ATTEMPTS); attempt++) {
		found = __atomic_load_n (&deferred_completed, __ATOMIC_SEQ_CST) + __atomic_load_n (&deferred_late, __ATOMIC_SEQ_CST);
		if (found < expected) (void) usleep (DEFERRED_LISTEN_INTERVAL);
	}

	test_check_unsigned_eq (found, expected, NULL);

}

static void deferred_server_stop (DeferredServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region client

static void deferred_send (const int fd, const char *path, const unsigned int id, const unsigned int times) {

	char requests[DEFERRED_REQUEST_SIZE];
	size_t length = 0;

	for (unsigned int idx = 0; idx < times; idx++) {
		length += (size_t) snprintf (
			requests + length, sizeof (requests) - length, "GET /%s/%u HTTP/1.1\r\nHost: localhost\r\n\r\n", path, id + idx
		);
	}

	test_check_int_eq ((int) send (fd, requests, length, MSG_NOSIGNAL), (int) length, NULL);

}

// reads one response with a Content-Length, byte by byte: what follows it is of the next one
// returns its status, 0 without one
static unsigned int deferred_read_kept (const int fd, unsigned int *id, bool *kept) {

	char response[DEFERRED_HEADERS_SIZE] = { 0 };
	size_t size = 0;
	size_t expected = sizeof (response) - 1;

	while ((size < expected) && (recv (fd, response + size, sizeof (char), 0) > 0)) {
		size += 1;

		const char *length = (expected == (sizeof (response) - 1)) && strstr (response, "\r\n\r\n") ?
			strstr (response, "Content-Length: ") : NULL;
		if (length) expected = size + (size_t) atoi (length + strlen ("Content-Length: "));
	}

	const char *value = strstr (response, "{\"id\": ");
	if (id) *id = value ? (unsigned int) atoi (value + strlen ("{\"id\": ")) : 0;

	if (kept) *kept = !strstr (response, "Connection: close");

	return (size > DEFERRED_STATUS_OFFSET) ? (unsigned int) atoi (response + DEFERRED_STATUS_OFFSET) : 0;

}

static unsigned int deferred_read (const int fd, unsigned int *id) {

	return deferred_read_kept (fd, id, NULL);

}

static void deferred_check_answer (const int fd, const unsigned int expected) {

	unsigned int id = 0;
	test_check_unsigned_eq (deferred_read (fd, &id), HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (id, expected, NULL);

}

static void deferred_check_closed (const int fd) {

	char byte = 0;
	test_check_true (recv (fd, &byte, sizeof (char), 0) <= 0);
	(void) close (fd);

}

#pragma endregion

#pragma region race

// the answers of the requests that were sent at once, in order; without event loops a cerver whose threads are needed
// says that it closes the connection: the ones that follow are sent again in another one
// returns the connection of the next requests
static int deferred_race_round (
	const DeferredClient *client, int fd, const char *path, const unsigned int id, const unsigned int times
) {

	deferred_send (fd, path, id, times);

	for (unsigned int idx = 0; idx < times; idx++) {
		unsigned int found = 0;
		bool kept = false;
		test_check_unsigned_eq (deferred_read_kept (fd, &found, &kept), HTTP_STATUS_OK, NULL);
		test_check_unsigned_eq (found, id + idx, NULL);

		if (!kept) {
			(void) close (fd);
			fd = deferred_connect (client->port);
			if ((idx + 1) < times) deferred_send (fd, path, id + idx + 1, times - idx - 1);
		}
	}

	return fd;

}

static void *deferred_race_client (void *client_ptr) {

	const DeferredClient *client = (const DeferredClient *) client_ptr;

	int fd = deferred_connect (client->port);

	for (unsigned int round = 0; round < client->rounds; round++) {
		const unsigned int id = client->id + (round * DEFERRED_PIPELINED);
		const unsigned int times = (round % DEFERRED_PIPELINED) + 1;

		fd = deferred_race_round (
			client, fd, (round % DEFERRED_THREADS) ? "deferred/race" : "deferred/inline", id, times
		);
	}

	(void) close (fd);

	return NULL;

}

static void deferred_clients_run (
	void *(*run) (void *), DeferredClient *clients, const unsigned int n_clients
) {

	pthread_t threads[DEFERRED_WRITERS];

	for (unsigned int idx = 0; idx < n_clients; idx++) {
		test_check_int_eq (pthread_create (&threads[idx], NULL, run, &clients[idx]), 0, NULL);
	}

	for (unsigned int idx = 0; idx < n_clients; idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
	}

}

// the requests of connections that are kept are completed before, while and after their handlers return
static void deferred_test_race (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	DeferredClient clients[DEFERRED_RACE_CLIENTS];
	for (unsigned int idx = 0; idx < DEFERRED_RACE_CLIENTS; idx++) {
		clients[idx].port = server.port;
		clients[idx].id = 1 + (idx * DEFERRED_RACE_ROUNDS * DEFERRED_PIPELINED);
		clients[idx].rounds = (type == CERVER_HANDLER_TYPE_EVENTS) ? DEFERRED_RACE_ROUNDS : DEFERRED_RACE_ROUNDS_THREADS;
		clients[idx].running = NULL;
	}

	deferred_clients_run (deferred_race_client, clients, DEFERRED_RACE_CLIENTS);

	deferred_server_stop (&server);

	deferred_check_total (__atomic_load_n (&deferred_after, __ATOMIC_SEQ_CST));
	test_check_unsigned_eq (__atomic_load_n (&deferred_late, __ATOMIC_SEQ_CST), 0, NULL);

}

#pragma endregion

#pragma region wait

// many more requests than threads wait, and the threads still answer the other ones
static void deferred_test_waiting (void) {

	DeferredServer server;
	const HttpCerver *http_cerver = deferred_server_start (&server, CERVER_HANDLER_TYPE_EVENTS, 0);

	static int fds[DEFERRED_WAITING];
	for (unsigned int idx = 0; idx < DEFERRED_WAITING; idx++) {
		fds[idx] = deferred_connect (server.port);
		deferred_send (fds[idx], "deferred/hold", idx, 1);
	}

	test_check_unsigned_eq (test_wait_counter (&deferred_held, DEFERRED_WAITING, TEST_WAIT_SECONDS), DEFERRED_WAITING, NULL);
	test_check_unsigned_eq (__atomic_load_n (&http_cerver->n_deferred, __ATOMIC_SEQ_CST), DEFERRED_WAITING, NULL);

	const int fd = deferred_connect (server.port);
	deferred_send (fd, "open", 1, 1);
	deferred_check_answer (fd, 1);
	(void) close (fd);

	for (unsigned int idx = 0; idx < DEFERRED_WAITING; idx++) deferred_job_run (&deferred_waiting[idx]);

	// their connections are kept
	for (unsigned int idx = 0; idx < DEFERRED_WAITING; idx++) {
		deferred_check_answer (fds[idx], idx);
		deferred_send (fds[idx], "open", idx, 1);
		deferred_check_answer (fds[idx], idx);
		(void) close (fds[idx]);
	}

	test_check_unsigned_eq (deferred_completed, DEFERRED_WAITING, NULL);
	test_check_unsigned_eq (deferred_deleted, DEFERRED_WAITING, NULL);
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_CLIENT], 0, NULL);
	test_check_unsigned_eq (http_cerver->n_deferred, 0, NULL);

	deferred_server_stop (&server);

}

static void deferred_test_nothing (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	const int fd = deferred_connect (server.port);

	deferred_send (fd, "deferred/nothing", 1, 1);
	test_check_unsigned_eq (deferred_read (fd, NULL), HTTP_STATUS_INTERNAL_SERVER_ERROR, NULL);

	deferred_send (fd, "open", 1, 1);
	deferred_check_answer (fd, 1);
	(void) close (fd);

	test_check_unsigned_eq (http_receive_defer (NULL), 1, NULL);
	test_check_unsigned_eq (http_receive_complete (NULL), 1, NULL);

	deferred_server_stop (&server);

	deferred_check_total (1);

}

#pragma endregion

#pragma region abandon

// what can not be deferred is answered as always: from another thread, with a body by pieces and in a middleware
static void deferred_test_rejected (const CerverHandlerType type) {

	DeferredServer server;
	const HttpCerver *http_cerver = deferred_server_start (&server, type, 0);

	const int fd = deferred_connect (server.port);

	deferred_send (fd, "deferred/thread", 1, 1);
	deferred_check_answer (fd, 1);

	const char *pieces = {
		"POST /deferred/pieces/2 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 6\r\n\r\npieces"
	};
	test_check_int_eq ((int) send (fd, pieces, strlen (pieces), MSG_NOSIGNAL), (int) strlen (pieces), NULL);
	deferred_check_answer (fd, 2);

	(void) close (fd);

	test_check (!CERVER_STATS_GET (http_cerver->n_deferred_requests), "a rejected request was deferred");

	deferred_server_stop (&server);

}

// a request that nobody completed in time, also when its deadline comes before its handler returns: its client gets
// a 503, its notice runs once, and who completes it later is told
static void deferred_test_timeout (const CerverHandlerType type, const char *path, const DeferredWork work) {

	DeferredServer server;
	const HttpCerver *http_cerver = deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	const int fd = deferred_connect (server.port);

	deferred_notice_work = (work == DEFERRED_WORK_ANSWER) ? DEFERRED_WORK_NOTHING : work;

	// the pipelined one is not handled
	deferred_send (fd, path, 1, 2);
	test_check_unsigned_eq (deferred_read (fd, NULL), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	test_check_unsigned_eq (
		test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 1, TEST_WAIT_SECONDS), 1, NULL
	);
	deferred_notice_work = DEFERRED_WORK_NOTHING;

	test_check_true (http_receive_is_client_gone (deferred_waiting[1].receive));

	// nothing of the application is sent after the answer of cerver, with any function that answers
	deferred_waiting[1].work = work;
	deferred_job_run (&deferred_waiting[1]);
	deferred_check_closed (fd);

	test_check_unsigned_eq (deferred_late, 1, NULL);
	test_check_unsigned_eq (deferred_completed, 0, NULL);
	test_check_unsigned_eq (deferred_held, 1, NULL);
	test_check_unsigned_eq (test_wait_counter (&deferred_after, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (deferred_deleted, 1, NULL);
	test_check_unsigned_eq ((unsigned int) http_cerver->n_deferred_abandoned, 1, NULL);

	deferred_server_stop (&server);

	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 1, NULL);
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_CLIENT], 0, NULL);
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_STOP], 0, NULL);

}

// a response that already started is cut, without a 503 in the middle of it
static void deferred_test_started (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	const int fd = deferred_connect (server.port);
	deferred_send (fd, "deferred/started", 1, 1);

	char response[DEFERRED_RESPONSE_SIZE] = { 0 };
	size_t size = 0;
	ssize_t received = 0;
	while ((received = recv (fd, response + size, sizeof (response) - 1 - size, 0)) > 0) size += (size_t) received;
	(void) close (fd);

	test_check_true (strstr (response, "200") != NULL);
	test_check_true (strstr (response, "started") != NULL);
	test_check_true (strstr (response, "503") == NULL);

	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);
	deferred_complete (deferred_waiting[1].receive);
	test_check_unsigned_eq (deferred_late, 1, NULL);

	deferred_server_stop (&server);

}

// the end of the connection is the end of a stream of HTTP/1.0: one that is cut is reset, and one that ended is not
static void deferred_test_open_ended (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_LATE_MILLISECONDS);

	static const char request[] = { "GET /deferred/started/1 HTTP/1.0\r\nHost: localhost\r\n\r\n" };

	for (unsigned int idx = 0; idx < 2; idx++) {
		const bool ends = (idx > 0);

		const int fd = deferred_connect (server.port);
		test_check_int_eq ((int) send (fd, request, strlen (request), MSG_NOSIGNAL), (int) strlen (request), NULL);

		test_check_unsigned_eq (test_wait_counter (&deferred_held, idx + 1, TEST_WAIT_SECONDS), idx + 1, NULL);
		if (ends) (void) http_response_stream_end (deferred_waiting[1].receive);

		char response[DEFERRED_RESPONSE_SIZE] = { 0 };
		size_t size = 0;
		ssize_t received = 0;
		while ((received = recv (fd, response + size, sizeof (response) - 1 - size, 0)) > 0) size += (size_t) received;
		const int error = errno;
		(void) close (fd);

		if (ends) test_check_int_eq ((int) received, 0, NULL);
		else {
			test_check_int_eq ((int) received, -1, NULL);
			test_check_int_eq (error, ECONNRESET, NULL);
		}

		test_check_true (strstr (response, "503") == NULL);

		deferred_complete (deferred_waiting[1].receive);
		test_check_unsigned_eq (deferred_late, idx + 1, NULL);
	}

	deferred_server_stop (&server);

}

// a stream of HTTP/1.0 that another thread aborts is reset when its request is completed in time, like the one of a
// handler that did not defer it
static void deferred_test_aborted (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	static const char request[] = { "GET /deferred/started/1 HTTP/1.0\r\nHost: localhost\r\n\r\n" };

	const int fd = deferred_connect (server.port);
	test_check_int_eq ((int) send (fd, request, strlen (request), MSG_NOSIGNAL), (int) strlen (request), NULL);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	test_check_unsigned_eq (http_response_stream_abort (deferred_waiting[1].receive), 0, NULL);
	deferred_complete (deferred_waiting[1].receive);
	test_check_unsigned_eq (deferred_completed, 1, NULL);

	char response[DEFERRED_RESPONSE_SIZE] = { 0 };
	ssize_t received = 0;
	while ((received = recv (fd, response, sizeof (response), 0)) > 0);
	const int error = errno;
	(void) close (fd);

	test_check_int_eq ((int) received, -1, NULL);
	test_check_int_eq (error, ECONNRESET, NULL);

	deferred_server_stop (&server);

}

static unsigned int deferred_open_status (const u16 port, const unsigned int id) {

	const int fd = deferred_connect (port);
	deferred_send (fd, "open", id, 1);
	const unsigned int status = deferred_read (fd, NULL);
	(void) close (fd);

	return status;

}

// a deferred request has its place of the limiter until it is completed, also after its client got the 503
static void deferred_test_limited (const CerverHandlerType type, const bool in_time) {

	DeferredServer server;
	HttpCerver *http_cerver = deferred_server_prepare (&server, type, in_time ? 0 : DEFERRED_SHORT_TIMEOUT);

	HttpLimiter *limiter = http_cerver_limiter_create (http_cerver, "deferred");
	test_check_ptr (limiter);
	http_limiter_set_max_concurrent (limiter, 1);
	http_cerver_set_limiter (http_cerver, limiter);

	deferred_server_run (&server);

	const int fd = deferred_connect (server.port);
	deferred_send (fd, "deferred/hold", 1, 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);
	if (!in_time) test_check_unsigned_eq (deferred_read (fd, NULL), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);

	test_check_unsigned_eq (deferred_open_status (server.port, 2), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	test_check_unsigned_eq (__atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST), 1, NULL);

	deferred_job_run (&deferred_waiting[1]);
	if (in_time) deferred_check_answer (fd, 1);
	(void) close (fd);

	for (
		unsigned int attempt = 0;
		__atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST) && (attempt < DEFERRED_LISTEN_ATTEMPTS); attempt++
	) {
		(void) usleep (DEFERRED_LISTEN_INTERVAL);
	}

	test_check_unsigned_eq (deferred_open_status (server.port, 2), HTTP_STATUS_OK, NULL);

	deferred_server_stop (&server);

}

// the 503 of a request whose client has not read the response before it goes after that response, whole, also when the
// request is completed before its client reads it
static void deferred_test_behind (const CerverHandlerType type, const bool early) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	deferred_notice_work = early ? DEFERRED_WORK_JSON : DEFERRED_WORK_TEXT;

	const int fd = deferred_connect (server.port);
	const int buffer = DEFERRED_FULL_BUFFER;
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (int)), 0, NULL);

	static const char requests[] = {
		"GET /behind/1 HTTP/1.1\r\nHost: localhost\r\n\r\nGET /deferred/full/1 HTTP/1.1\r\nHost: localhost\r\n\r\n"
	};
	test_check_int_eq ((int) send (fd, requests, strlen (requests), MSG_NOSIGNAL), (int) strlen (requests), NULL);

	test_check_unsigned_eq (
		test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 1, TEST_WAIT_SECONDS), 1, NULL
	);
	deferred_notice_work = DEFERRED_WORK_NOTHING;
	if (early) deferred_complete (deferred_waiting[1].receive);
	deferred_sleep (DEFERRED_SETTLE_MILLISECONDS);

	const size_t size = DEFERRED_BEHIND_BUFFER;
	char *bytes = (char *) calloc (size, sizeof (char));
	test_check_ptr (bytes);

	size_t total = 0;
	ssize_t received = 0;
	while ((received = recv (fd, bytes + total, size - 1 - total, 0)) > 0) total += (size_t) received;
	(void) close (fd);

	const char *body = strstr (bytes, "\r\n\r\n");
	test_check_ptr (body);
	body += strlen ("\r\n\r\n");

	const size_t length = strspn (body, "x");
	test_check_true (length >= DEFERRED_BEHIND_SIZE);
	test_check_int_eq (strncmp (body + length, "HTTP/1.1 503 ", strlen ("HTTP/1.1 503 ")), 0, NULL);
	test_check_int_eq (bytes[total - 1], '}', NULL);

	free (bytes);

	if (!early) deferred_complete (deferred_waiting[1].receive);
	test_check_unsigned_eq (deferred_late, 1, NULL);

	deferred_server_stop (&server);

}

// the "100 Continue" of a request is not its response: one that nobody completes still gets its 503
static void deferred_test_continue (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	const int fd = deferred_connect (server.port);

	static const char request[] = {
		"POST /deferred/hold/1 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\nExpect: 100-continue\r\n\r\n"
	};
	test_check_int_eq ((int) send (fd, request, strlen (request), MSG_NOSIGNAL), (int) strlen (request), NULL);

	static const char expected[] = { "HTTP/1.1 100 Continue\r\n\r\n" };
	char interim[sizeof (expected)] = { 0 };
	test_check_int_eq ((int) recv (fd, interim, strlen (expected), MSG_WAITALL), (int) strlen (expected), NULL);
	test_check_str_eq (interim, expected, NULL);

	test_check_int_eq ((int) send (fd, "body", strlen ("body"), MSG_NOSIGNAL), (int) strlen ("body"), NULL);
	test_check_unsigned_eq (deferred_read (fd, NULL), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	deferred_check_closed (fd);

	deferred_complete (deferred_waiting[1].receive);
	test_check_unsigned_eq (deferred_late, 1, NULL);

	deferred_server_stop (&server);

}

// the 503 of a HEAD has the headers of any other one, without its body
static void deferred_test_head (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	const int fd = deferred_connect (server.port);

	static const char request[] = { "HEAD /deferred/hold/1 HTTP/1.1\r\nHost: localhost\r\n\r\n" };
	test_check_int_eq ((int) send (fd, request, strlen (request), MSG_NOSIGNAL), (int) strlen (request), NULL);

	char response[DEFERRED_RESPONSE_SIZE] = { 0 };
	size_t total = 0;
	ssize_t received = 0;
	while ((received = recv (fd, response + total, sizeof (response) - 1 - total, 0)) > 0) total += (size_t) received;
	test_check_int_eq ((int) received, 0, NULL);
	(void) close (fd);

	test_check_int_eq (strncmp (response, "HTTP/1.1 503 ", strlen ("HTTP/1.1 503 ")), 0, NULL);
	test_check_ptr (strstr (response, "\r\nContent-Length: 33\r\n"));

	const char *end = strstr (response, "\r\n\r\n");
	test_check_ptr (end);
	test_check_str_eq (end, "\r\n\r\n", NULL);

	deferred_complete (deferred_waiting[1].receive);
	test_check_unsigned_eq (deferred_late, 1, NULL);

	deferred_server_stop (&server);

}

// a response that was sent whole is not followed by anything when its time ends
static void deferred_test_sent (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	const int fd = deferred_connect (server.port);
	deferred_send (fd, "deferred/sent", 1, 1);
	deferred_check_answer (fd, 1);
	deferred_check_closed (fd);

	test_check_unsigned_eq (test_wait_counter (&deferred_answered, 1, TEST_WAIT_SECONDS), 1, NULL);
	deferred_complete (deferred_waiting[1].receive);
	test_check_unsigned_eq (deferred_late, 1, NULL);

	deferred_server_stop (&server);

}

static void deferred_test_completes (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	const int fd = deferred_connect (server.port);
	deferred_send (fd, "deferred/notice", 1, 1);
	test_check_unsigned_eq (deferred_read (fd, NULL), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	deferred_check_closed (fd);

	deferred_check_total (1);

	deferred_server_stop (&server);

	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 1, NULL);

}

// the client leaves: the application is told once, and it still completes its request
static void deferred_test_client (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	const int fd = deferred_connect (server.port);
	deferred_send (fd, "deferred/hold", 1, 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);
	(void) close (fd);

	test_check_unsigned_eq (
		test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_CLIENT], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	deferred_sleep (DEFERRED_SETTLE_MILLISECONDS);
	test_check_unsigned_eq (deferred_deleted, 0, NULL);

	deferred_complete (deferred_waiting[1].receive);
	test_check_unsigned_eq (deferred_completed, 1, NULL);
	test_check_unsigned_eq (deferred_deleted, 1, NULL);
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_CLIENT], 1, NULL);

	deferred_server_stop (&server);

}

// a client that only ends its side still reads its response: it is told as gone only when the cerver says so
static void deferred_test_half_close (const CerverHandlerType type, const bool is_gone) {

	DeferredServer server;
	HttpCerver *http_cerver = deferred_server_prepare (&server, type, 0);
	http_cerver_set_half_close_is_gone (http_cerver, is_gone);
	deferred_server_run (&server);

	const int fd = deferred_connect (server.port);
	deferred_send (fd, "deferred/hold", 1, 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_int_eq (shutdown (fd, SHUT_WR), 0, NULL);

	if (is_gone) {
		test_check_unsigned_eq (
			test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_CLIENT], 1, TEST_WAIT_SECONDS), 1, NULL
		);
	}

	else {
		deferred_sleep (DEFERRED_LATE_MILLISECONDS);
	}

	deferred_job_run (&deferred_waiting[1]);
	if (!is_gone) deferred_check_answer (fd, 1);
	(void) close (fd);

	test_check_unsigned_eq (deferred_completed, 1, NULL);

	deferred_server_stop (&server);

	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_CLIENT], is_gone ? 1 : 0, NULL);

}

#pragma endregion

#pragma region writer

// the client of a stream that its deadline cuts gets its own bytes, a 503, or nothing
static void *deferred_writer_client (void *client_ptr) {

	const DeferredClient *client = (const DeferredClient *) client_ptr;

	char expected[DEFERRED_PIECE_SIZE];
	(void) snprintf (expected, sizeof (expected), "id=%u;", client->id);

	for (unsigned int round = 0; round < DEFERRED_WRITER_ROUNDS; round++) {
		const int fd = deferred_connect (client->port);
		deferred_send (fd, "deferred/writer", client->id, 1);

		char response[DEFERRED_RESPONSE_SIZE] = { 0 };
		size_t size = 0;
		ssize_t received = 0;
		bool reading = true;
		while (reading) {
			received = recv (fd, response + size, sizeof (response) - 1 - size, 0);
			if (received > 0) size += (size_t) received;
			reading = (received > 0) && !strstr (response, "\r\n0\r\n\r\n");
		}
		(void) close (fd);

		const char *id = response;
		while ((id = strstr (id, "id="))) {
			test_check_true (!strncmp (id, expected, strlen (expected)) || !id[strlen (expected) - 1]);
			id += 1;
		}

		test_check_true (!size || (atoi (response + DEFERRED_STATUS_OFFSET) == HTTP_STATUS_OK)
			|| (atoi (response + DEFERRED_STATUS_OFFSET) == HTTP_STATUS_SERVICE_UNAVAILABLE));
	}

	return NULL;

}

// new connections take the descriptors of the ones that end, and they only get their own answers
static void *deferred_neighbor_client (void *client_ptr) {

	const DeferredClient *client = (const DeferredClient *) client_ptr;

	unsigned int id = client->id;
	while (__atomic_load_n (client->running, __ATOMIC_SEQ_CST)) {
		const int fd = deferred_connect (client->port);
		deferred_send (fd, "open", id, 1);
		deferred_check_answer (fd, id);
		(void) close (fd);

		id += 1;
	}

	return NULL;

}

// the one that decides: the deadline of the requests comes while other threads write their responses, and other
// clients take their descriptors
static void deferred_test_writer (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_WRITER_TIMEOUT);

	bool running = true;
	DeferredClient neighbors[DEFERRED_NEIGHBORS];
	pthread_t threads[DEFERRED_NEIGHBORS];
	for (unsigned int idx = 0; idx < DEFERRED_NEIGHBORS; idx++) {
		neighbors[idx].port = server.port;
		neighbors[idx].id = DEFERRED_JOBS * (idx + 1);
		neighbors[idx].running = &running;
		test_check_int_eq (pthread_create (&threads[idx], NULL, deferred_neighbor_client, &neighbors[idx]), 0, NULL);
	}

	DeferredClient clients[DEFERRED_WRITERS];
	for (unsigned int idx = 0; idx < DEFERRED_WRITERS; idx++) {
		clients[idx].port = server.port;
		clients[idx].id = idx + 1;
		clients[idx].running = NULL;
	}

	deferred_clients_run (deferred_writer_client, clients, DEFERRED_WRITERS);

	__atomic_store_n (&running, false, __ATOMIC_SEQ_CST);
	for (unsigned int idx = 0; idx < DEFERRED_NEIGHBORS; idx++) (void) pthread_join (threads[idx], NULL);

	const unsigned int expected = DEFERRED_WRITERS * DEFERRED_WRITER_ROUNDS;
	(void) test_wait_counter (&deferred_after, expected, TEST_WAIT_SECONDS);

	deferred_server_stop (&server);

	deferred_check_total (expected);

	const unsigned int late = __atomic_load_n (&deferred_late, __ATOMIC_SEQ_CST);
	(void) printf ("\t\t%u of %u were abandoned\n", late, expected);
	test_check_unsigned_ne (late, 0);

}

#pragma endregion

#pragma region stop

static void *deferred_stop_thread (void *server_ptr) {

	deferred_server_stop ((DeferredServer *) server_ptr);

	return NULL;

}

// a cerver that stops waits for its deferred requests: one that is completed in time is answered, one that is not
// gets a 503 and its notice when the time of the drain ends
static void deferred_test_stop (const CerverHandlerType type, const CerverDrainPolicy policy, const bool in_time) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);
	cerver_set_drain_policy (server.cerver, policy);

	const int fd = deferred_connect (server.port);
	deferred_send (fd, "deferred/hold", 1, 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, deferred_stop_thread, &server), 0, NULL);

	if (in_time) {
		deferred_sleep (DEFERRED_SETTLE_MILLISECONDS);
		test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_STOP], 0, NULL);

		deferred_job_run (&deferred_waiting[1]);
		deferred_check_answer (fd, 1);
		test_check_unsigned_eq (deferred_completed, 1, NULL);
	}

	else {
		test_check_unsigned_eq (deferred_read (fd, NULL), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
		test_check_unsigned_eq (
			test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_STOP], 1, TEST_WAIT_SECONDS), 1, NULL
		);

		deferred_job_run (&deferred_waiting[1]);
		test_check_unsigned_eq (deferred_late, 1, NULL);
	}

	deferred_check_closed (fd);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (deferred_deleted, 1, NULL);

}

// a rejected client that does not close its connection and a deferred request, both in a cerver that stops: the request
// is answered as without that client, and the stop does not wait for the time of one after the time of the other
static void deferred_test_stop_rejected (const CerverHandlerType type, const bool in_time) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	static const char rejected[] = { "NOT A REQUEST\r\n\r\n" };
	const int silent = deferred_connect (server.port);
	test_check_int_eq ((int) send (silent, rejected, strlen (rejected), MSG_NOSIGNAL), (int) strlen (rejected), NULL);
	test_check_unsigned_eq (deferred_read (silent, NULL), HTTP_STATUS_BAD_REQUEST, NULL);

	const int fd = deferred_connect (server.port);
	deferred_send (fd, "deferred/hold", 1, 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	const double start = test_wait_now ();

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, deferred_stop_thread, &server), 0, NULL);

	if (in_time) {
		deferred_sleep (DEFERRED_SETTLE_MILLISECONDS);
		deferred_job_run (&deferred_waiting[1]);
		deferred_check_answer (fd, 1);
	}

	else {
		test_check_unsigned_eq (deferred_read (fd, NULL), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
		test_check_unsigned_eq (
			test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_STOP], 1, TEST_WAIT_SECONDS), 1, NULL
		);

		deferred_job_run (&deferred_waiting[1]);
	}

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (deferred_deleted, 1, NULL);

	const double seconds = test_wait_now () - start;
	(void) printf ("\t\tthe stop with a rejected client took %.3f secs\n", seconds);
	test_check_true (seconds < ((DEFERRED_DRAIN_TIMEOUT * test_time_scale ()) + DEFERRED_STOP_SECONDS));

	(void) close (fd);
	(void) close (silent);

}

// the 503 of a stop has one second for a client that does not read, less than the grace of the cerver, also when its
// request is completed before that time ends
static void deferred_test_stop_behind (const CerverHandlerType type, const bool early) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	const int fd = deferred_connect (server.port);
	const int buffer = DEFERRED_FULL_BUFFER;
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (int)), 0, NULL);

	static const char requests[] = {
		"GET /behind/1 HTTP/1.1\r\nHost: localhost\r\n\r\nGET /deferred/full/1 HTTP/1.1\r\nHost: localhost\r\n\r\n"
	};
	test_check_int_eq ((int) send (fd, requests, strlen (requests), MSG_NOSIGNAL), (int) strlen (requests), NULL);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, deferred_stop_thread, &server), 0, NULL);
	test_check_unsigned_eq (
		test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_STOP], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	// the time of the 503 and the grace are the ones of cerver, without the scale of the slow tests
	if (!early) (void) usleep (DEFERRED_STOP_LATE_MILLISECONDS * DEFERRED_MICROSECONDS);
	deferred_complete (deferred_waiting[1].receive);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	struct timespec end = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &end);
	const double seconds = (double) (end.tv_sec - start.tv_sec)
		+ ((double) (end.tv_nsec - start.tv_nsec) / DEFERRED_NANOSECONDS);
	(void) printf ("\t\tthe stop took %.3f secs after its notice\n", seconds);
	test_check_true (seconds < DEFERRED_STOP_SECONDS);

	(void) close (fd);

}

#pragma endregion

// the application took the response and its time ended before the first byte: cerver only closes the connection
static bool deferred_edge_is_unanswered (const int fd) {

	char byte = 0;
	return !recv (fd, &byte, sizeof (char), MSG_PEEK);

}

static void *deferred_edge_client (void *client_ptr) {

	const DeferredClient *client = (const DeferredClient *) client_ptr;

	for (unsigned int round = 0; round < client->rounds; round++) {
		const unsigned int id = client->id + round;

		const int fd = deferred_connect (client->port);
		deferred_send (fd, "deferred/edge", id, 1);

		// the next request waits for the answer of this one, so the workers are never behind
		deferred_edge_sleep (id);

		if ((id / DEFERRED_EDGE_TIMEOUT + round) % 2) (void) close (fd);

		else if (deferred_edge_is_unanswered (fd)) {
			test_counter_add (&deferred_unanswered);
			(void) close (fd);
		}

		else {
			unsigned int answered = 0;
			const unsigned int status = deferred_read (fd, &answered);
			if (status == HTTP_STATUS_OK) {
				test_check_unsigned_eq (answered, id, NULL);
				(void) close (fd);
			}

			// nothing follows the answer of cerver
			else {
				test_check_unsigned_eq (status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
				deferred_check_closed (fd);
			}
		}
	}

	return NULL;

}

// returns true when some of the requests were answered in time, and some of them late
static bool deferred_edge_run (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_EDGE_TIMEOUT);

	__atomic_store_n (&deferred_unanswered, 0, __ATOMIC_SEQ_CST);

	DeferredClient clients[DEFERRED_EDGE_CLIENTS];
	for (unsigned int idx = 0; idx < DEFERRED_EDGE_CLIENTS; idx++) {
		clients[idx].port = server.port;
		clients[idx].id = 1 + (idx * DEFERRED_EDGE_ROUNDS);
		clients[idx].rounds = DEFERRED_EDGE_ROUNDS;
		clients[idx].running = NULL;
	}

	deferred_clients_run (deferred_edge_client, clients, DEFERRED_EDGE_CLIENTS);

	const unsigned int expected = DEFERRED_EDGE_CLIENTS * DEFERRED_EDGE_ROUNDS;
	deferred_check_total (expected);

	deferred_server_stop (&server);

	const unsigned int late = __atomic_load_n (&deferred_late, __ATOMIC_SEQ_CST);
	const unsigned int unanswered = __atomic_load_n (&deferred_unanswered, __ATOMIC_SEQ_CST);
	(void) printf ("\t\t%u of %u were answered late, %u without an answer\n", late, expected, unanswered);
	test_check (unanswered <= DEFERRED_EDGE_UNANSWERED, "too many deferred requests were closed without an answer");

	return late && (late < expected);

}

// the answer of the application, the one of cerver and a client that leaves, all at the same time: it is for the sanitizers,
// a response that is written after the one of cerver fails in the tests of the notice and of the full socket
static void deferred_test_edge (const CerverHandlerType type) {

	bool raced = false;
	for (unsigned int attempt = 0; !raced && (attempt < DEFERRED_EDGE_ATTEMPTS); attempt++) raced = deferred_edge_run (type);

	test_check (raced, "the deferred requests were all answered in time, or all late");

}

// the send deadline of a deferred response is renewed while its client takes it, as the one of any other: the thread
// that sends it is one of the application, and the next response of the same connection can be sent by another, so
// what is kept of the renewal is of the response, and nothing of it stays in a thread when its send ends. The send
// timeout is two seconds that count as the default one: only that one is renewed, and it is 32 seconds, so the test
// writes the fields; each response takes four of them
#define DEFERRED_RENEW_TIMEOUT				2000
#define DEFERRED_RENEW_MIN_RATE				((u64) 1 << 16)
#define DEFERRED_RENEW_BUFFER				(1 << 18)
#define DEFERRED_RENEW_READS				20
#define DEFERRED_RENEW_PIECE				((size_t) 104858)
#define DEFERRED_RENEW_PATIENCE				100.0
#define DEFERRED_RENEW_RESPONSES			2
// the time that the application has to complete a deferred response, far from the one that each one takes
#define DEFERRED_RENEW_DEFERRED_TIMEOUT		60000

// takes a response, a piece each time and some times a second, slower with the scale of the run, until it has all of
// it, its cerver ends it or the patience of the test ends; a piece of 0 never reads. When its cerver gave it up is when
// the thread that sends it failed: its client can still take for a while what its kernel kept
// returns the bytes that it took, and the seconds until that thread failed, 0 if it did not
static size_t deferred_renew_take (const int fd, const size_t piece, double *failed) {

	char *buffer = (char *) malloc (piece ? piece : 1);
	test_check_ptr (buffer);

	size_t taken = 0;
	*failed = 0;

	const double start = test_wait_now ();
	const double patience = DEFERRED_RENEW_PATIENCE * (double) test_time_scale ();

	bool ended = false;
	while (!ended && (taken < DEFERRED_LARGE_SIZE) && ((test_wait_now () - start) < patience)) {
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

		// a connection that was cut is seen by its client before the thread that sends in it counts its failure
		if (ended) (void) test_wait_counter (&deferred_large_failed, 1, TEST_WAIT_SECONDS);

		if (__atomic_load_n (&deferred_large_failed, __ATOMIC_SEQ_CST)) {
			*failed = test_wait_now () - start;
			ended = true;
		}

		if (!ended) (void) usleep ((useconds_t) ((1000000 / DEFERRED_RENEW_READS) * test_time_scale ()));
	}

	free (buffer);

	return taken;

}

static double deferred_renew_seconds (const unsigned int milliseconds) {

	return (double) test_milliseconds (milliseconds) / 1000.0;

}

static void deferred_large_reset (void) {

	__atomic_store_n (&deferred_large_sent, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&deferred_large_failed, 0, __ATOMIC_SEQ_CST);

}

static HttpCerver *deferred_renew_prepare (
	DeferredServer *server, const CerverHandlerType type, const u32 deferred_timeout
) {

	HttpCerver *http_cerver = deferred_server_prepare (server, type, deferred_timeout);

	http_cerver->send_timeout = test_milliseconds (DEFERRED_RENEW_TIMEOUT);
	http_cerver->send_timeout_set = false;
	server->cerver->send_timeout_set = false;
	// no deadline is renewed without the relief of the pools, that is off by default
	http_cerver_set_send_pressure_relief (http_cerver, true);
	test_check_true (http_cerver_get_send_pressure_relief (http_cerver));
	http_cerver_set_send_pressure_min_rate (http_cerver, DEFERRED_RENEW_MIN_RATE);

	deferred_large_reset ();

	return http_cerver;

}

// what the kernel of a client that does not read confirms by itself is far under the least rate with a small buffer
static int deferred_renew_connect (const u16 port, const bool reads) {

	const int fd = deferred_connect (port);

	const int size = reads ? DEFERRED_RENEW_BUFFER : DEFERRED_FULL_BUFFER;
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	return fd;

}

static void deferred_test_renew (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_renew_prepare (&server, type, DEFERRED_RENEW_DEFERRED_TIMEOUT);

	deferred_server_run (&server);

	const int fd = deferred_renew_connect (server.port, true);

	const double timeout = deferred_renew_seconds (DEFERRED_RENEW_TIMEOUT);

	for (unsigned int idx = 1; idx <= DEFERRED_RENEW_RESPONSES; idx++) {
		const double start = test_wait_now ();

		deferred_send (fd, "deferred/large", idx, 1);

		double failed = 0;
		const size_t taken = deferred_renew_take (fd, DEFERRED_RENEW_PIECE, &failed);

		test_check (taken >= DEFERRED_LARGE_SIZE, "a deferred response that its client took was not sent whole");
		test_check (
			(test_wait_now () - start) > (2.0 * timeout),
			"the deferred response did not take more than two send timeouts"
		);

		test_check_unsigned_eq (test_wait_counter (&deferred_large_sent, idx, TEST_WAIT_SECONDS), idx, NULL);

		// what is left of it: the bytes of its head
		char rest[DEFERRED_PIECE_SIZE];
		(void) usleep (DEFERRED_LISTEN_INTERVAL);
		while (recv (fd, rest, sizeof (rest), MSG_DONTWAIT) > 0);
	}

	test_check_unsigned_eq (__atomic_load_n (&deferred_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	(void) close (fd);

	deferred_server_stop (&server);

}

// the time of a deferred response that a thread of the application sends is not the one of the relief of the pools,
// that does not watch that thread: a client that does not read ends after its first send timeout, and one that takes
// its response is renewed until all the time of the response ends, or the one that the application has to complete it
#define DEFERRED_RENEW_MAX					5000

typedef struct DeferredRenewEnd {

	// what the client takes each time, 0 for one that does not read
	size_t piece;
	// the milliseconds of all the sends of the response, 0 for the default
	unsigned int send_max;
	u32 deferred_timeout;
	// the seconds between which its thread is given back
	double least;
	double most;
	// whether it ended because the application did not complete it in time
	bool abandoned;

} DeferredRenewEnd;

static void deferred_test_renew_ends (
	const CerverHandlerType type, const DeferredRenewEnd *end, const char *message
) {

	DeferredServer server;
	HttpCerver *http_cerver = deferred_renew_prepare (&server, type, end->deferred_timeout);
	if (end->send_max) http_cerver_set_send_max_milliseconds (http_cerver, test_milliseconds (end->send_max));

	deferred_server_run (&server);

	const int fd = deferred_renew_connect (server.port, end->piece > 0);

	deferred_send (fd, "deferred/large", 1, 1);

	double failed = 0;
	const size_t taken = deferred_renew_take (fd, end->piece, &failed);

	(void) printf ("\t\t\t%zu bytes, its thread was given back after %.2f s\n", taken, failed);

	test_check (failed > 0, message);
	test_check (taken < DEFERRED_LARGE_SIZE, message);
	test_check (failed >= end->least, "the deferred response ended before its time");
	test_check (failed < end->most, message);

	test_check_unsigned_eq (__atomic_load_n (&deferred_large_sent, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&deferred_large_failed, __ATOMIC_SEQ_CST), 1, NULL);

	deferred_check_total (1);
	if (end->abandoned) test_check_unsigned_eq (__atomic_load_n (&deferred_late, __ATOMIC_SEQ_CST), 1, NULL);

	// the application is told once, and only when its time is the one that ended
	const unsigned int told = end->abandoned ? 1 : 0;
	test_check_unsigned_eq (
		test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], told, TEST_WAIT_SECONDS), told,
		"the application was not told that its time ended, or it was told of another end"
	);

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (http_cerver), 0,
		"the relief ended a response of a thread of the application"
	);

	(void) close (fd);

	deferred_server_stop (&server);

	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], told, NULL);
	test_check_unsigned_eq (__atomic_load_n (&deferred_deleted, __ATOMIC_SEQ_CST), 1, NULL);

}

static void deferred_tests_renew_ends (const CerverHandlerType type) {

	const double timeout = deferred_renew_seconds (DEFERRED_RENEW_TIMEOUT);
	const double max = deferred_renew_seconds (DEFERRED_RENEW_MAX);

	const DeferredRenewEnd no_reader = {
		0, 0, DEFERRED_RENEW_DEFERRED_TIMEOUT, 0.9 * timeout, 1.8 * timeout, false
	};
	deferred_test_renew_ends (
		type, &no_reader, "the deferred response of a client that does not read was given its send timeout again"
	);

	const DeferredRenewEnd all_its_time = {
		DEFERRED_RENEW_PIECE, DEFERRED_RENEW_MAX, DEFERRED_RENEW_DEFERRED_TIMEOUT,
		2.0 * timeout, max + (0.8 * timeout), false
	};
	deferred_test_renew_ends (type, &all_its_time, "a deferred response did not end with all its time");

	// all the time of its sends is the default, ten minutes: what ends it is the time to complete it
	const DeferredRenewEnd not_completed = {
		DEFERRED_RENEW_PIECE, 0, DEFERRED_RENEW_MAX, 2.0 * timeout, max + (0.8 * timeout), true
	};
	deferred_test_renew_ends (
		type, &not_completed, "a deferred response went on after the time that the application had to complete it"
	);

}

// a deferred response that a thread of the pool sends, the one of the handler of another request, is one that the
// relief watches: with the default times, and a client that does not read it, it ends when another request waits for
// that thread, long before its send timeout. Without event loops the thread of the request that was deferred waits for
// it, so the pool has one more
#define DEFERRED_RELAY_SOON					8.0

static void deferred_test_relay (const CerverHandlerType type) {

	const unsigned int threads = deferred_threads;
	deferred_threads = (type == CERVER_HANDLER_TYPE_EVENTS) ? 1 : 2;

	DeferredServer server;
	HttpCerver *http_cerver = deferred_server_prepare (&server, type, DEFERRED_RENEW_DEFERRED_TIMEOUT);
	deferred_threads = threads;

	http_cerver_set_send_pressure_relief (http_cerver, true);
	test_check_true (http_cerver_get_send_pressure_relief (http_cerver));

	deferred_server_run (&server);

	deferred_large_reset ();
	__atomic_store_n (&deferred_relayed, 0, __ATOMIC_SEQ_CST);

	// it never reads
	const int client = deferred_renew_connect (server.port, false);
	deferred_send (client, "deferred/kept", 1, 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	const int relay = deferred_connect (server.port);
	deferred_send (relay, "deferred/relay", 2, 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_relayed, 1, TEST_WAIT_SECONDS), 1, NULL);

	const double start = test_wait_now ();

	const int waiting = deferred_connect (server.port);
	deferred_send (waiting, "open", 3, 1);
	deferred_check_answer (waiting, 3);

	test_check (
		(test_wait_now () - start) < (DEFERRED_RELAY_SOON * (double) test_time_scale ()),
		"a request waited for the client of a deferred response that a thread of the pool sends"
	);

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (http_cerver), 1,
		"the relief did not end the deferred response that a thread of the pool sends"
	);
	test_check_unsigned_eq (__atomic_load_n (&deferred_large_failed, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&deferred_large_sent, __ATOMIC_SEQ_CST), 0, NULL);

	// the handler that sent it goes on
	deferred_check_answer (relay, 2);

	(void) close (waiting);
	(void) close (relay);
	(void) close (client);

	deferred_server_stop (&server);

}

static void deferred_tests_model (const CerverHandlerType type) {

	(void) printf ("\t\trace\n");
	deferred_test_race (type);

	(void) printf ("\t\tabandoned\n");
	deferred_test_nothing (type);
	deferred_test_rejected (type);
	deferred_test_timeout (type, "deferred/hold", DEFERRED_WORK_ANSWER);
	deferred_test_timeout (type, "deferred/hold", DEFERRED_WORK_JSON);
	deferred_test_timeout (type, "deferred/hold", DEFERRED_WORK_TEXT);
	deferred_test_timeout (type, "deferred/slow", DEFERRED_WORK_ANSWER);
	deferred_test_started (type);
	deferred_test_behind (type, false);
	deferred_test_behind (type, true);
	deferred_test_continue (type);
	deferred_test_head (type);
	deferred_test_open_ended (type);
	deferred_test_limited (type, true);
	deferred_test_limited (type, false);
	deferred_test_aborted (type);
	deferred_test_sent (type);
	deferred_test_completes (type);
	deferred_test_client (type);
	deferred_test_half_close (type, true);
	deferred_test_half_close (type, false);

	(void) printf ("\t\trenew\n");
	deferred_test_renew (type);
	deferred_tests_renew_ends (type);

	(void) printf ("\t\trelay\n");
	deferred_test_relay (type);

	(void) printf ("\t\tedge\n");
	deferred_test_edge (type);

	(void) printf ("\t\twriter\n");
	deferred_test_writer (type);

	(void) printf ("\t\tstop\n");
	deferred_test_stop (type, CERVER_DRAIN_POLICY_RUN, true);
	deferred_test_stop (type, CERVER_DRAIN_POLICY_RUN, false);
	deferred_test_stop (type, CERVER_DRAIN_POLICY_REJECT, true);
	deferred_test_stop (type, CERVER_DRAIN_POLICY_REJECT, false);
	deferred_test_stop_rejected (type, true);
	deferred_test_stop_rejected (type, false);
	deferred_test_stop_behind (type, true);
	deferred_test_stop_behind (type, false);

}

static void deferred_fds_raise (void) {

	struct rlimit limit = { 0, 0 };
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	if (limit.rlim_cur < DEFERRED_FDS) {
		limit.rlim_cur = DEFERRED_FDS;
		test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);
	}

}

void http_tests_deferred (void) {

	(void) printf ("Testing HTTP deferred responses...\n");

	deferred_fds_raise ();

	deferred_workers_start ();

	(void) printf ("\tevents\n");
	deferred_test_waiting ();
	deferred_tests_model (CERVER_HANDLER_TYPE_EVENTS);

	// a thread has a connection while it is kept: there are more of them than clients
	(void) printf ("\tthreads\n");
	deferred_threads = DEFERRED_THREADS << 2;
	deferred_tests_model (CERVER_HANDLER_TYPE_THREADS);

	// the connections of a poll are also handled by the threads
	(void) printf ("\tpoll\n");
	deferred_test_race (CERVER_HANDLER_TYPE_POLL);
	deferred_test_timeout (CERVER_HANDLER_TYPE_POLL, "deferred/hold", DEFERRED_WORK_TEXT);
	deferred_test_client (CERVER_HANDLER_TYPE_POLL);
	deferred_threads = DEFERRED_THREADS;

	deferred_workers_end ();

	(void) printf ("Done!\n");

}
