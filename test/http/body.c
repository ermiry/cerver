#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "cerver/http/core/external.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/types.h"

#include "../body.h"
#include "../test.h"
#include "../tls/tls.h"
#include "http.h"

// the bodies that a handler takes by pieces, against a real cerver with one event loop and raw sockets

#define BODY_PORT_BASE						((1 << 14) + (1 << 9))

#define BODY_ALARM							400

#define BODY_CONNECT_RETRIES				(1 << 10)
#define BODY_RECEIVE_TIMEOUT				30

#define BODY_RESPONSE_SIZE					(1 << 12)
#define BODY_REQUEST_SIZE					(1 << 10)

// the requests that another thread completes while their body arrives
#define BODY_CROSS_REQUESTS					200
#define BODY_CROSS_PIECES					64
#define BODY_CROSS_PIECE					997

#define BODY_BLOCK_SIZE						((size_t) 1 << 16)
#define BODY_BIG_BLOCKS						16
#define BODY_HUGE_BLOCKS					((size_t) 1 << 12)

// the most that the memory of the process grows with a body of 256 MB whose sink is slow
#define BODY_MEMORY_MAX						((long) 48 << 10)

#define BODY_NEXT_REQUESTS					300

#define BODY_LIMIT							1000

#define BODY_SHORT_TIMEOUT					400
#define BODY_SLOW_STEPS						12
#define BODY_NOT_READ_STEPS					60
#define BODY_STOP_MILLISECONDS				3000
#define BODY_STOP_TIMEOUT					2000
#define BODY_RESUME_STOPS					8
#define BODY_UNREAD_SEND_TIMEOUT			(1 << 19)
#define BODY_LATE_STOPS						3
#define BODY_RESUME_TIMEOUTS				8
#define BODY_REJECTED_TIMEOUT				1000
#define BODY_EXTERNAL_SIZE					((size_t) 300000)

static u16 body_port = BODY_PORT_BASE;

static unsigned int body_stopped = 0;

static const char *body_text = { "the pieces of a body, one after the other" };

#pragma region client

static int body_connect (const BodyServer *server) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (server->port);
	(void) inet_pton (AF_INET, TEST_DEFAULT_ADDRESS, &address.sin_addr);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	int fd = -1;
	for (unsigned int idx = 0; (idx < BODY_CONNECT_RETRIES) && (fd < 0); idx++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check (fd > -1, "socket () failed");

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;

			(void) nanosleep (&interval, NULL);
		}
	}

	test_check (fd > -1, "failed to connect to the test cerver");

	const struct timeval timeout = { BODY_RECEIVE_TIMEOUT, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (struct timeval));

	return fd;

}

// returns false when the cerver closed the connection
static bool body_send (const int fd, const void *data, const size_t length) {

	const char *bytes = (const char *) data;

	size_t sent = 0;
	bool open = true;
	while (open && (sent < length)) {
		const ssize_t result = send (fd, bytes + sent, length - sent, MSG_NOSIGNAL);
		if (result > 0) sent += (size_t) result;
		else open = false;
	}

	return open;

}

static void body_send_text (const int fd, const char *text) {

	test_check_true (body_send (fd, text, strlen (text)));

}

// reads one response with a length, or everything until the end of the connection without one
// returns its status, 0 when the connection ended without a response
static unsigned int body_response (const int fd, char *body, const size_t size) {

	char response[BODY_RESPONSE_SIZE] = { 0 };

	size_t used = 0;
	const char *end = NULL;
	ssize_t bytes = 1;
	while (!end && (bytes > 0) && (used < (BODY_RESPONSE_SIZE - 1))) {
		// a byte at a time: the response that follows stays in the socket
		bytes = recv (fd, response + used, 1, 0);
		if (bytes > 0) {
			used += (size_t) bytes;
			end = strstr (response, "\r\n\r\n");
		}
	}

	unsigned int status = 0;
	if (end) {
		test_check_int_eq (sscanf (response, "HTTP/1.1 %u", &status), 1, NULL);

		const char *field = strstr (response, "Content-Length: ");
		size_t length = field ? (size_t) strtoul (field + strlen ("Content-Length: "), NULL, 10) : 0;

		used = 0;
		while (length && (bytes > 0) && (used < (BODY_RESPONSE_SIZE - 1))) {
			bytes = recv (fd, response + used, length, 0);
			if (bytes > 0) {
				used += (size_t) bytes;
				length -= (size_t) bytes;
			}
		}

		test_check_unsigned_eq (length, 0, "the response is not complete");

		response[used] = '\0';
		if (body) (void) snprintf (body, size, "%.*s", (int) used, response);
	}

	return status;

}

// true when the cerver ends the connection
static bool body_ended (const int fd) {

	char byte = 0;
	const ssize_t bytes = recv (fd, &byte, 1, 0);

	return !bytes || ((bytes < 0) && (errno == ECONNRESET));

}

static void body_expect (
	const int fd, const char *event, const void *data, const size_t length
) {

	char expected[BODY_ANSWER_SIZE] = { 0 };
	(void) snprintf (
		expected, BODY_ANSWER_SIZE, BODY_ANSWER_FORMAT, event, length,
		(unsigned long long) body_hash (BODY_HASH_START, data, length)
	);

	char body[BODY_ANSWER_SIZE] = { 0 };
	test_check_unsigned_eq (body_response (fd, body, BODY_ANSWER_SIZE), 200, NULL);
	test_check_str_eq (body, expected, NULL);

}

// an answer that does not say what the body was
static void body_expect_event (const int fd, const char *event) {

	char body[BODY_ANSWER_SIZE] = { 0 };
	test_check_unsigned_eq (body_response (fd, body, BODY_ANSWER_SIZE), 200, NULL);
	const char *answer = body;
	test_check (!strncmp (answer, event, strlen (event)), answer);

}

static void body_head (char *head, const size_t length, const char *extra) {

	(void) snprintf (
		head, BODY_REQUEST_SIZE,
		"POST /body/take HTTP/1.1\r\nHost: localhost\r\n%sContent-Length: %zu\r\n\r\n", extra, length
	);

}

static void body_ping (const int fd) {

	body_send_text (fd, "GET /body/ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
	body_expect_event (fd, "Ping");

}

static BodyServer *body_start (const BodyOptions *options) {

	BodyServer *server = body_server_create (body_port++, options);
	body_server_run (server);

	return server;

}

static char *body_block (const size_t length) {

	char *block = (char *) malloc (length);
	test_check_ptr (block);

	for (size_t idx = 0; idx < length; idx++) block[idx] = (char) ('a' + (idx % 23));

	return block;

}

static void body_sleep (const unsigned int milliseconds) {

	(void) usleep ((useconds_t) milliseconds * 1000);

}

#pragma endregion

#pragma region cross

// another thread answers and completes the request while the loop still parses its body
static void body_test_cross (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_CROSS);

	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, (size_t) BODY_CROSS_PIECES * BODY_CROSS_PIECE, "");

	char *piece = body_block (BODY_CROSS_PIECE);

	for (unsigned int idx = 0; idx < BODY_CROSS_REQUESTS; idx++) {
		const int fd = body_connect (server);

		bool open = body_send (fd, head, strlen (head));
		for (unsigned int count = 0; open && (count < BODY_CROSS_PIECES); count++) {
			open = body_send (fd, piece, BODY_CROSS_PIECE);
		}

		body_expect_event (fd, "Cross");

		(void) close (fd);
	}

	const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();
	test_check_unsigned_eq (test_wait_counter (&body_finals, BODY_CROSS_REQUESTS, seconds), BODY_CROSS_REQUESTS, NULL);

	// a body that ended before the other thread completed its request
	const unsigned int canceled = __atomic_load_n (&body_events[CERVER_HTTP_BODY_EVENT_CANCELED], __ATOMIC_SEQ_CST);
	const unsigned int whole = __atomic_load_n (&body_events[CERVER_HTTP_BODY_EVENT_END], __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (canceled + whole, BODY_CROSS_REQUESTS, NULL);

	body_server_stop (server);

	test_check_unsigned_eq (__atomic_load_n (&body_after, __ATOMIC_SEQ_CST), BODY_CROSS_REQUESTS, NULL);
	test_check_unsigned_eq (__atomic_load_n (&body_finals, __ATOMIC_SEQ_CST), BODY_CROSS_REQUESTS, NULL);

	(void) printf ("\t\t%u canceled, %u whole\n", canceled, whole);

	free (piece);

}

#pragma endregion

