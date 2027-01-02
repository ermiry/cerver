#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>

#include <cerver/events/events.h>

#include "cerver/events/backend.h"
#include "cerver/events/internal.h"

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/routes/tree.h>

#include "../handler.h"
#include "../test.h"
#include "events.h"
#include "faults.h"

// the system calls of io_uring that fail: cerver makes them with syscall (), that this binary defines
// (faults.c). A cerver that did not ask for a backend uses epoll when io_uring can not be set up, whatever
// the reason, and one that asked for io_uring does not start

// a wait that must not find anything returns after these milliseconds
#define EVENTS_FAULTS_SHORT_WAIT			32

// the waits that a test gives an operation to complete
#define EVENTS_FAULTS_ROUNDS				256

// the calls to io_uring_register () of a backend that is created: the operations of the kernel, and its buffers
#define EVENTS_FAULTS_REGISTERS				2

// a cerver that never starts, with the listener of its port and another one
#define EVENTS_FAULTS_CERVER_NAME			"faults-events"
#define EVENTS_FAULTS_CERVER_PORT			7018
#define EVENTS_FAULTS_LISTENER_PORT			7019
#define EVENTS_FAULTS_LISTENERS				2

// more precise clocks than the places that a heap has at first
#define EVENTS_FAULTS_CLOCKS				64

// what a mailbox allocates: itself and its places
#define EVENTS_FAULTS_MAILBOX_ALLOCATIONS	2
#define EVENTS_FAULTS_MAILBOX_CAPACITY		8

// a cerver that asks for any port, with more than one event loop
#define EVENTS_FAULTS_ANY_PORT				0
#define EVENTS_FAULTS_LOOPS					2

#define EVENTS_FAULTS_FD_DIRECTORY			"/proc/self/fd"

// the seconds that a start that must fail is given to return
#define EVENTS_FAULTS_START_SECONDS			4

// the cerver of a deferred response that expires: its request timeout, in seconds, and the milliseconds that its
// handler runs, more than that
#define EVENTS_FAULTS_DEFERRED_PORT			7020
#define EVENTS_FAULTS_DEFERRED_TIMEOUT		1
#define EVENTS_FAULTS_DEFERRED_LATE			1100
// what a thread is held after it told the loop that its request waits, and before the request does
#define EVENTS_FAULTS_DEFERRED_HELD			200
// the bytes of the write () that wakes up a loop
#define EVENTS_FAULTS_WAKE_SIZE				8
// the seconds that the client waits for its response
#define EVENTS_FAULTS_DEFERRED_SECONDS		4
#define EVENTS_FAULTS_DEFERRED_RETRIES		1024
#define EVENTS_FAULTS_DEFERRED_PAUSE		4

// a cerver that is started in a thread of its own, and what its start returned
typedef struct EventsFaultsStart {

	Cerver *cerver;
	unsigned int result;

} EventsFaultsStart;

static const char events_faults_message[] = { "hello" };

// why io_uring is not available: a process that is not allowed to use it (the seccomp profile of a
// container), a kernel without it, and a kernel without memory for its queues
static const int events_faults_setup_errors[] = { EPERM, ENOSYS, ENOMEM };

typedef struct EventsFaultsTest {

	unsigned int receives;
	int result;

} EventsFaultsTest;

static void events_faults_handler (const EventCompletion *completion, void *test_ptr) {

	EventsFaultsTest *test = (EventsFaultsTest *) test_ptr;

	if (completion->operation == EVENT_OPERATION_RECEIVE) {
		test->receives += 1;
		test->result = completion->result;
	}

}

// whether this process can use io_uring at all: without it the backend of epoll is the only one
static bool events_faults_ring_available (void) {

	EventBackend *backend = event_backend_uring_create (NULL);

	const bool available = backend != NULL;

	event_backend_delete (backend);

	return available;

}

// io_uring can not be set up: the backend that a cerver takes by default is the one of epoll, and it tells why
static void test_faults_events_setup (void) {

	for (size_t i = 0; i < (sizeof (events_faults_setup_errors) / sizeof (events_faults_setup_errors[0])); i++) {
		const int error = events_faults_setup_errors[i];
		const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_SYSCALL);

		faults_arm_syscall (__NR_io_uring_setup, error, 0);

		int unavailable = 0;
		EventBackend *backend = event_backend_create (CERVER_EVENTS_BACKEND_AUTO, NULL, &unavailable);

		test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_SYSCALL), triggered + 1, NULL);

		test_check_ptr (backend);
		test_check_int_eq ((int) backend->type, (int) CERVER_EVENTS_BACKEND_EPOLL, NULL);
		test_check_int_eq (unavailable, error, NULL);

		event_backend_delete (backend);
	}

}

