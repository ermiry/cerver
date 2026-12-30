#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>

#include <cerver/handler/handler.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "http.h"

// the stop delay of a cerver (cerver_set_stop_delay ()): between the request to stop and the stop the cerver tells
// that it is leaving, and it still takes connections and requests

// the ports after the ones of the works after the responses
#define LEAVE_PORT_BASE						((1 << 13) + (1 << 12) + (1 << 11) + (1 << 9))

#define LEAVE_THREADS						(1 << 2)
#define LEAVE_CONNECTIONS					(1 << 6)
#define LEAVE_DRAIN_TIMEOUT					1

// a delay that the test waits whole, and one that only a second request ends in time
#define LEAVE_DELAY_MILLISECONDS			(1 << 9)
#define LEAVE_DELAY_LONG_MILLISECONDS		(1 << 16)
#define LEAVE_PROMPT_MILLISECONDS			(1 << 12)

// the cervers that are asked to stop while they start, each one a little later than the one before
#define LEAVE_STARTING_ROUNDS				(1 << 5)
#define LEAVE_STARTING_MICROSECONDS			(1 << 7)
#define LEAVE_STARTING_DELAY_MILLISECONDS	(1 << 5)

// what a signal needs to reach its thread
#define LEAVE_SETTLE_MILLISECONDS			(1 << 7)
#define LEAVE_MICROSECONDS_PER_MILLISECOND	1000

#define LEAVE_REQUEST_SIZE					(1 << 9)
#define LEAVE_RESPONSE_SIZE					(1 << 12)
#define LEAVE_LISTEN_ATTEMPTS				(1 << 9)
#define LEAVE_LISTEN_INTERVAL				(1 << 12)
#define LEAVE_STATUS_OFFSET					9

#define LEAVE_MILLISECONDS_PER_SECOND		1000
#define LEAVE_NANOSECONDS_PER_MILLISECOND	1000000

// the poll () of the thread of cerver_start () does not end by itself in the time of a test
#define LEAVE_POLL_MILLISECONDS				(1 << 16)

#define LEAVE_READY_ROUTE					"/ready"
#define LEAVE_CLOSE_HEADER					"Connection: close"

typedef struct LeaveServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} LeaveServer;

static u16 leave_port = LEAVE_PORT_BASE;

// the cerver that the signal handler of the tests asks to stop
static Cerver *leave_signal_cerver = NULL;

// what the handler of an application does with a SIGTERM
static void leave_signal_handler (int signal_number) {

	(void) signal_number;

	(void) cerver_shutdown (leave_signal_cerver);

}

// the handler of an application that only knows about the signal later, like the ones of Python
static void leave_signal_ignorer (int signal_number) {

	(void) signal_number;

}

static unsigned int leave_held = 0;
static bool leave_gate = false;

// holds its thread until the gate opens
static void leave_hold (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) __atomic_add_fetch (&leave_held, 1, __ATOMIC_RELEASE);

	while (!__atomic_load_n (&leave_gate, __ATOMIC_ACQUIRE)) (void) usleep (LEAVE_LISTEN_INTERVAL);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "held");

}

static void leave_hello (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "leave");

}

#pragma region server

static void *leave_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((LeaveServer *) server_ptr)->cerver));

	return NULL;

}

static int leave_connect_try (const u16 port) {

	int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_gt (fd, -1);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	if (connect (fd, (struct sockaddr *) &address, sizeof (address))) {
		(void) close (fd);
		fd = -1;
	}

	else {
		// a response that never comes fails the read
		struct timeval timeout = { (time_t) (TEST_WAIT_SECONDS * test_time_scale ()), 0 };
		test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)), 0, NULL);
	}

	return fd;

}

static int leave_connect (const u16 port) {

	int fd = -1;
	for (unsigned int attempt = 0; (fd < 0) && (attempt < LEAVE_LISTEN_ATTEMPTS); attempt++) {
		fd = leave_connect_try (port);
		if (fd < 0) (void) usleep (LEAVE_LISTEN_INTERVAL);
	}

	test_check_int_gt (fd, -1);

	return fd;

}