#pragma region bodies

// the body in two sends cut at each byte of the request, with the next request in the same connection
static void body_test_cut_mode (const BodyMode mode, const char *request, const char *text) {

	BodyOptions options = body_options ();
	options.in_pool = (mode == BODY_MODE_READ);
	BodyServer *server = body_start (&options);

	body_counters_reset (mode);

	const size_t length = strlen (request);
	const int fd = body_connect (server);
	const int one = 1;
	(void) setsockopt (fd, IPPROTO_TCP, 1, &one, sizeof (int));

	for (size_t cut = 1; cut <= length; cut++) {
		test_check_true (body_send (fd, request, cut));
		body_sleep (1);
		test_check_true (body_send (fd, request + cut, length - cut));

		body_expect (fd, (mode == BODY_MODE_READ) ? "Read" : "End", text, strlen (text));
	}

	// two in one send
	char pipeline[BODY_REQUEST_SIZE * 2] = { 0 };
	(void) snprintf (pipeline, sizeof (pipeline), "%s%s", request, request);
	body_send_text (fd, pipeline);
	body_expect (fd, (mode == BODY_MODE_READ) ? "Read" : "End", text, strlen (text));
	body_expect (fd, (mode == BODY_MODE_READ) ? "Read" : "End", text, strlen (text));

	body_ping (fd);

	if (mode != BODY_MODE_READ) body_check_finals (CERVER_HTTP_BODY_EVENT_END, (unsigned int) length + 2);

	(void) close (fd);

	body_server_stop (server);

}

static void body_test_cuts (void) {

	char request[BODY_REQUEST_SIZE] = { 0 };
	body_head (request, strlen (body_text), "");
	(void) strncat (request, body_text, sizeof (request) - strlen (request) - 1);

	body_test_cut_mode (BODY_MODE_TAKE, request, body_text);
	body_test_cut_mode (BODY_MODE_THREAD_PAUSES, request, body_text);
	body_test_cut_mode (BODY_MODE_LOOP_PAUSES, request, body_text);
	body_test_cut_mode (BODY_MODE_READ, request, body_text);

}

static void body_test_chunks (void) {

	static const char *request = {
		"POST /body/take HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
		"5\r\nhello\r\n1;name=value\r\n,\r\n6\r\n world\r\n0\r\nX-Trailer: value\r\n\r\n"
	};

	body_test_cut_mode (BODY_MODE_TAKE, request, "hello, world");
	body_test_cut_mode (BODY_MODE_THREAD_PAUSES, request, "hello, world");
	body_test_cut_mode (BODY_MODE_LOOP_PAUSES, request, "hello, world");
	body_test_cut_mode (BODY_MODE_READ, request, "hello, world");

}

// a request without a body, and the endpoints that do not take it by pieces
// the parts of a multipart body are not parsed: its bytes are given as they arrive, also without a boundary
static void body_test_multipart (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_TAKE);

	const int fd = body_connect (server);
	char head[BODY_REQUEST_SIZE] = { 0 };
	for (unsigned int bounds = 0; bounds < 2; bounds++) {
		body_head (
			head, strlen (body_text),
			bounds ? "Content-Type: multipart/form-data; boundary=x\r\n" : "Content-Type: multipart/form-data\r\n"
		);
		body_send_text (fd, head);
		body_send_text (fd, body_text);
		body_expect (fd, "End", body_text, strlen (body_text));
	}
	(void) close (fd);

	body_server_stop (server);

}

static void body_test_none (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_TAKE);

	const int fd = body_connect (server);

	body_send_text (fd, "GET /body/take HTTP/1.1\r\nHost: localhost\r\n\r\n");
	body_expect_event (fd, "None");

	body_send_text (fd, "POST /body/take HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n");
	body_expect_event (fd, "None");

	(void) close (fd);

	body_server_stop (server);

	BodyOptions whole = body_options ();
	whole.whole = true;
	server = body_start (&whole);

	const int other = body_connect (server);
	body_send_text (other, "POST /body/take HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody");
	body_expect_event (other, "None");

	(void) close (other);

	body_server_stop (server);

	test_check_unsigned_eq (__atomic_load_n (&body_finals, __ATOMIC_SEQ_CST), 0, NULL);

}

// the client waits for the 100 before it sends its body
static void body_test_continue (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_TAKE);

	const int fd = body_connect (server);

	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, strlen (body_text), "Expect: 100-continue\r\n");

	for (unsigned int idx = 0; idx < 2; idx++) {
		body_send_text (fd, head);
		test_check_unsigned_eq (body_response (fd, NULL, 0), 100, NULL);

		body_send_text (fd, body_text);
		body_expect (fd, "End", body_text, strlen (body_text));
	}

	(void) close (fd);

	body_server_stop (server);

}

// a response that is written while the body arrives
static void body_test_echo (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_ECHO);

	const int fd = body_connect (server);

	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, 10, "");
	body_send_text (fd, head);
	body_send_text (fd, "first");

	char echo[BODY_RESPONSE_SIZE] = { 0 };
	size_t used = 0;
	while (!strstr (echo, "first")) {
		const ssize_t bytes = recv (fd, echo + used, sizeof (echo) - used - 1, 0);
		test_check_true (bytes > 0);
		used += (size_t) bytes;
	}

	// the first piece came back before the second one was sent
	body_send_text (fd, "again");

	while (!strstr (echo, "again\r\n0\r\n\r\n")) {
		const ssize_t bytes = recv (fd, echo + used, sizeof (echo) - used - 1, 0);
		test_check_true (bytes > 0);
		used += (size_t) bytes;
	}

	body_check_finals (CERVER_HTTP_BODY_EVENT_END, 1);

	(void) close (fd);

	body_server_stop (server);

}

#pragma endregion

#pragma region pauses

// the memory that the process has now, in KB
static long body_memory (void) {

	long pages = 0;
	long resident = 0;

	FILE *file = fopen ("/proc/self/statm", "r");
	test_check_ptr (file);
	test_check_int_eq (fscanf (file, "%ld %ld", &pages, &resident), 2, NULL);
	(void) fclose (file);

	return (resident * sysconf (_SC_PAGESIZE)) >> 10;

}

// the client stops while the body is paused, and the memory does not grow with the body
static void body_test_backpressure_mode (const BodyMode mode) {

	const bool reads = (mode == BODY_MODE_READ_HOLD);

	BodyOptions options = body_options ();
	options.in_pool = reads;
	BodyServer *server = body_start (&options);

	body_counters_reset (mode);

	const size_t length = BODY_HUGE_BLOCKS * BODY_BLOCK_SIZE;
	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, length, "");

	char *block = body_block (BODY_BLOCK_SIZE);
	u64 hash = BODY_HASH_START;
	for (size_t idx = 0; idx < BODY_HUGE_BLOCKS; idx++) hash = body_hash (hash, block, BODY_BLOCK_SIZE);

	const int fd = body_connect (server);

	const long before = body_memory ();
	long most = before;

	body_send_text (fd, head);
	body_send_text (fd, "a");
	CerverHttpContext *context = body_wait_context ();

	// everything that the kernel takes, until nothing moves
	size_t sent = 1;
	unsigned int idle = 0;
	while (idle < 20) {
		const size_t offset = sent % BODY_BLOCK_SIZE;
		const ssize_t bytes = send (fd, block + offset, BODY_BLOCK_SIZE - offset, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (bytes > 0) {
			sent += (size_t) bytes;
			idle = 0;
		}

		else {
			idle += 1;
			body_sleep (10);
		}
	}

	test_check_true (sent < length);

	if (reads) {
		test_counter_add (&body_returned);
	}

	else {
		test_check_unsigned_eq (__atomic_load_n (&body_pieces, __ATOMIC_SEQ_CST), 1, "a piece was given while paused");

		cerver_http_request_body_resume (context);
	}

	while (sent < length) {
		const size_t offset = sent % BODY_BLOCK_SIZE;
		test_check_true (body_send (fd, block + offset, BODY_BLOCK_SIZE - offset));
		sent += BODY_BLOCK_SIZE - offset;

		const long now = body_memory ();
		if (now > most) most = now;
	}

	char expected[BODY_ANSWER_SIZE] = { 0 };
	(void) snprintf (expected, BODY_ANSWER_SIZE, BODY_ANSWER_FORMAT, reads ? "Read" : "End", length, (unsigned long long) hash);
	char answer[BODY_ANSWER_SIZE] = { 0 };
	test_check_unsigned_eq (body_response (fd, answer, BODY_ANSWER_SIZE), 200, NULL);
	test_check_str_eq (answer, expected, NULL);

	(void) printf ("\t\t256 MB with %ld KB more\n", most - before);
	test_check_true ((most - before) < BODY_MEMORY_MAX);

	(void) close (fd);

	body_server_stop (server);

	free (block);

}