// a cerver that asked for io_uring gets no backend where it can not be set up, and the reason
static void test_faults_events_setup_asked (void) {

	for (size_t i = 0; i < (sizeof (events_faults_setup_errors) / sizeof (events_faults_setup_errors[0])); i++) {
		const int error = events_faults_setup_errors[i];

		faults_arm_syscall (__NR_io_uring_setup, error, 0);

		int unavailable = 0;
		errno = 0;
		EventBackend *backend = event_backend_create (CERVER_EVENTS_BACKEND_URING, NULL, &unavailable);

		test_check_null_ptr (backend);
		test_check_int_eq (errno, error, NULL);
		test_check_int_eq (unavailable, 0, NULL);
	}

}

// a backend of epoll makes no system call of io_uring: an arm that nobody takes is left as it was
static void test_faults_events_epoll (void) {

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_SYSCALL);

	faults_arm_syscall (__NR_io_uring_setup, EPERM, 0);

	int unavailable = 0;
	EventBackend *backend = event_backend_create (CERVER_EVENTS_BACKEND_EPOLL, NULL, &unavailable);

	test_check_ptr (backend);
	test_check_int_eq ((int) backend->type, (int) CERVER_EVENTS_BACKEND_EPOLL, NULL);
	test_check_int_eq (unavailable, 0, NULL);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_SYSCALL), triggered, NULL);

	faults_disarm (FAULTS_FUNCTION_SYSCALL);

	event_backend_delete (backend);

}

// the kernel sets the ring up but one of its registrations fails (the operations that it supports, the
// buffers of the reads): the ring is released and the backend is the one of epoll
static void test_faults_events_register (void) {

	for (unsigned int passed = 0; passed < EVENTS_FAULTS_REGISTERS; passed++) {
		const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_SYSCALL);

		faults_arm_syscall (__NR_io_uring_register, EINVAL, passed);

		int unavailable = 0;
		EventBackend *backend = event_backend_create (CERVER_EVENTS_BACKEND_AUTO, NULL, &unavailable);

		test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_SYSCALL), triggered + 1, NULL);

		test_check_ptr (backend);
		test_check_int_eq ((int) backend->type, (int) CERVER_EVENTS_BACKEND_EPOLL, NULL);
		test_check_int_eq (unavailable, EINVAL, NULL);

		event_backend_delete (backend);
	}

}

// a signal interrupts the wait of the ring: nothing is lost, the read completes in the next wait
static void test_faults_events_enter_interrupted (void) {

	EventsFaultsTest test = { 0, 0 };
	EventHandle handle;
	int fds[2];

	EventBackend *backend = event_backend_uring_create (NULL);
	test_check_ptr (backend);

	// the backend is of this thread from its first wait
	test_check_int_eq (event_backend_wait (backend, 0, events_faults_handler, &test), 0, NULL);

	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	event_handle_init (&handle, EVENT_HANDLE_TYPE_CONNECTION, fds[0], &test);
	test_check_unsigned_eq (event_backend_receive (backend, &handle), 0, NULL);

	test_check_long_int_eq (
		(long) write (fds[1], events_faults_message, sizeof (events_faults_message)),
		(long) sizeof (events_faults_message), NULL
	);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_SYSCALL);

	faults_arm_syscall (__NR_io_uring_enter, EINTR, 0);

	// the wait that was interrupted is not an error, and it gave nothing
	test_check_int_eq (event_backend_wait (backend, EVENTS_FAULTS_SHORT_WAIT, events_faults_handler, &test), 0, NULL);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_SYSCALL), triggered + 1, NULL);
	test_check_unsigned_eq (test.receives, 0, NULL);
	test_check_true ((handle.operations & EVENT_OPERATION_RECEIVE) != 0);

	for (unsigned int round = 0; (round < EVENTS_FAULTS_ROUNDS) && !test.receives; round++) {
		test_check_int_gt (event_backend_wait (backend, EVENTS_FAULTS_SHORT_WAIT, events_faults_handler, &test), -1);
	}

	test_check_unsigned_eq (test.receives, 1, NULL);
	test_check_int_eq (test.result, (int) sizeof (events_faults_message), NULL);

	(void) close (fds[0]);
	(void) close (fds[1]);

	event_backend_delete (backend);

}