static void leave_server_prepare (
	LeaveServer *server, const CerverHandlerType type, const u32 delay
) {

	server->port = leave_port++;
	server->cerver = cerver_create_web ("test-leave", server->port, LEAVE_CONNECTIONS);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, LEAVE_THREADS);
	cerver_set_drain_timeout (server->cerver, LEAVE_DRAIN_TIMEOUT * test_time_scale ());
	cerver_set_stop_delay (server->cerver, delay);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_keep_alive (http_cerver, true);
	http_cerver_set_ready_route (http_cerver, LEAVE_READY_ROUTE);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "hello", leave_hello);
	(void) http_group_get (root, "hold", leave_hold);

}

static void leave_server_start (
	LeaveServer *server, const CerverHandlerType type, const u32 delay
) {

	leave_server_prepare (server, type, delay);

	test_check_int_eq (pthread_create (&server->thread, NULL, leave_server_thread, server), 0, NULL);
	(void) close (leave_connect (server->port));

}

static u64 leave_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * LEAVE_MILLISECONDS_PER_SECOND)
		+ ((u64) now.tv_nsec / LEAVE_NANOSECONDS_PER_MILLISECOND);

}

// returns the milliseconds that cerver_start () took to return
static u64 leave_server_join (LeaveServer *server) {

	const u64 start = leave_now ();

	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);

	return leave_now () - start;

}