static void body_test_backpressure (void) {

	body_test_backpressure_mode (BODY_MODE_HOLD);

	body_test_backpressure_mode (BODY_MODE_READ_HOLD);

}

// a body of some blocks whose pieces are paused and resumed, from the loop and from other threads
static void body_test_pauses (void) {

	static const BodyMode modes[] = { BODY_MODE_TAKE, BODY_MODE_THREAD_PAUSES, BODY_MODE_LOOP_PAUSES, BODY_MODE_READ };

	char *block = body_block (BODY_BLOCK_SIZE * BODY_BIG_BLOCKS);

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		BodyOptions options = body_options ();
		options.in_pool = (modes[idx] == BODY_MODE_READ);
		BodyServer *server = body_start (&options);

		body_counters_reset (modes[idx]);

		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, BODY_BLOCK_SIZE * BODY_BIG_BLOCKS, "");

		const int fd = body_connect (server);
		for (unsigned int count = 0; count < 4; count++) {
			body_send_text (fd, head);
			test_check_true (body_send (fd, block, BODY_BLOCK_SIZE * BODY_BIG_BLOCKS));
			body_expect (
				fd, (modes[idx] == BODY_MODE_READ) ? "Read" : "End", block, BODY_BLOCK_SIZE * BODY_BIG_BLOCKS
			);
		}

		(void) close (fd);

		body_server_stop (server);
	}

	free (block);

}

// the next request arrives while the last piece of a body is resumed: its bytes are not of that body
static void body_test_pause_next (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_THREAD_PAUSES);

	const int fd = body_connect (server);
	const int one = 1;
	(void) setsockopt (fd, IPPROTO_TCP, 1, &one, sizeof (int));

	char request[BODY_REQUEST_SIZE] = { 0 };
	body_head (request, strlen (body_text), "");
	(void) strncat (request, body_text, sizeof (request) - strlen (request) - 1);

	for (unsigned int idx = 0; idx < BODY_NEXT_REQUESTS; idx++) {
		body_send_text (fd, request);
		while (__atomic_load_n (&body_pieces, __ATOMIC_SEQ_CST) <= idx) (void) usleep (1);
		body_send_text (fd, "GET /body/ping HTTP/1.1\r\nHost: localhost\r\n\r\n");

		body_expect (fd, "End", body_text, strlen (body_text));
		body_expect_event (fd, "Ping");
	}

	body_check_finals (CERVER_HTTP_BODY_EVENT_END, BODY_NEXT_REQUESTS);

	(void) close (fd);

	body_server_stop (server);

}

// a thread resumes the body while its handler still runs in a pool: nothing is given until it returns
static void body_test_slow_handler (void) {

	BodyOptions options = body_options ();
	options.in_pool = true;
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_SLOW_HANDLER);

	const int fd = body_connect (server);

	char request[BODY_REQUEST_SIZE] = { 0 };
	body_head (request, strlen (body_text), "");
	(void) strncat (request, body_text, sizeof (request) - strlen (request) - 1);

	for (unsigned int idx = 0; idx < 3; idx++) {
		__atomic_store_n (&body_returned, 0, __ATOMIC_SEQ_CST);

		body_send_text (fd, request);
		body_expect (fd, "End", body_text, strlen (body_text));
	}

	(void) close (fd);

	body_server_stop (server);

}

// a thread of the application reads the body, while the handler that deferred its response returns
typedef struct BodySender {

	int fd;
	const char *data;
	size_t length;

} BodySender;

static void *body_sender_thread (void *sender_ptr) {

	const BodySender *sender = (const BodySender *) sender_ptr;

	size_t sent = 0;
	while (sent < sender->length) {
		const ssize_t bytes = send (sender->fd, sender->data + sent, sender->length - sent, MSG_NOSIGNAL);
		test_check (bytes > 0, "the body was not sent");
		sent += (size_t) bytes;
	}

	return NULL;

}

// the threads of an external pool read the bodies of the requests that they take
static void body_test_external (void) {

	BodyOptions options = body_options ();
	options.external = true;
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_READ);

	int fd = body_connect (server);
	char *block = body_block (BODY_EXTERNAL_SIZE);
	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, BODY_EXTERNAL_SIZE, "");

	// over the bytes that wait for a reader, and the connection goes on with the next one
	for (unsigned int idx = 0; idx < BODY_NEXT_REQUESTS; idx++) {
		body_send_text (fd, head);

		CerverHttpContext *context = body_external_take (server);

		BodySender sender = { .fd = fd, .data = block, .length = BODY_EXTERNAL_SIZE };
		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, body_sender_thread, &sender), 0, NULL);

		body_read (context, false, false);
		test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
		body_expect (fd, "Read", block, BODY_EXTERNAL_SIZE);
	}

	// nobody takes it: its loop answers when its time in the queue ends, and its body was not read
	body_send_text (fd, head);
	body_send_text (fd, "a");
	char body[BODY_RESPONSE_SIZE] = { 0 };
	test_check_unsigned_eq (body_response (fd, body, BODY_RESPONSE_SIZE), 503, NULL);
	(void) close (fd);

	// the client leaves while a thread waits for more
	fd = body_connect (server);
	body_send_text (fd, head);
	body_send_text (fd, "a");
	CerverHttpContext *context = body_external_take (server);
	(void) shutdown (fd, SHUT_RDWR);
	(void) close (fd);
	body_read (context, false, false);
	test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), ECONNRESET, NULL);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

	// a request that is not completed is answered before its body ends
	fd = body_connect (server);
	body_send_text (fd, head);
	body_send_text (fd, "a");
	context = body_external_take (server);
	body_read (context, true, false);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);
	body_expect (fd, "Read", "a", 1);
	(void) close (fd);

	free (block);

	body_server_stop (server);

}

// a thread reads the body of a request that was taken, and completes it
static void body_external_read (CerverHttpContext *context) {

	test_counter_add (&body_threads);

	pthread_t id;
	test_check_int_eq (pthread_create (&id, NULL, body_read_thread, context), 0, NULL);
	(void) pthread_detach (id);

}

static unsigned int body_authentication (CerverHttpContext *context);
static unsigned int body_authentication_deferred (CerverHttpContext *context);

// a request that is authenticated in the thread that takes it enters the queue twice
static void body_test_external_authentication (void) {

	for (unsigned int deferred = 0; deferred < 2; deferred++) {
		BodyOptions options = body_options ();
		options.external = true;
		options.authentication = deferred ? body_authentication_deferred : body_authentication;
		BodyServer *server = body_start (&options);

		body_counters_reset (BODY_MODE_READ);

		const int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, strlen (body_text), "Authorization: valid\r\n");

		for (unsigned int count = 0; count < 3; count++) {
			body_send_text (fd, head);
			// the body with its head, and once a thread took it
			if (!count) body_send_text (fd, body_text);

			CerverHttpContext *context = body_external_take (server);
			body_external_read (context);

			if (count) body_send_text (fd, body_text);
			body_expect (fd, "Read", body_text, strlen (body_text));
		}

		body_head (head, strlen (body_text), "Authorization: wrong\r\n");
		body_send_text (fd, head);

		CerverHttpContext *context = NULL;
		test_check_int_eq (
			cerver_http_pool_take (server->pool, &context, test_milliseconds (BODY_REJECTED_TIMEOUT)),
			CERVER_HTTP_TAKE_TIMEOUT, NULL
		);
		test_check_unsigned_eq (body_response (fd, NULL, 0), 401, NULL);
		(void) close (fd);

		body_server_stop (server);
	}

}

// the drain ends a body that a thread reads, and answers the request that nobody took
static void body_test_external_stop (void) {

	BodyOptions options = body_options ();
	options.external = true;
	options.drain_timeout = 1;
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_READ);

	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, BODY_BLOCK_SIZE, "");

	const int taken = body_connect (server);
	body_send_text (taken, head);
	body_send_text (taken, "a");
	CerverHttpContext *context = body_external_take (server);
	body_external_read (context);

	const int queued = body_connect (server);
	body_send_text (queued, head);
	body_send_text (queued, "a");

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (!http_external_queue_count (server->pool->external)) {
		test_check (test_wait_now () < deadline, "the request was not queued");
		body_sleep (1);
	}

	body_server_stop (server);

	test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), ECANCELED, NULL);
	test_check_unsigned_eq (body_response (queued, NULL, 0), 503, NULL);

	(void) close (taken);
	(void) close (queued);

}