// the kernel fails the wait of the ring with an error that is not a signal nor a timeout: the wait tells
static void test_faults_events_enter_failed (void) {

	EventsFaultsTest test = { 0, 0 };

	EventBackend *backend = event_backend_uring_create (NULL);
	test_check_ptr (backend);

	test_check_int_eq (event_backend_wait (backend, 0, events_faults_handler, &test), 0, NULL);

	faults_arm_syscall (__NR_io_uring_enter, EBADF, 0);

	test_check_int_eq (event_backend_wait (backend, 0, events_faults_handler, &test), -1, NULL);

	// the next one works
	test_check_int_eq (event_backend_wait (backend, 0, events_faults_handler, &test), 0, NULL);

	event_backend_delete (backend);

}

// a loop of a cerver with two listeners that has no memory for the places where it accepts is not created,
// and nothing of what it had is left: it would accept in places that it does not have
static void test_faults_events_listens (void) {

	Cerver *cerver = cerver_create_web (
		EVENTS_FAULTS_CERVER_NAME, EVENTS_FAULTS_CERVER_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	u32 listener = CERVER_LISTENER_MAIN;
	test_check_unsigned_eq (cerver_listener_add (cerver, NULL, EVENTS_FAULTS_LISTENER_PORT, &listener), 0, NULL);
	test_check_unsigned_eq (cerver_get_n_listeners (cerver), EVENTS_FAULTS_LISTENERS, NULL);

	EventDispatcher dispatcher;
	event_dispatcher_inline (&dispatcher);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);

	faults_watch_start (FAULTS_ANY_SIZE);
	faults_arm (FAULTS_FUNCTION_CALLOC, true, EVENTS_FAULTS_LISTENERS * sizeof (EventLoopListen));

	EventLoop *loop = event_loop_create (cerver, &dispatcher);

	faults_disarm (FAULTS_FUNCTION_CALLOC);
	faults_watch_stop ();

	test_check_null_ptr (loop);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, NULL);
	test_check_unsigned_eq (faults_watch_alive (), 0, "a loop that was not created left memory");

	// with memory the same cerver has its loop, with a place for each listener
	loop = event_loop_create (cerver, &dispatcher);
	test_check_ptr (loop);
	test_check_unsigned_eq (loop->listens_size, EVENTS_FAULTS_LISTENERS, NULL);

	event_loop_delete (loop);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// the descriptors that the process has open; the directory has its own while it is read, the same each time
static size_t events_faults_open_fds (void) {

	size_t count = 0;

	DIR *directory = opendir (EVENTS_FAULTS_FD_DIRECTORY);
	if (directory) {
		const struct dirent *entry = readdir (directory);
		while (entry) {
			if (entry->d_name[0] != '.') count += 1;

			entry = readdir (directory);
		}

		(void) closedir (directory);
	}

	return count;

}

static void *events_faults_start_thread (void *start_ptr) {

	EventsFaultsStart *start = (EventsFaultsStart *) start_ptr;

	start->result = cerver_start (start->cerver);

	return NULL;

}

// a cerver with more than one event loop that asked for any port, and the port that the kernel gave to its
// socket can not be read: each of its other loops would listen in a port of its own, so the cerver does not
// start, and its socket, that was already bound, is closed: the process has the descriptors that it had.
// It starts in its own thread, like every cerver: the rings of a start that failed leave work for their thread
static void test_faults_events_any_port (void) {

	const size_t fds = events_faults_open_fds ();

	Cerver *cerver = cerver_create_web (
		EVENTS_FAULTS_CERVER_NAME, EVENTS_FAULTS_ANY_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_io_threads (cerver, EVENTS_FAULTS_LOOPS);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_SOCKET_NAME);

	faults_arm (FAULTS_FUNCTION_SOCKET_NAME, false, FAULTS_ANY_SIZE);

	EventsFaultsStart start = { cerver, 0 };
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, events_faults_start_thread, &start), 0, NULL);

	// a start that fails returns at once: a cerver that started instead is stopped, to say it
	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (EVENTS_FAULTS_START_SECONDS * test_time_scale ());

	const int joined = pthread_timedjoin_np (thread, NULL, &deadline);
	if (joined) {
		(void) cerver_shutdown (cerver);
		(void) pthread_join (thread, NULL);
	}

	test_check_int_eq (joined, 0, "the cerver started without the port of its loops");

	faults_disarm (FAULTS_FUNCTION_SOCKET_NAME);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_SOCKET_NAME), triggered + 1, NULL);
	test_check_unsigned_eq (start.result, 1, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	test_check_unsigned_eq (events_faults_open_fds (), fds, NULL);

}