static void leave_server_delete (LeaveServer *server) {

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region client

// reads a response with a Content-Length, byte by byte: what follows it is of the next one
// returns its status, 0 without one
static unsigned int leave_read (const int fd, char *response, const size_t response_size) {

	(void) memset (response, 0, response_size);

	size_t size = 0;
	size_t expected = response_size - 1;

	while ((size < expected) && (recv (fd, response + size, sizeof (char), 0) > 0)) {
		size += 1;

		const char *length = ((expected == (response_size - 1)) && strstr (response, "\r\n\r\n")) ?
			strstr (response, "Content-Length: ") : NULL;
		if (length) expected = size + (size_t) atoi (length + strlen ("Content-Length: "));
	}

	return (size == expected) ? (unsigned int) atoi (response + LEAVE_STATUS_OFFSET) : 0;

}

// returns the status of the response, 0 without one; closes is whether it told that its connection is closed
static unsigned int leave_request (const int fd, const char *path, bool *closes) {

	char request[LEAVE_REQUEST_SIZE];
	const size_t length = (size_t) snprintf (
		request, sizeof (request), "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n", path
	);

	test_check_true (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length);

	char response[LEAVE_RESPONSE_SIZE];
	const unsigned int status = leave_read (fd, response, sizeof (response));

	*closes = strstr (response, LEAVE_CLOSE_HEADER) != NULL;

	return status;

}

// a request with the status of its response and whether it tells that its connection is closed, checked in the
// line of the test that makes it
#define leave_check_request(fd, path, status, closed)										\
	do {																					\
		bool leave_closes = false;															\
		test_check_unsigned_eq (leave_request (fd, path, &leave_closes), status, path);		\
		test_check (leave_closes == (closed), "the Connection header of the response");		\
	} while (0)

// the cerver closed the connection: nothing else can be read from it
static void leave_check_closed (const int fd) {

	char byte = 0;

	test_check_true (recv (fd, &byte, sizeof (byte), 0) == 0);

}

#pragma endregion

#pragma region tests

// a cerver that leaves answers that it is not ready, closes the connections that it had after their next response,
// and takes new ones
static void leave_test_delay (const CerverHandlerType type) {

	LeaveServer server;
	leave_server_start (&server, type, LEAVE_DELAY_LONG_MILLISECONDS);

	const int kept = leave_connect (server.port);
	leave_check_request (kept, "/hello", HTTP_STATUS_OK, false);
	leave_check_request (kept, LEAVE_READY_ROUTE, HTTP_STATUS_OK, false);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

	test_check_true (cerver_is_running (server.cerver));

	// the connection that it kept is closed after the response of its next request
	leave_check_request (kept, "/hello", HTTP_STATUS_OK, true);
	leave_check_closed (kept);
	(void) close (kept);

	// its port is open, and it tells that it is not ready
	const int ready = leave_connect_try (server.port);
	test_check_int_gt (ready, -1);
	leave_check_request (ready, LEAVE_READY_ROUTE, HTTP_STATUS_SERVICE_UNAVAILABLE, true);
	(void) close (ready);

	const int other = leave_connect_try (server.port);
	test_check_int_gt (other, -1);
	leave_check_request (other, "/hello", HTTP_STATUS_OK, true);
	leave_check_closed (other);
	(void) close (other);

	test_check_true (cerver_is_running (server.cerver));

	// the time of the delay has its own test: this one ends it
	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

	(void) leave_server_join (&server);

	test_check_false (cerver_is_running (server.cerver));

	leave_server_delete (&server);

}

// the stop comes its delay after the request, not before
static void leave_test_time (const CerverHandlerType type) {

	const u32 delay = (u32) test_milliseconds (LEAVE_DELAY_MILLISECONDS);

	LeaveServer server;
	leave_server_start (&server, type, delay);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

	const u64 waited = leave_server_join (&server);

	test_check_true (waited >= (u64) (delay - (delay >> 3)));
	test_check_true (waited < (u64) test_milliseconds (LEAVE_PROMPT_MILLISECONDS));

	leave_server_delete (&server);

}

// the handler of a signal runs in the thread of cerver_start (), some time after pthread_kill () returns: the ready
// route is asked until it tells that the cerver is leaving, in new connections, that the cerver must still take
static void leave_wait_leaving (const LeaveServer *server) {

	unsigned int status = HTTP_STATUS_OK;

	for (unsigned int attempt = 0; (status == HTTP_STATUS_OK) && (attempt < LEAVE_LISTEN_ATTEMPTS); attempt++) {
		const int fd = leave_connect_try (server->port);
		test_check_int_gt (fd, -1);

		bool closes = false;
		status = leave_request (fd, LEAVE_READY_ROUTE, &closes);
		(void) close (fd);

		if (status == HTTP_STATUS_OK) (void) usleep (LEAVE_LISTEN_INTERVAL);
	}

	test_check_unsigned_eq (status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);

}

static void leave_settle (void) {

	(void) usleep ((useconds_t) test_milliseconds (LEAVE_SETTLE_MILLISECONDS) * LEAVE_MICROSECONDS_PER_MILLISECOND);

}

// a signal whose handler does nothing is only seen when it interrupts a wait of the thread of cerver_start (): that
// thread can still be busy with the last connection, and an accept () that gets one with the signal returns it
static void leave_signal_send (const LeaveServer *server, const int signal_number) {

	leave_settle ();

	test_check_int_eq (pthread_kill (server->thread, signal_number), 0, NULL);

	leave_settle ();

}

// the request to stop comes from the handler of a real signal, that interrupts the thread of cerver_start (): the
// cerver still waits its delay, and it takes requests in it; without SA_RESTART the wait of that thread fails, and
// that is enough to ask for the stop when the handler does not
static void leave_test_signal (
	const CerverHandlerType type, void (*handler) (int), const int flags
) {

	const u32 delay = (u32) test_milliseconds (LEAVE_DELAY_MILLISECONDS);

	LeaveServer server;
	leave_server_start (&server, type, delay);

	leave_signal_cerver = server.cerver;

	struct sigaction action;
	struct sigaction previous;
	(void) memset (&action, 0, sizeof (action));
	action.sa_handler = handler;
	action.sa_flags = flags;
	test_check_int_eq (sigaction (SIGTERM, &action, &previous), 0, NULL);

	const u64 start = leave_now ();

	leave_signal_send (&server, SIGTERM);

	// its port is open after the signal, and it tells that it is leaving
	leave_wait_leaving (&server);

	test_check_true (cerver_is_running (server.cerver));

	(void) leave_server_join (&server);

	test_check_true ((leave_now () - start) >= (u64) (delay - (delay >> 3)));

	test_check_int_eq (sigaction (SIGTERM, &previous, NULL), 0, NULL);

	leave_server_delete (&server);

}

static void leave_signal_set (Cerver *cerver, struct sigaction *previous) {

	leave_signal_cerver = cerver;

	struct sigaction action;
	(void) memset (&action, 0, sizeof (action));
	action.sa_handler = leave_signal_handler;
	test_check_int_eq (sigaction (SIGTERM, &action, previous), 0, NULL);

}

// the threads model with more than one listener waits for them in a poll (), that a signal always interrupts
static void leave_test_signal_listeners (void) {

	LeaveServer server;
	leave_server_prepare (&server, CERVER_HANDLER_TYPE_THREADS, LEAVE_DELAY_LONG_MILLISECONDS);
	test_check_unsigned_eq (cerver_listener_add (server.cerver, NULL, leave_port++, NULL), 0, NULL);

	test_check_int_eq (pthread_create (&server.thread, NULL, leave_server_thread, &server), 0, NULL);
	(void) close (leave_connect (server.port));

	struct sigaction previous;
	leave_signal_set (server.cerver, &previous);

	test_check_int_eq (pthread_kill (server.thread, SIGTERM), 0, NULL);

	leave_wait_leaving (&server);
	leave_settle ();

	test_check_true (cerver_is_running (server.cerver));

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);
	(void) leave_server_join (&server);

	test_check_int_eq (sigaction (SIGTERM, &previous, NULL), 0, NULL);

	leave_server_delete (&server);

}