static void body_test_read_other (void) {

	for (unsigned int pool = 0; pool < 2; pool++) {
		BodyOptions options = body_options ();
		options.in_pool = pool;
		BodyServer *server = body_start (&options);

		body_counters_reset (BODY_MODE_READ_OTHER);

		const int fd = body_connect (server);

		char request[BODY_REQUEST_SIZE] = { 0 };
		body_head (request, strlen (body_text), "");
		(void) strncat (request, body_text, sizeof (request) - strlen (request) - 1);

		for (unsigned int idx = 0; idx < BODY_NEXT_REQUESTS; idx++) {
			body_send_text (fd, request);
			body_expect (fd, "Read", body_text, strlen (body_text));
		}

		(void) close (fd);

		body_server_stop (server);
	}

}

#pragma endregion

#pragma region ends

// the request is completed by the loop before its body ended: the response arrives, and the connection ends
static void body_test_early (void) {

	static const BodyMode modes[] = { BODY_MODE_EARLY, BODY_MODE_BEFORE, BODY_MODE_IGNORE, BODY_MODE_IGNORE };
	static const char *answers[] = { "Early", "Before", "Ignored", "Ignored" };

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		// the last one in a thread of a pool
		BodyOptions options = body_options ();
		options.in_pool = (idx == 3);
		BodyServer *server = body_start (&options);

		body_counters_reset (modes[idx]);

		const int fd = body_connect (server);

		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, BODY_BLOCK_SIZE, "");
		body_send_text (fd, head);
		body_send_text (fd, "a");

		body_expect_event (fd, answers[idx]);
		(void) shutdown (fd, SHUT_WR);
		test_check_true (body_ended (fd));

		if (modes[idx] != BODY_MODE_IGNORE) body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 1);

		(void) close (fd);

		body_server_stop (server);

		test_check_unsigned_eq (__atomic_load_n (&body_after, __ATOMIC_SEQ_CST), 1, NULL);
	}

}

// a pool handler that reads a part of the body and answers
static void body_test_read_part (void) {

	BodyOptions options = body_options ();
	options.in_pool = true;
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_READ_PART);

	const int fd = body_connect (server);

	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, BODY_BLOCK_SIZE, "");
	body_send_text (fd, head);
	body_send_text (fd, "a");

	body_expect_event (fd, "Read 1 ");

	(void) close (fd);

	body_server_stop (server);

}

// a response that ends with its connection and was aborted is not one that ended, also while the body arrives
static void body_test_aborted (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_ABORT);

	const int fd = body_connect (server);
	body_send_text (fd, "POST /body/take HTTP/1.0\r\nHost: localhost\r\nContent-Length: 1000\r\n\r\na");

	char response[BODY_RESPONSE_SIZE] = { 0 };
	ssize_t bytes = 1;
	while (bytes > 0) bytes = recv (fd, response, sizeof (response), 0);

	test_check_int_eq ((int) bytes, -1, "the connection ended as if its response was whole");
	test_check_int_eq (errno, ECONNRESET, NULL);

	body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 1);

	(void) close (fd);

	body_server_stop (server);

}

static void body_test_too_large (void) {

	char *block = body_block (BODY_LIMIT + 1);

	for (unsigned int pool = 0; pool < 2; pool++) {
		BodyOptions options = body_options ();
		options.in_pool = pool;
		options.max_body_size = BODY_LIMIT;
		BodyServer *server = body_start (&options);

		body_counters_reset (pool ? BODY_MODE_READ : BODY_MODE_TAKE);

		// the length says it before the handler
		int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, BODY_LIMIT + 1, "");
		body_send_text (fd, head);
		test_check_unsigned_eq (body_response (fd, NULL, 0), 413, NULL);
		(void) close (fd);

		test_check_unsigned_eq (__atomic_load_n (&body_handled, __ATOMIC_SEQ_CST), 0, NULL);

		fd = body_connect (server);
		body_send_text (fd, "POST /body/take HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n3e9\r\n");
		test_check_true (body_send (fd, block, BODY_LIMIT + 1));
		body_expect_event (fd, pool ? "Error" : "Too Large");
		(void) close (fd);

		if (pool) test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), EFBIG, NULL);
		else body_check_finals (CERVER_HTTP_BODY_EVENT_TOO_LARGE, 1);

		body_server_stop (server);
	}

	free (block);

}

static void body_test_invalid (void) {

	for (unsigned int pool = 0; pool < 2; pool++) {
		BodyOptions options = body_options ();
		options.in_pool = pool;
		BodyServer *server = body_start (&options);

		body_counters_reset (pool ? BODY_MODE_READ : BODY_MODE_TAKE);

		const int fd = body_connect (server);
		body_send_text (fd, "POST /body/take HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n");
		body_sleep (20);
		body_send_text (fd, "nothex\r\n");
		body_expect_event (fd, pool ? "Error" : "Invalid");
		test_check_true (body_ended (fd));
		(void) close (fd);

		if (pool) test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), EBADMSG, NULL);
		else body_check_finals (CERVER_HTTP_BODY_EVENT_INVALID, 1);

		body_server_stop (server);
	}

}

// the client leaves with its body half sent, closing or resetting its connection
static void body_test_client_left (void) {

	for (unsigned int idx = 0; idx < 4; idx++) {
		const bool pool = (idx & 1);
		BodyOptions options = body_options ();
		options.in_pool = pool;
		BodyServer *server = body_start (&options);

		body_counters_reset (pool ? BODY_MODE_READ : BODY_MODE_TAKE);

		const int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, BODY_BLOCK_SIZE, "");
		body_send_text (fd, head);
		body_send_text (fd, "half");

		const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();
		(void) test_wait_counter (&body_handled, 1, seconds);
		body_sleep (20);

		if (idx & 2) {
			const struct linger reset = { 1, 0 };
			(void) setsockopt (fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (struct linger));
		}
		(void) close (fd);

		if (!pool) body_check_finals (CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);
		else {
			test_check_unsigned_eq (test_wait_counter (&body_after, 1, seconds), 1, NULL);
			test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), ECONNRESET, NULL);
		}

		body_server_stop (server);

		test_check_unsigned_eq (__atomic_load_n (&body_after, __ATOMIC_SEQ_CST), 1, NULL);
	}

}

#pragma endregion

#pragma region times

// a body that stops moving, one that nobody resumes, and one that is slow and moves
static void body_test_timeout (void) {

	BodyOptions options = body_options ();
	options.request_timeout = test_milliseconds (BODY_SHORT_TIMEOUT);
	options.idle_timeout = test_milliseconds (BODY_SHORT_TIMEOUT * 20);

	static const BodyMode modes[] = { BODY_MODE_TAKE, BODY_MODE_HOLD, BODY_MODE_READ };

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		BodyOptions chosen = options;
		chosen.in_pool = (modes[idx] == BODY_MODE_READ);
		BodyServer *server = body_start (&chosen);

		body_counters_reset (modes[idx]);

		const int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, BODY_BLOCK_SIZE, "");
		body_send_text (fd, head);
		body_send_text (fd, "a");

		// the response is the one of the last event
		body_expect_event (fd, (modes[idx] == BODY_MODE_READ) ? "Error" : "Timeout");
		(void) close (fd);

		if (modes[idx] == BODY_MODE_READ) {
			test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), ETIMEDOUT, NULL);
		}
		else body_check_finals (CERVER_HTTP_BODY_EVENT_TIMEOUT, 1);

		body_server_stop (server);
	}

	// three times the time of the request in all, each byte in a fourth of it: only a total time of the
	// application, or the size of the body, limits it
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_TAKE);

	const int fd = body_connect (server);
	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, BODY_SLOW_STEPS, "");
	body_send_text (fd, head);
	for (unsigned int idx = 0; idx < BODY_SLOW_STEPS; idx++) {
		body_sleep (test_milliseconds (BODY_SHORT_TIMEOUT) / 4);
		body_send_text (fd, "a");
	}
	body_expect (fd, "End", "aaaaaaaaaaaa", BODY_SLOW_STEPS);
	(void) close (fd);

	body_server_stop (server);

}