static CerverHttpContext *events_faults_deferred_context = NULL;

// the time of its request ended when it defers its response, and its thread is held right after it told the loop
static void events_faults_deferred_handler (CerverHttpContext *context) {

	(void) poll (NULL, 0, EVENTS_FAULTS_DEFERRED_LATE);

	if (!cerver_http_context_defer (context)) {
		__atomic_store_n (&events_faults_deferred_context, context, __ATOMIC_SEQ_CST);

		faults_pause_write (EVENTS_FAULTS_WAKE_SIZE, EVENTS_FAULTS_DEFERRED_HELD);
	}

}

static int events_faults_connect (const u16 port) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	int fd = -1;
	for (unsigned int idx = 0; (fd < 0) && (idx < EVENTS_FAULTS_DEFERRED_RETRIES); idx++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check (fd >= 0, "socket () failed");

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;

			(void) poll (NULL, 0, EVENTS_FAULTS_DEFERRED_PAUSE);
		}
	}

	test_check (fd >= 0, "the cerver did not listen");

	return fd;

}

// a deferred response expires while the thread of its handler has not left its request yet: the loop looks at it
// again, so its client is answered and it does not wait forever
static void test_faults_events_deferred_expired (void) {

	Cerver *cerver = cerver_create_web (
		EVENTS_FAULTS_CERVER_NAME, EVENTS_FAULTS_DEFERRED_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	cerver_http_set_request_timeout (http_cerver, EVENTS_FAULTS_DEFERRED_TIMEOUT);
	test_check_unsigned_eq (cerver_http_set_handlers_pool (http_cerver, HTTP_POOL_DEFAULT_NAME), 0, NULL);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "/");
	test_check_ptr (cerver_http_group_get (group, "deferred", events_faults_deferred_handler));

	EventsFaultsStart start = { cerver, 0 };
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, events_faults_start_thread, &start), 0, NULL);

	const int fd = events_faults_connect (EVENTS_FAULTS_DEFERRED_PORT);

	static const char request[] = { "GET /deferred HTTP/1.1\r\nHost: localhost\r\n\r\n" };
	test_check (send (fd, request, sizeof (request) - 1, MSG_NOSIGNAL) == (ssize_t) (sizeof (request) - 1), NULL);

	struct pollfd client = { fd, POLLIN, 0 };
	const int ready = poll (&client, 1, (int) (EVENTS_FAULTS_DEFERRED_SECONDS * 1000 * test_time_scale ()));

	char response[sizeof ("HTTP/1.1 503")] = { 0 };
	if (ready > 0) (void) recv (fd, response, sizeof (response) - 1, 0);

	test_check_int_eq (ready, 1, "a deferred response that expired was not answered");
	test_check_str_eq (response, "HTTP/1.1 503", NULL);

	(void) close (fd);

	// who completes it is late
	CerverHttpContext *context = __atomic_load_n (&events_faults_deferred_context, __ATOMIC_SEQ_CST);
	test_check_ptr (context);
	test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	(void) pthread_join (thread, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static void events_faults_precise_expired (EventPrecise *precise, const u64 now) {

	(void) now;

	*((unsigned int *) precise->owner) += 1;

}

// a precise clock that has no memory for its place in the heap of its loop is not armed, and the ones that were
// armed are as they were: with its first clock, and when the heap grows
static void test_faults_events_precise (void) {

	EventPrecise clocks[EVENTS_FAULTS_CLOCKS];
	unsigned int expired = 0;

	EventLoop *loop = event_loop_create_alone (CERVER_EVENTS_BACKEND_EPOLL);
	test_check_ptr (loop);

	(void) memset (clocks, 0, sizeof (clocks));
	for (unsigned int idx = 0; idx < EVENTS_FAULTS_CLOCKS; idx++) {
		clocks[idx].owner = &expired;
		clocks[idx].expired = events_faults_precise_expired;
	}

	const u64 deadline = event_clock_nanoseconds ();

	unsigned int triggered = faults_triggered (FAULTS_FUNCTION_REALLOC);

	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_ANY_SIZE);

	test_check_unsigned_eq (event_loop_precise_set (loop, &clocks[0], deadline), 1, NULL);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_REALLOC), triggered + 1, NULL);
	test_check_unsigned_eq (clocks[0].position, 0, NULL);
	test_check_unsigned_eq (event_loop_precise_armed (loop), 0, NULL);

	// with memory the same clock is armed; the heap grows until it has no memory again
	unsigned int armed = 0;
	bool refused = false;
	while ((armed < EVENTS_FAULTS_CLOCKS) && !refused) {
		triggered = faults_triggered (FAULTS_FUNCTION_REALLOC);

		// only the clock that grows the heap asks for memory: the others leave it armed, and it is used later
		faults_disarm (FAULTS_FUNCTION_REALLOC);
		if (armed) faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_ANY_SIZE);

		if (event_loop_precise_set (loop, &clocks[armed], deadline + armed)) {
			test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_REALLOC), triggered + 1, NULL);
			test_check_unsigned_eq (clocks[armed].position, 0, NULL);

			refused = true;
		}

		else {
			armed += 1;
		}
	}

	faults_disarm (FAULTS_FUNCTION_REALLOC);

	test_check_true (refused);
	test_check_true (armed > 1);
	test_check_unsigned_eq (event_loop_precise_armed (loop), armed, NULL);

	// the one that was refused is armed with memory, and every one of them expires
	test_check_unsigned_eq (event_loop_precise_set (loop, &clocks[armed], deadline + armed), 0, NULL);

	test_check_int_gt (event_loop_step (loop, EVENTS_FAULTS_SHORT_WAIT), -1);

	test_check_unsigned_eq (expired, armed + 1, NULL);
	test_check_unsigned_eq (event_loop_precise_armed (loop), 0, NULL);

	event_loop_delete (loop);

}