static void leave_app_handler (void *packet_ptr) {

	(void) packet_ptr;

}

// a cerver that is not a web one waits in a poll () of all of its connections
static void leave_test_signal_poll (void) {

	LeaveServer server;
	server.port = leave_port++;
	server.cerver = cerver_create (
		CERVER_TYPE_CUSTOM, "test-leave", server.port, PROTOCOL_TCP, false, LEAVE_CONNECTIONS
	);
	test_check_ptr (server.cerver);

	cerver_set_handler_type (server.cerver, CERVER_HANDLER_TYPE_POLL);
	cerver_set_poll_time_out (server.cerver, LEAVE_POLL_MILLISECONDS);
	cerver_set_reusable_address_flags (server.cerver, true);
	cerver_set_stop_delay (server.cerver, LEAVE_DELAY_LONG_MILLISECONDS);

	Handler *app_handler = handler_create (leave_app_handler);
	handler_set_direct_handle (app_handler, true);
	cerver_set_app_handlers (server.cerver, app_handler, NULL);

	test_check_int_eq (pthread_create (&server.thread, NULL, leave_server_thread, &server), 0, NULL);
	(void) close (leave_connect (server.port));

	struct sigaction previous;
	leave_signal_set (server.cerver, &previous);

	test_check_int_eq (pthread_kill (server.thread, SIGTERM), 0, NULL);

	leave_settle ();

	// it still runs, and it takes connections
	test_check_true (cerver_is_running (server.cerver));
	(void) close (leave_connect (server.port));

	test_check_int_eq (pthread_kill (server.thread, SIGTERM), 0, NULL);

	test_check_true (leave_server_join (&server) < (u64) test_milliseconds (LEAVE_PROMPT_MILLISECONDS));

	test_check_int_eq (sigaction (SIGTERM, &previous, NULL), 0, NULL);

	leave_server_delete (&server);

}