// a client that sends its body and never reads its response: the time of the sends ends both
static void body_test_not_read (void) {

	BodyOptions options = body_options ();
	options.send_timeout = test_milliseconds (BODY_SHORT_TIMEOUT);
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_FLOOD);

	const int fd = body_connect (server);
	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, BODY_BLOCK_SIZE, "");
	body_send_text (fd, head);

	// a byte in each step keeps the time of its body
	unsigned int steps = 0;
	while (!__atomic_load_n (&body_finals, __ATOMIC_SEQ_CST) && (steps < BODY_NOT_READ_STEPS)) {
		(void) send (fd, "a", 1, MSG_NOSIGNAL);
		body_sleep (test_milliseconds (BODY_SHORT_TIMEOUT) / 4);
		steps += 1;
	}
	test_check (steps < BODY_NOT_READ_STEPS, "the body went on after its response failed");
	body_check_finals (CERVER_HTTP_BODY_EVENT_TIMEOUT, 1);
	(void) close (fd);

	body_server_stop (server);

}

// a request that waited in the queue has its whole time once it was taken, before its thread reads
static void body_test_external_time (void) {

	BodyOptions options = body_options ();
	options.external = true;
	options.request_timeout = test_milliseconds (BODY_SHORT_TIMEOUT * 3);
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_READ);

	const int fd = body_connect (server);
	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, 1, "");
	body_send_text (fd, head);

	body_sleep (test_milliseconds (BODY_SHORT_TIMEOUT * 2));
	CerverHttpContext *context = body_external_take (server);
	body_sleep (test_milliseconds (BODY_SHORT_TIMEOUT * 2));

	body_send_text (fd, "a");
	body_read (context, false, false);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);
	body_expect (fd, "Read", "a", 1);
	(void) close (fd);

	body_server_stop (server);

}

// a client that sends nothing more is waited for as long as any other that is idle, also when its request has more time
static void body_test_idle (void) {

	BodyOptions options = body_options ();
	options.request_timeout = test_milliseconds (BODY_SHORT_TIMEOUT * 20);
	options.idle_timeout = test_milliseconds (BODY_SHORT_TIMEOUT);
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_TAKE);

	const int fd = body_connect (server);
	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, BODY_BLOCK_SIZE, "");
	body_send_text (fd, head);
	body_send_text (fd, "a");

	const double start = test_wait_now ();
	body_expect_event (fd, "Timeout");
	test_check (
		(test_wait_now () - start) < ((double) test_milliseconds (BODY_SHORT_TIMEOUT * 10) / 1000),
		"the idle client had the time of its request"
	);
	body_check_finals (CERVER_HTTP_BODY_EVENT_TIMEOUT, 1);
	(void) close (fd);

	body_server_stop (server);

}

// a response that takes three times the time of its request, after its body: what is sent moves it too
static void body_test_slow_response (void) {

	BodyOptions options = body_options ();
	options.request_timeout = test_milliseconds (BODY_SHORT_TIMEOUT);
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_KEEP);

	const int fd = body_connect (server);
	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, 1, "Connection: close\r\n");
	body_send_text (fd, head);
	body_send_text (fd, "a");

	CerverHttpContext *context = body_wait_context ();
	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
	for (unsigned int idx = 0; idx < BODY_SLOW_STEPS; idx++) {
		body_sleep (test_milliseconds (BODY_SHORT_TIMEOUT) / 4);
		test_check_unsigned_eq (cerver_http_response_stream_write (context, "a", 1), 0, "the request ended before");
	}
	test_check_unsigned_eq (cerver_http_response_stream_end (context), 0, NULL);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

	char answer[BODY_RESPONSE_SIZE] = { 0 };
	size_t used = 0;
	ssize_t bytes = 1;
	while (bytes > 0) {
		bytes = recv (fd, answer + used, BODY_RESPONSE_SIZE - used - 1, 0);
		if (bytes > 0) used += (size_t) bytes;
	}
	const char *text = answer;
	test_check (!strncmp (text, "HTTP/1.1 200", strlen ("HTTP/1.1 200")), text);
	test_check (strstr (text, "\r\n0\r\n\r\n") != NULL, "the response was cut");
	(void) close (fd);

	body_server_stop (server);

}

// a body that another thread pauses is not one whose client is idle: only the time of its request runs
static void body_test_pause_idle (void) {

	BodyOptions options = body_options ();
	options.request_timeout = test_milliseconds (BODY_SHORT_TIMEOUT * 20);
	options.idle_timeout = test_milliseconds (BODY_SHORT_TIMEOUT);
	BodyServer *server = body_start (&options);

	body_counters_reset (BODY_MODE_SHARE);

	const int fd = body_connect (server);
	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, 2, "");
	body_send_text (fd, head);
	body_send_text (fd, "a");

	CerverHttpContext *context = body_wait_context ();
	body_sleep (test_milliseconds (BODY_SHORT_TIMEOUT) / 8);
	cerver_http_request_body_pause (context);

	body_sleep (test_milliseconds (BODY_SHORT_TIMEOUT) * 3);
	test_check_unsigned_eq (__atomic_load_n (&body_finals, __ATOMIC_SEQ_CST), 0, "it expired while it was paused");

	cerver_http_request_body_resume (context);
	body_send_text (fd, "b");
	body_expect (fd, "End", "ab", 2);

	(void) close (fd);

	body_server_stop (server);

}

#pragma endregion

#pragma region authentication

// the body is of the handler: who authenticates the request does not take it, nor waits for it
static void body_authentication_check (CerverHttpContext *context) {

	char byte = 0;
	errno = 0;
	test_check_int_eq ((int) cerver_http_request_body_read (context, &byte, 1), -1, NULL);
	test_check_int_eq (errno, EINVAL, NULL);

	cerver_http_request_body_pause (context);

}

static unsigned int body_authentication (CerverHttpContext *context) {

	body_authentication_check (context);

	const CerverHttpView header = cerver_http_request_header (context, HTTP_HEADER_AUTHORIZATION);

	return (header.data && !strcmp (header.data, "valid")) ? 0 : 1;

}

static void *body_authentication_thread (void *context_ptr) {

	CerverHttpContext *context = (CerverHttpContext *) context_ptr;

	const CerverHttpView header = cerver_http_request_header (context, HTTP_HEADER_AUTHORIZATION);
	const bool valid = (header.data && !strcmp (header.data, "valid"));

	body_sleep (5);

	body_authentication_check (context);

	(void) cerver_http_context_authentication_complete (context, valid);

	(void) __atomic_sub_fetch (&body_threads, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

static unsigned int body_authentication_deferred (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_authentication_defer (context), 0, NULL);

	test_counter_add (&body_threads);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, body_authentication_thread, context), 0, NULL);
	(void) pthread_detach (thread);

	return 0;

}

static void body_test_authentication (void) {

	for (unsigned int idx = 0; idx < 8; idx++) {
		const bool pool = (idx & 1);
		BodyOptions options = body_options ();
		options.in_pool = pool;
		options.authentication = (idx & 2) ? body_authentication_deferred : body_authentication;
		options.authentication_with_body = (idx & 4);
		BodyServer *server = body_start (&options);

		body_counters_reset (pool ? BODY_MODE_READ : BODY_MODE_TAKE);

		int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, strlen (body_text), "Authorization: wrong\r\n");
		body_send_text (fd, head);
		test_check_unsigned_eq (body_response (fd, NULL, 0), 401, NULL);
		(void) close (fd);

		test_check_unsigned_eq (__atomic_load_n (&body_handled, __ATOMIC_SEQ_CST), 0, NULL);

		fd = body_connect (server);
		body_head (head, strlen (body_text), "Authorization: valid\r\n");
		for (unsigned int count = 0; count < 3; count++) {
			body_send_text (fd, head);
			// the body with its head, and after its handler has it
			if (count) body_sleep (20);
			body_send_text (fd, body_text);
			body_expect (fd, pool ? "Read" : "End", body_text, strlen (body_text));
		}
		(void) close (fd);

		body_server_stop (server);
	}

}

#pragma endregion

#pragma region secure

#define BODY_SECURE_CHUNK					(1 << 14)
#define BODY_SERVER_NAME					"localhost"
#define BODY_RECORD_SIZE					69

typedef struct BodySecure {

	int fd;
	RawTls *raw;

} BodySecure;

static void body_secure_flush (BodySecure *client) {

	char chunk[BODY_SECURE_CHUNK];

	size_t taken = 0;
	while ((taken = raw_tls_take (client->raw, chunk, sizeof (chunk))) > 0) {
		test_check_true (body_send (client->fd, chunk, taken));
	}

}