static void events_faults_mailbox_received (void *owner, void *data, const u64 value) {

	(void) data;
	(void) value;

	*((unsigned int *) owner) += 1;

}

// a mailbox that has no memory, for itself or for its places, is not created: nothing of it is left and its loop
// does not count it
static void test_faults_events_mailbox (void) {

	unsigned int received = 0;

	EventLoop *loop = event_loop_create_alone (CERVER_EVENTS_BACKEND_EPOLL);
	test_check_ptr (loop);

	for (unsigned int passed = 0; passed < EVENTS_FAULTS_MAILBOX_ALLOCATIONS; passed++) {
		const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);

		faults_watch_start (FAULTS_ANY_SIZE);
		faults_arm_after (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE, passed);

		EventMailbox *mailbox = event_mailbox_create (
			loop, EVENTS_FAULTS_MAILBOX_CAPACITY, events_faults_mailbox_received, NULL, &received
		);

		faults_disarm (FAULTS_FUNCTION_CALLOC);
		faults_watch_stop ();

		test_check_null_ptr (mailbox);
		test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, NULL);
		test_check_unsigned_eq (faults_watch_alive (), 0, "a mailbox that was not created left memory");
		test_check_unsigned_eq (event_loop_sources (loop), 0, NULL);
	}

	// with memory the same loop has its mailbox, that receives
	EventMailbox *mailbox = event_mailbox_create (
		loop, EVENTS_FAULTS_MAILBOX_CAPACITY, events_faults_mailbox_received, NULL, &received
	);

	test_check_ptr (mailbox);
	test_check_unsigned_eq (event_mailbox_send (mailbox, NULL, 0), EVENT_MAILBOX_RESULT_NONE, NULL);

	test_check_int_gt (event_loop_step (loop, 0), -1);
	test_check_unsigned_eq (received, 1, NULL);

	event_loop_finish (loop);
	event_loop_run (loop);

	test_check_unsigned_eq (event_mailbox_delete (mailbox), 0, NULL);

	event_loop_delete (loop);

}

void faults_tests_events (void) {

	(void) printf ("\nTesting EVENTS faults...\n");

	test_run (test_faults_events_precise);
	test_run (test_faults_events_mailbox);

	test_run (test_faults_events_listens);
	test_run (test_faults_events_any_port);
	test_run (test_faults_events_deferred_expired);

	test_run (test_faults_events_setup);
	test_run (test_faults_events_setup_asked);
	test_run (test_faults_events_epoll);

	// the ones that need a ring that works
	if (events_faults_ring_available ()) {
		test_run (test_faults_events_register);
		test_run (test_faults_events_enter_interrupted);
		test_run (test_faults_events_enter_failed);
	}

	else {
		(void) printf ("\tio_uring is not available, the faults of a ring that works are skipped\n");
	}

	(void) printf ("Done!\n");

}