// the signal comes while the thread of cerver_start () waits for a place in its thpool to accept another connection
static void leave_test_signal_space (void) {

	__atomic_store_n (&leave_held, 0, __ATOMIC_RELEASE);
	__atomic_store_n (&leave_gate, false, __ATOMIC_RELEASE);

	LeaveServer server;
	leave_server_prepare (&server, CERVER_HANDLER_TYPE_THREADS, LEAVE_DELAY_LONG_MILLISECONDS);
	cerver_set_thpool_n_threads (server.cerver, 1);
	cerver_set_thpool_queue_size (server.cerver, 1);
	cerver_set_overload_policy (server.cerver, CERVER_OVERLOAD_POLICY_WAIT);

	test_check_int_eq (pthread_create (&server.thread, NULL, leave_server_thread, &server), 0, NULL);
	(void) close (leave_connect (server.port));

	const char request[] = "GET /hold HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";

	const int held = leave_connect (server.port);
	test_check_true (send (held, request, sizeof (request) - 1, MSG_NOSIGNAL) == (ssize_t) (sizeof (request) - 1));
	test_check_unsigned_eq (test_wait_counter (&leave_held, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL);

	// it takes the only place of the queue
	const int queued = leave_connect (server.port);
	leave_settle ();

	struct sigaction previous;
	leave_signal_set (server.cerver, &previous);

	test_check_int_eq (pthread_kill (server.thread, SIGTERM), 0, NULL);
	leave_settle ();

	test_check_true (cerver_is_running (server.cerver));

	__atomic_store_n (&leave_gate, true, __ATOMIC_RELEASE);

	char response[LEAVE_RESPONSE_SIZE];
	test_check_unsigned_eq (leave_read (held, response, sizeof (response)), HTTP_STATUS_OK, NULL);
	(void) close (held);

	leave_check_request (queued, "/hello", HTTP_STATUS_OK, true);
	(void) close (queued);

	leave_wait_leaving (&server);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);
	(void) leave_server_join (&server);

	test_check_int_eq (sigaction (SIGTERM, &previous, NULL), 0, NULL);

	leave_server_delete (&server);

}

// a second signal ends the wait
static void leave_test_signal_twice (
	const CerverHandlerType type, void (*handler) (int)
) {

	LeaveServer server;
	leave_server_start (&server, type, LEAVE_DELAY_LONG_MILLISECONDS);

	leave_signal_cerver = server.cerver;

	struct sigaction action;
	struct sigaction previous;
	(void) memset (&action, 0, sizeof (action));
	action.sa_handler = handler;
	test_check_int_eq (sigaction (SIGTERM, &action, &previous), 0, NULL);

	leave_signal_send (&server, SIGTERM);

	leave_wait_leaving (&server);

	leave_signal_send (&server, SIGTERM);

	test_check_true (leave_server_join (&server) < (u64) test_milliseconds (LEAVE_PROMPT_MILLISECONDS));

	test_check_int_eq (sigaction (SIGTERM, &previous, NULL), 0, NULL);

	leave_server_delete (&server);

}

static void leave_check_ready (const LeaveServer *server) {

	const int fd = leave_connect (server->port);
	leave_check_request (fd, LEAVE_READY_ROUTE, HTTP_STATUS_OK, false);
	(void) close (fd);

}

// only a signal with a handler that runs in the thread of cerver_start () asks for a stop, whatever its number is
static void leave_test_signal_other (const CerverHandlerType type, const u32 delay) {

	LeaveServer server;
	leave_server_start (&server, type, delay);

	struct sigaction action;
	struct sigaction previous;
	(void) memset (&action, 0, sizeof (action));
	action.sa_handler = SIG_IGN;
	test_check_int_eq (sigaction (SIGUSR1, &action, &previous), 0, NULL);

	// without a handler they do not interrupt it: the default action of SIGCHLD is to ignore it
	leave_signal_send (&server, SIGCHLD);
	leave_signal_send (&server, SIGUSR1);
	leave_settle ();
	leave_check_ready (&server);

	// a handler that runs in another thread does not interrupt it either
	action.sa_handler = leave_signal_ignorer;
	test_check_int_eq (sigaction (SIGUSR1, &action, NULL), 0, NULL);
	test_check_int_eq (pthread_kill (pthread_self (), SIGUSR1), 0, NULL);
	leave_settle ();
	leave_check_ready (&server);

	leave_signal_send (&server, SIGUSR1);

	if (delay) {
		leave_wait_leaving (&server);
		leave_signal_send (&server, SIGUSR1);
	}

	test_check_true (leave_server_join (&server) < (u64) test_milliseconds (LEAVE_PROMPT_MILLISECONDS));

	test_check_int_eq (sigaction (SIGUSR1, &previous, NULL), 0, NULL);

	leave_server_delete (&server);

}