static bool body_secure_pump (BodySecure *client) {

	char chunk[BODY_SECURE_CHUNK];

	const ssize_t bytes = recv (client->fd, chunk, sizeof (chunk), 0);

	return (bytes > 0) && raw_tls_give (client->raw, chunk, (size_t) bytes);

}

static BodySecure body_secure_connect (const BodyServer *server, const TestCertificates *certificates) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));
	options.server_name = BODY_SERVER_NAME;
	options.authority = certificates->authority;

	BodySecure client = { .fd = body_connect (server), .raw = raw_tls_create (&options) };
	test_check_ptr (client.raw);

	RawTlsStep step = raw_tls_handshake (client.raw);
	while (step == RAW_TLS_STEP_READ) {
		body_secure_flush (&client);
		test_check_true (body_secure_pump (&client));
		step = raw_tls_handshake (client.raw);
	}
	test_check_int_eq (step, RAW_TLS_STEP_DONE, "the handshake did not end");
	body_secure_flush (&client);

	return client;

}

static void body_secure_send (BodySecure *client, const char *data, const size_t length) {

	for (size_t offset = 0; offset < length; offset += BODY_SECURE_CHUNK) {
		const size_t left = length - offset;
		test_check_int_eq (
			raw_tls_write (client->raw, data + offset, (left < BODY_SECURE_CHUNK) ? left : BODY_SECURE_CHUNK),
			RAW_TLS_STEP_DONE, NULL
		);
		body_secure_flush (client);
	}

}

static void body_secure_expect (BodySecure *client, const char *expected) {

	char answer[BODY_RESPONSE_SIZE] = { 0 };
	size_t used = 0;
	bool open = true;
	while (open && !strstr (answer, expected)) {
		size_t read = 0;
		const RawTlsStep step = raw_tls_read (client->raw, answer + used, sizeof (answer) - used - 1, &read);
		used += read;
		if (step == RAW_TLS_STEP_READ) open = body_secure_pump (client);
		else open = (step == RAW_TLS_STEP_DONE);
	}

	const char *text = answer;
	test_check (strstr (text, expected) != NULL, text);

}

static void body_secure_close (BodySecure *client) {

	(void) close (client->fd);
	raw_tls_delete (client->raw);

}

// the same bodies over TLS: a record can have the end of a body and the request that follows it
static void body_test_secure (void) {

	static const BodyMode modes[] = {
		BODY_MODE_TAKE, BODY_MODE_THREAD_PAUSES, BODY_MODE_LOOP_PAUSES, BODY_MODE_READ, BODY_MODE_READ_OTHER
	};

	TestCertificates certificates;
	test_certificates_create (&certificates);

	const size_t length = BODY_BLOCK_SIZE * BODY_BIG_BLOCKS;
	char *block = body_block (length);

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		const bool reads = (modes[idx] == BODY_MODE_READ) || (modes[idx] == BODY_MODE_READ_OTHER);
		BodyOptions options = body_options ();
		options.in_pool = (modes[idx] == BODY_MODE_READ);
		BodyServer *server = body_server_create (body_port++, &options);

		TlsSettings *settings = tls_settings_create ();
		test_check_ptr (settings);
		test_check_unsigned_eq (
			tls_settings_add_certificate (settings, certificates.server_chain, certificates.server_key), 0, NULL
		);
		test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

		body_server_run (server);

		body_counters_reset (modes[idx]);

		BodySecure client = body_secure_connect (server, &certificates);

		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, length, "");

		char expected[BODY_ANSWER_SIZE] = { 0 };
		(void) snprintf (
			expected, BODY_ANSWER_SIZE, BODY_ANSWER_FORMAT, reads ? "Read" : "End", length,
			(unsigned long long) body_hash (BODY_HASH_START, block, length)
		);
		for (unsigned int count = 0; count < 3; count++) {
			body_secure_send (&client, head, strlen (head));
			body_secure_send (&client, block, length);
			body_secure_expect (&client, expected);
		}

		// two requests in one record
		char pipeline[BODY_REQUEST_SIZE * 2] = { 0 };
		body_head (head, strlen (body_text), "");
		(void) snprintf (
			pipeline, sizeof (pipeline), "%s%sGET /body/ping HTTP/1.1\r\nHost: localhost\r\n\r\n", head, body_text
		);
		body_secure_send (&client, pipeline, strlen (pipeline));
		body_secure_expect (&client, "Ping");

		body_secure_close (&client);

		// a client that leaves in the middle, or that only says that it ends
		for (unsigned int says = 0; says < 2; says++) {
			body_counters_reset (modes[idx]);

			client = body_secure_connect (server, &certificates);
			body_head (head, length, "");
			body_secure_send (&client, head, strlen (head));
			body_secure_send (&client, "a", 1);
			(void) test_wait_counter (&body_handled, 1, TEST_WAIT_SECONDS * test_time_scale ());
			body_sleep (20);
			if (says) {
				raw_tls_close (client.raw);
				body_secure_flush (&client);
			}

			else body_secure_close (&client);

			if (reads) {
				test_check_unsigned_eq (
					test_wait_counter (&body_after, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL
				);
				test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), ECONNRESET, NULL);
			}
			else body_check_finals (CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);

			if (says) body_secure_close (&client);
		}

		body_server_stop (server);
	}

	free (block);

	test_certificates_delete (&certificates);

}

static void *body_late_thread (void *context_ptr) {

	body_sleep (test_milliseconds (BODY_SHORT_TIMEOUT));

	test_check_unsigned_eq (cerver_http_context_complete ((CerverHttpContext *) context_ptr), 0, NULL);

	return NULL;

}

// a record that is not valid in the middle of a body, whose request is completed much later: after the times of its
// connection, or while the cerver stops
static void body_test_secure_failed (void) {

	TestCertificates certificates;
	test_certificates_create (&certificates);

	// the head of a record of the application, and bytes that were not encrypted
	unsigned char record[BODY_RECORD_SIZE] = { RAW_TLS_RECORD_APPLICATION, 3, 3, 0, BODY_RECORD_SIZE - 5 };

	for (unsigned int stops = 0; stops < 2; stops++) {
		BodyOptions options = body_options ();
		options.request_timeout = test_milliseconds (BODY_SHORT_TIMEOUT) / 4;
		options.rejects = stops;
		BodyServer *server = body_server_create (body_port++, &options);

		TlsSettings *settings = tls_settings_create ();
		test_check_ptr (settings);
		test_check_unsigned_eq (
			tls_settings_add_certificate (settings, certificates.server_chain, certificates.server_key), 0, NULL
		);
		test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

		body_server_run (server);

		body_counters_reset (BODY_MODE_KEEP);

		BodySecure client = body_secure_connect (server, &certificates);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, BODY_BLOCK_SIZE, "");
		body_secure_send (&client, head, strlen (head));
		body_secure_send (&client, "a", 1);
		(void) test_wait_counter (&body_pieces, 1, TEST_WAIT_SECONDS * test_time_scale ());

		test_check_true (body_send (client.fd, record, BODY_RECORD_SIZE));
		body_check_finals (CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);

		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, body_late_thread, body_wait_context ()), 0, NULL);

		// the times of the connection pass before it is completed
		if (!stops) test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

		body_server_stop (server);

		if (stops) test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

		test_check_unsigned_eq (__atomic_load_n (&body_after, __ATOMIC_SEQ_CST), 1, NULL);

		body_secure_close (&client);
	}

	test_certificates_delete (&certificates);

}

// the bytes of a body that arrived before its client ended are given before its end, however it ended: with a FIN, or
// with a reset right after its last byte, that reaches the cerver together with them. With TLS they are the ones that
// its session already has when the read of its socket fails
#define BODY_RESET_LENGTH					20000
#define BODY_RESET_RUNS						50

// the descriptors of the process, once their count does not move: the connections that ended are closed
static unsigned int body_reset_descriptors (void) {

	const struct timespec interval = { 0, 10 * TEST_WAIT_POLL_NANOSECONDS };

	unsigned int descriptors = 0;
	unsigned int last = UINT32_MAX;
	for (unsigned int same = 0; same < 30; same++) {
		descriptors = 0;

		DIR *directory = opendir ("/proc/self/fd");
		test_check_ptr (directory);
		while (readdir (directory)) descriptors += 1;
		(void) closedir (directory);

		if (descriptors != last) same = 0;
		last = descriptors;

		(void) nanosleep (&interval, NULL);
	}

	return descriptors;

}