// a second request to stop ends the wait
static void leave_test_twice (const CerverHandlerType type) {

	LeaveServer server;
	leave_server_start (&server, type, LEAVE_DELAY_LONG_MILLISECONDS);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

	test_check_true (cerver_is_running (server.cerver));

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

	test_check_true (leave_server_join (&server) < (u64) test_milliseconds (LEAVE_PROMPT_MILLISECONDS));

	leave_server_delete (&server);

}

// without a delay the cerver stops with the first request, and it has no thread to wait one
static void leave_test_none (const CerverHandlerType type) {

	LeaveServer server;
	leave_server_start (&server, type, 0);

	test_check_true (server.cerver->stop_delay_thread_id == 0);

	const int kept = leave_connect (server.port);
	leave_check_request (kept, "/hello", HTTP_STATUS_OK, false);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

	test_check_true (leave_server_join (&server) < (u64) test_milliseconds (LEAVE_PROMPT_MILLISECONDS));

	(void) close (kept);

	leave_server_delete (&server);

}

// a stop that is requested before the start cancels it, with a delay too
static void leave_test_before (const CerverHandlerType type) {

	LeaveServer server;
	leave_server_prepare (&server, type, LEAVE_DELAY_LONG_MILLISECONDS);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

	const u64 start = leave_now ();

	test_check_unsigned_eq (cerver_start (server.cerver), 0, NULL);

	test_check_true ((leave_now () - start) < (u64) test_milliseconds (LEAVE_PROMPT_MILLISECONDS));

	leave_server_delete (&server);

}

// the request to stop comes while the cerver starts, like a container that is stopped when it has just been
// created: at any moment of the start the cerver stops, at once or after its delay, and it can be deleted
static void leave_test_starting (const CerverHandlerType type) {

	const u32 delay = (u32) test_milliseconds (LEAVE_STARTING_DELAY_MILLISECONDS);

	for (unsigned int round = 0; round < LEAVE_STARTING_ROUNDS; round++) {
		LeaveServer server;
		leave_server_prepare (&server, type, delay);

		test_check_int_eq (pthread_create (&server.thread, NULL, leave_server_thread, &server), 0, NULL);

		(void) usleep ((useconds_t) (round * LEAVE_STARTING_MICROSECONDS));

		test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

		test_check_true (leave_server_join (&server) < (u64) test_milliseconds (LEAVE_PROMPT_MILLISECONDS));

		test_check_false (cerver_is_running (server.cerver));

		leave_server_delete (&server);
	}

}

static void leave_tests_model (const CerverHandlerType type) {

	leave_test_delay (type);
	leave_test_time (type);
	leave_test_twice (type);
	leave_test_signal (type, leave_signal_handler, 0);
	leave_test_signal (type, leave_signal_handler, SA_RESTART);
	leave_test_signal (type, leave_signal_ignorer, 0);
	leave_test_signal_twice (type, leave_signal_handler);
	leave_test_signal_twice (type, leave_signal_ignorer);
	leave_test_signal_other (type, 0);
	leave_test_signal_other (type, LEAVE_DELAY_LONG_MILLISECONDS);
	leave_test_none (type);
	leave_test_before (type);
	leave_test_starting (type);

}

void http_tests_leave (void) {

	(void) printf ("Testing HTTP stop delay...\n");

	leave_tests_model (CERVER_HANDLER_TYPE_THREADS);
	leave_tests_model (CERVER_HANDLER_TYPE_EVENTS);

	leave_test_signal_listeners ();
	leave_test_signal_poll ();
	leave_test_signal_space ();

	(void) printf ("Done!\n");

}

#pragma endregion