static void body_test_reset (void) {

	TestCertificates certificates;
	test_certificates_create (&certificates);

	char *block = body_block (BODY_RESET_LENGTH);

	// a body that says a byte more than it sends, so it is cut, and one that is whole
	char cut_head[BODY_REQUEST_SIZE] = { 0 };
	char whole_head[BODY_REQUEST_SIZE] = { 0 };
	body_head (cut_head, BODY_RESET_LENGTH + 1, "");
	body_head (whole_head, BODY_RESET_LENGTH, "");

	// the fifth and the sixth are a reset in the second request of a connection: its session has nothing of its own
	// left to send. The last two are a whole request and a reset: it is handled, and its response has nowhere to go
	for (unsigned int idx = 0; idx < 8; idx++) {
		const bool secure = (idx & 1);
		const bool reset = (idx & 2) || (idx >= 4);
		const bool second = (idx == 4) || (idx == 5);
		const bool whole = (idx >= 6);
		const char *head = whole ? whole_head : cut_head;

		BodyOptions options = body_options ();
		BodyServer *server = body_server_create (body_port++, &options);

		if (secure) {
			TlsSettings *settings = tls_settings_create ();
			test_check_ptr (settings);
			test_check_unsigned_eq (
				tls_settings_add_certificate (settings, certificates.server_chain, certificates.server_key), 0, NULL
			);
			test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);
		}

		body_server_run (server);

		(void) printf (
			"\t\t%s, %s%s%s\n", secure ? "TLS" : "clear text", reset ? "reset" : "FIN",
			second ? ", second request" : "", whole ? ", whole request" : ""
		);

		const unsigned int descriptors = body_reset_descriptors ();

		for (unsigned int run = 0; run < BODY_RESET_RUNS; run++) {
			body_counters_reset (BODY_MODE_TAKE);

			static const char *ping = { "GET /body/ping HTTP/1.1\r\nHost: localhost\r\n\r\n" };

			BodySecure client = { .fd = -1, .raw = NULL };
			if (secure) {
				client = body_secure_connect (server, &certificates);

				if (second) {
					body_secure_send (&client, ping, strlen (ping));
					body_secure_expect (&client, "Ping");
				}

				body_secure_send (&client, head, strlen (head));
				body_secure_send (&client, block, BODY_RESET_LENGTH);
			}

			else {
				client.fd = body_connect (server);

				if (second) {
					body_send_text (client.fd, ping);
					test_check_unsigned_eq (body_response (client.fd, NULL, 0), 200, NULL);
				}

				body_send_text (client.fd, head);
				test_check_true (body_send (client.fd, block, BODY_RESET_LENGTH));
			}

			// nothing of what was written waits in the client: a reset would drop it there, and it would never arrive.
			// Over TLS it matters: the last message of its handshake is not acknowledged yet, and the bytes after
			// it would wait for that
			const int nodelay = 1;
			(void) setsockopt (client.fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof (int));

			if (reset) {
				// what the cerver sent is not read, and nothing is waited for
				const struct linger linger = { 1, 0 };
				(void) setsockopt (client.fd, SOL_SOCKET, SO_LINGER, &linger, sizeof (struct linger));
			}

			else {
				// a FIN: what the cerver sent is read, so the close is not a reset
				(void) shutdown (client.fd, SHUT_WR);

				char rest[BODY_RESPONSE_SIZE];
				while (recv (client.fd, rest, sizeof (rest), 0) > 0);
			}

			(void) close (client.fd);
			if (client.raw) raw_tls_delete (client.raw);

			// the body was cut, after every byte that arrived; one that arrived whole ended, whatever came after it
			body_check_finals (whole ? CERVER_HTTP_BODY_EVENT_END : CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);
			test_check_unsigned_eq (
				__atomic_load_n (&body_bytes, __ATOMIC_SEQ_CST), BODY_RESET_LENGTH,
				"the bytes that arrived before the end of the connection were not all given"
			);
			test_check_unsigned_eq (
				__atomic_load_n (&body_events[CERVER_HTTP_BODY_EVENT_END], __ATOMIC_SEQ_CST), whole ? 1 : 0,
				"a body that was cut is never one that ended"
			);
		}

		// no connection waits for a client that is gone: each one was closed after its body, or after the response
		// that could not leave
		test_check (body_reset_descriptors () <= descriptors, "connections of clients that left are still open");

		body_server_stop (server);
	}

	free (block);

	test_certificates_delete (&certificates);

}

// the descriptors of the process right now
static unsigned int body_reset_descriptors_now (void) {

	unsigned int descriptors = 0;

	DIR *directory = opendir ("/proc/self/fd");
	test_check_ptr (directory);
	while (readdir (directory)) descriptors += 1;
	(void) closedir (directory);

	return descriptors;

}

// clients of TLS that end their session right after its handshake, with their close_notify and a reset behind it:
// what the session of the cerver wrote by itself can not be sent, and nothing is left to read. Their connections
// end at once: none waits for the time that a client has to take the end of the cerver
#define BODY_RESET_CLOSED_MILLISECONDS		500

static void body_test_reset_closed (void) {

	TestCertificates certificates;
	test_certificates_create (&certificates);

	BodyOptions options = body_options ();
	BodyServer *server = body_server_create (body_port++, &options);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates.server_chain, certificates.server_key), 0, NULL
	);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

	body_server_run (server);

	// a connection first, so the cerver has everything that it opens once
	BodySecure first = body_secure_connect (server, &certificates);
	body_secure_close (&first);

	const unsigned int descriptors = body_reset_descriptors ();

	for (unsigned int run = 0; run < BODY_RESET_RUNS; run++) {
		BodySecure client = body_secure_connect (server, &certificates);

		const int nodelay = 1;
		(void) setsockopt (client.fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof (int));

		raw_tls_close (client.raw);
		body_secure_flush (&client);

		const struct linger linger = { 1, 0 };
		(void) setsockopt (client.fd, SOL_SOCKET, SO_LINGER, &linger, sizeof (struct linger));

		body_secure_close (&client);
	}

	const struct timespec interval = { 0, 10 * TEST_WAIT_POLL_NANOSECONDS };
	unsigned int waited = 0;
	while ((body_reset_descriptors_now () > descriptors) && (waited < BODY_RESET_CLOSED_MILLISECONDS)) {
		(void) nanosleep (&interval, NULL);
		waited += 10;
	}

	test_check (
		body_reset_descriptors_now () <= descriptors, "connections whose clients ended their sessions wait for a time"
	);

	body_server_stop (server);

	test_certificates_delete (&certificates);

}

#pragma endregion

#pragma region stop

// the cerver stops with bodies that did not end: each one has its last event
static void body_test_stop (void) {

	static const BodyMode modes[] = { BODY_MODE_TAKE, BODY_MODE_HOLD, BODY_MODE_READ };

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		BodyOptions options = body_options ();
		options.in_pool = (modes[idx] == BODY_MODE_READ);
		options.drain_timeout = 1;
		BodyServer *server = body_start (&options);

		body_counters_reset (modes[idx]);

		const int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, BODY_BLOCK_SIZE, "");
		body_send_text (fd, head);
		body_send_text (fd, "a");

		const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();
		(void) test_wait_counter (&body_handled, 1, seconds);
		body_sleep (20);

		body_server_stop (server);

		if (modes[idx] == BODY_MODE_READ) {
			test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), ECANCELED, NULL);
		}
		else body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 1);

		(void) close (fd);
	}

}

// the time of a request ends while another thread resumes its body: it is counted once, although its own end waits for it
static void body_test_resume_timeout (void) {

	BodyOptions options = body_options ();
	options.request_timeout = test_milliseconds (BODY_SHORT_TIMEOUT) / 4;

	for (unsigned int idx = 0; idx < BODY_RESUME_TIMEOUTS; idx++) {
		BodyServer *server = body_start (&options);

		const bool silent = idx & 1;
		body_counters_reset (silent ? BODY_MODE_RESUMED_SILENT : BODY_MODE_RESUMED);

		const int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, 2, "");
		(void) strcat (head, "a");
		body_send_text (fd, head);
		body_thread_start (body_wait_context (), false);

		body_check_finals (CERVER_HTTP_BODY_EVENT_TIMEOUT, 1);
		body_threads_wait ();
		test_check_unsigned_eq (body_response (fd, NULL, 0), silent ? 500 : 200, NULL);
		(void) close (fd);

		test_check (
			__atomic_load_n (&((const HttpCerver *) server->http_cerver)->n_timeout_requests, __ATOMIC_SEQ_CST) <= 1,
			"the timeout was counted again"
		);

		body_server_stop (server);
	}

}

// a request is completed while another thread resumes its body, and its time ends before that thread gives it back: it
// did not end by its time
static void body_test_resume_completed (void) {

	BodyOptions options = body_options ();
	options.request_timeout = test_milliseconds (BODY_SHORT_TIMEOUT);

	for (unsigned int idx = 0; idx < BODY_RESUME_TIMEOUTS; idx++) {
		BodyServer *server = body_start (&options);

		body_counters_reset (BODY_MODE_RESUMED_CROSS);

		const int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, 2, "");
		(void) strcat (head, "a");
		body_send_text (fd, head);

		CerverHttpContext *context = body_wait_context ();
		body_thread_start (context, false);
		body_resumed_wait (context);
		body_answer (context, "Cross", 0, 0);
		test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

		body_expect_event (fd, "Cross");
		body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 1);
		body_threads_wait ();
		(void) close (fd);

		test_check_unsigned_eq (
			__atomic_load_n (&((const HttpCerver *) server->http_cerver)->n_timeout_requests, __ATOMIC_SEQ_CST), 0, NULL
		);

		body_server_stop (server);
	}

}

// the cerver stops while another thread resumes the last body: its loop is not released until the thread left it
static void body_test_resume_stop (void) {

	for (unsigned int idx = 0; idx < BODY_RESUME_STOPS; idx++) {
		const BodyOptions options = body_options ();
		BodyServer *server = body_start (&options);

		body_counters_reset (BODY_MODE_HOLD);

		const int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, 2, "");
		body_send_text (fd, head);
		body_send_text (fd, "a");
		CerverHttpContext *context = body_wait_context ();
		body_send_text (fd, "b");

		body_thread_start (context, false);

		body_server_stop (server);

		body_check_finals (CERVER_HTTP_BODY_EVENT_END, 1);

		(void) close (fd);
	}

}

// returns whether the cerver was drained
static bool body_stop_unread (const BodyMode mode) {

	const unsigned int released = __atomic_load_n (&body_released, __ATOMIC_SEQ_CST);

	BodyOptions options = body_options ();
	options.in_pool = (mode != BODY_MODE_FLOOD);
	options.drain_timeout = 1;
	options.send_timeout = test_milliseconds (BODY_UNREAD_SEND_TIMEOUT);
	BodyServer *server = body_start (&options);

	body_counters_reset (mode);

	const int fd = body_connect (server);
	char head[BODY_REQUEST_SIZE] = { 0 };
	body_head (head, BODY_BLOCK_SIZE, "");
	body_send_text (fd, head);
	body_send_text (fd, "a");

	// the piece is counted after its response was written
	(void) test_wait_counter (
		(mode == BODY_MODE_FLOOD) ? &body_pieces : &body_handled, 1, TEST_WAIT_SECONDS * test_time_scale ()
	);
	body_sleep (test_milliseconds (BODY_SHORT_TIMEOUT) / 4);

	body_server_stop (server);

	const bool drained = __atomic_load_n (&body_released, __ATOMIC_SEQ_CST) > released;

	if (mode == BODY_MODE_FLOOD) body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 1);

	// the first read comes after its connection was cut
	else {
		const int expected = (mode == BODY_MODE_FLOOD_READ) ? ECONNRESET : ECANCELED;
		test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), expected, NULL);
	}

	(void) close (fd);

	return drained;

}

// the cerver stops with a body that did not end and a client that does not read its response, whose send timeout is
// longer than the drain: the body has its last event, the output is cut, and the cerver is drained
static void body_test_stop_unread (void) {

	test_check (body_stop_unread (BODY_MODE_FLOOD), "the cerver was not drained");
	test_check (body_stop_unread (BODY_MODE_FLOOD_READ), "the cerver was not drained");

}

// a response that leaves in the last second of the drain, and its connection waits for a client that does not close. The
// times of the grace are short and fixed, so a busy machine can be late: one that never cuts it fails all of them
static void body_test_stop_late (void) {

	bool drained = false;
	for (unsigned int idx = 0; (idx < BODY_LATE_STOPS) && !drained; idx++) drained = body_stop_unread (BODY_MODE_READ_LATE);

	test_check (drained, "the cerver was not drained");

}

static void *body_stop_thread (void *server_ptr) {

	body_server_stop ((BodyServer *) server_ptr);

	test_counter_add (&body_stopped);

	return NULL;

}

// a client that sends a byte at a time while the cerver stops: each one moves the time of its request, so only the
// time of the drain limits it. Without one the cerver waits until the client ends its body, or stops sending it
static void body_test_stop_slow (void) {

	for (unsigned int idx = 0; idx < 3; idx++) {
		// the drain has a second, then none with a body that ends, then none with a client that stops
		BodyOptions options = body_options ();
		options.request_timeout = test_milliseconds (BODY_STOP_TIMEOUT);
		options.idle_timeout = test_milliseconds (BODY_STOP_TIMEOUT * 4);
		options.drain_timeout = 1;
		options.drain_waits = (idx > 0);
		BodyServer *server = body_start (&options);

		body_counters_reset (BODY_MODE_TAKE);
		__atomic_store_n (&body_stopped, 0, __ATOMIC_SEQ_CST);

		// three seconds, or more: over the time of the drain and the one of the request
		const unsigned int step = test_milliseconds (BODY_STOP_TIMEOUT) / 20;
		const unsigned int steps = (BODY_STOP_MILLISECONDS / step) + (BODY_SLOW_STEPS * 2);

		const int fd = body_connect (server);
		char head[BODY_REQUEST_SIZE] = { 0 };
		body_head (head, steps + 1, "");
		body_send_text (fd, head);
		body_send_text (fd, "a");
		(void) test_wait_counter (&body_pieces, 1, TEST_WAIT_SECONDS * test_time_scale ());

		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, body_stop_thread, server), 0, NULL);

		const unsigned int sent = (idx == 2) ? (steps - 1) : steps;
		for (unsigned int count = 0; count < sent; count++) {
			body_sleep (step);

			if (idx) {
				test_check_unsigned_eq (
					__atomic_load_n (&body_stopped, __ATOMIC_SEQ_CST), 0, "it stopped before the body ended"
				);
			}
			(void) send (fd, "a", 1, MSG_NOSIGNAL);
		}

		static const CerverHttpBodyEvent events[] = {
			CERVER_HTTP_BODY_EVENT_CANCELED, CERVER_HTTP_BODY_EVENT_END, CERVER_HTTP_BODY_EVENT_TIMEOUT
		};
		body_check_finals (events[idx], 1);

		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

		(void) close (fd);
	}

}

#pragma endregion

void http_tests_body (void) {

	(void) printf ("Testing HTTP bodies by pieces...\n");

	(void) signal (SIGPIPE, SIG_IGN);
	(void) alarm (BODY_ALARM * test_time_scale ());

	test_run (body_test_cross);
	test_run (body_test_cuts);
	test_run (body_test_chunks);
	test_run (body_test_multipart);
	test_run (body_test_none);
	test_run (body_test_continue);
	test_run (body_test_echo);
	test_run (body_test_backpressure);
	test_run (body_test_pauses);
	test_run (body_test_pause_next);
	test_run (body_test_slow_handler);
	test_run (body_test_read_other);
	test_run (body_test_external);
	test_run (body_test_external_authentication);
	test_run (body_test_external_stop);
	test_run (body_test_early);
	test_run (body_test_read_part);
	test_run (body_test_aborted);
	test_run (body_test_too_large);
	test_run (body_test_invalid);
	test_run (body_test_client_left);
	test_run (body_test_timeout);
	test_run (body_test_not_read);
	test_run (body_test_external_time);
	test_run (body_test_idle);
	test_run (body_test_slow_response);
	test_run (body_test_pause_idle);
	test_run (body_test_authentication);
	test_run (body_test_secure);
	test_run (body_test_secure_failed);
	test_run (body_test_reset);
	test_run (body_test_reset_closed);
	test_run (body_test_stop);
	test_run (body_test_stop_unread);
	test_run (body_test_stop_late);
	test_run (body_test_resume_timeout);
	test_run (body_test_resume_completed);
	test_run (body_test_resume_stop);
	test_run (body_test_stop_slow);

	(void) alarm (0);

	(void) printf ("Done!\n");

}
