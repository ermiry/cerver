#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/events/events.h>
#include <cerver/handler/events.h>

#include "cerver/events/internal.h"

#include "../handler.h"
#include "../test.h"
#include "events.h"

#define GROUP_TEST_NAME					"group-cerver"
#define GROUP_TEST_PORT					7495

// the loops of the cervers of these tests, and the most that one of them can have
#define GROUP_TEST_LOOPS				2
#define GROUP_TEST_LOOPS_MAX			8

#define GROUP_TEST_CLIENTS				4

// the seconds that a test waits for what the loops do, and for cerver_start () to return
#define GROUP_TEST_WAIT					8
#define GROUP_TEST_JOIN_SECONDS			16

// the cerver that is never released has its own port
#define GROUP_TEST_STUCK_PORT			7496

// and the one that has no event loops
#define GROUP_TEST_THREADS_PORT			7498

// the seconds that a cerver with nothing to wait for takes at most to end
#define GROUP_TEST_PROMPT				2

// the timeout of the drain of a cerver whose source never leaves, and the most that its teardown takes: its
// timeout, its grace and some room
#define GROUP_TEST_DRAIN_TIMEOUT		1
#define GROUP_TEST_DRAIN_MOST			(GROUP_TEST_DRAIN_TIMEOUT + CERVER_DRAIN_GRACE_TIMEOUT + 3)

// the deadline of a clock that never expires in a test, and how long a source takes to leave a loop that ends
#define GROUP_TEST_FAR					(3600ULL * 1000000000ULL)
#define GROUP_TEST_LEAVE				(50ULL * 1000000ULL)

static const char *group_test_loopback = { "127.0.0.1" };

// a source of a loop of a cerver: it attaches itself when it is given and leaves when its loop ends
typedef struct GroupSource {

	EventSource source;

	EventLoop *loop;

	bool given_in_loop;

	// a clock that is far, and the one that makes the source leave some time after its loop ends
	EventPrecise far;
	EventPrecise leave;
	bool clear_far;

} GroupSource;

typedef struct GroupTest {

	Cerver *cerver;

	pthread_t thread;
	unsigned int start_result;

	GroupSource sources[GROUP_TEST_LOOPS_MAX];

} GroupTest;

static unsigned int group_test_given = 0;
static unsigned int group_test_stopped = 0;

// of the sources that take their time to leave: the clocks that they armed, the far ones that expired and the
// ones that left at their time or after it
static unsigned int group_test_armed = 0;
static unsigned int group_test_far_expired = 0;
static unsigned int group_test_left_on_time = 0;

static unsigned int group_test_accepted = 0;
static unsigned int group_test_accepted_in_loop = 0;

static void group_source_given (EventSource *source) {

	GroupSource *group_source = (GroupSource *) source;

	group_source->given_in_loop = event_loop_is_current (group_source->loop);

	event_loop_source_attach (source);

	test_counter_add (&group_test_given);

}

static void group_source_stopped (EventSource *source) {

	event_loop_source_remove (source);

	test_counter_add (&group_test_stopped);

}

static const EventSourceMethods group_source_methods = {
	.completed = NULL,
	.expired = NULL,
	.given = group_source_given,
	.stopped = group_source_stopped
};

static void group_source_far_expired (EventPrecise *precise, const u64 now) {

	(void) precise;
	(void) now;

	test_counter_add (&group_test_far_expired);

}

// the source leaves: one of them clears its other clock first, the other one leaves it armed
static void group_source_leave_expired (EventPrecise *precise, const u64 now) {

	GroupSource *group_source = (GroupSource *) precise->owner;

	if (now >= precise->deadline) test_counter_add (&group_test_left_on_time);

	if (group_source->clear_far) event_loop_precise_clear (group_source->loop, &group_source->far);

	event_loop_source_remove (&group_source->source);

	test_counter_add (&group_test_stopped);

}

static void group_source_slow_given (EventSource *source) {

	GroupSource *group_source = (GroupSource *) source;

	group_source->far.owner = group_source;
	group_source->far.expired = group_source_far_expired;

	group_source->leave.owner = group_source;
	group_source->leave.expired = group_source_leave_expired;

	if (!event_loop_precise_set (
		group_source->loop, &group_source->far, event_clock_nanoseconds () + GROUP_TEST_FAR
	)) {
		test_counter_add (&group_test_armed);
	}

	group_source_given (source);

}

// its loop ends, and the source still needs it for a while: a loop that ends keeps its clocks while it has sources
static void group_source_slow_stopped (EventSource *source) {

	GroupSource *group_source = (GroupSource *) source;

	if (!event_loop_precise_set (
		group_source->loop, &group_source->leave, event_clock_nanoseconds () + GROUP_TEST_LEAVE
	)) {
		test_counter_add (&group_test_armed);
	}

}

static const EventSourceMethods group_source_slow_methods = {
	.completed = NULL,
	.expired = NULL,
	.given = group_source_slow_given,
	.stopped = group_source_slow_stopped
};

static void *group_test_thread (void *test_ptr) {

	GroupTest *test = (GroupTest *) test_ptr;

	test->start_result = cerver_start (test->cerver);

	return NULL;

}

static Cerver *group_test_cerver (const CerverType type) {

	Cerver *cerver = cerver_create (
		type, GROUP_TEST_NAME, GROUP_TEST_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_io_threads (cerver, GROUP_TEST_LOOPS);
	cerver_set_events_backend (cerver, test_events_backend ());

	return cerver;

}

// waits until the cerver has its loops
static void group_test_start (GroupTest *test, Cerver *cerver) {

	(void) memset (test, 0, sizeof (GroupTest));

	test->cerver = cerver;

	__atomic_store_n (&group_test_given, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&group_test_stopped, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&group_test_armed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&group_test_far_expired, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&group_test_left_on_time, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&group_test_accepted, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&group_test_accepted_in_loop, 0, __ATOMIC_SEQ_CST);

	test_check_int_eq (pthread_create (&test->thread, NULL, group_test_thread, test), 0, NULL);

	const double deadline = test_wait_now () + (double) (GROUP_TEST_WAIT * test_time_scale ());
	while (!event_loop_group_loops (cerver) && (test_wait_now () < deadline)) {
		const struct timespec interval = { 0, 1000000 };
		(void) nanosleep (&interval, NULL);
	}

	test_check_unsigned_eq (event_loop_group_loops (cerver), GROUP_TEST_LOOPS, "the cerver did not start its loops");

}

static void group_test_stop (GroupTest *test) {

	test_check_unsigned_eq (cerver_shutdown (test->cerver), 0, NULL);

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (GROUP_TEST_JOIN_SECONDS * test_time_scale ());

	test_check_int_eq (
		pthread_timedjoin_np (test->thread, NULL, &deadline), 0, "cerver_start () did not return"
	);

	test_check_unsigned_eq (test->start_result, 0, NULL);

	test_check_unsigned_eq (cerver_teardown (test->cerver), 0, NULL);

}

// a source for each loop of the cerver, given by this thread
static void group_test_sources (GroupTest *test, const EventSourceMethods *methods) {

	for (unsigned int idx = 0; idx < GROUP_TEST_LOOPS; idx++) {
		GroupSource *group_source = &test->sources[idx];

		event_source_init (&group_source->source, methods);

		group_source->clear_far = (idx % 2) != 0;

		group_source->loop = event_loop_group_loop (test->cerver, idx);
		test_check_ptr (group_source->loop);

		test_check_unsigned_eq (event_loop_source_add (group_source->loop, &group_source->source), 0, NULL);

		event_loop_source_give (&group_source->source);
	}

	test_check_ptr_eq (event_loop_group_loop (test->cerver, GROUP_TEST_LOOPS), NULL);

	test_check_unsigned_eq (
		test_wait_counter (&group_test_given, GROUP_TEST_LOOPS, GROUP_TEST_WAIT * test_time_scale ()),
		GROUP_TEST_LOOPS, NULL
	);

	for (unsigned int idx = 0; idx < GROUP_TEST_LOOPS; idx++) {
		test_check_true (test->sources[idx].given_in_loop);
	}

}

// returns the socket of a client that connected to the cerver, -1 when it was refused
static int group_test_connect (void) {

	int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_gt (fd, -1);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (GROUP_TEST_PORT);
	(void) inet_pton (AF_INET, group_test_loopback, &address.sin_addr);

	if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
		(void) close (fd);
		fd = -1;
	}

	return fd;

}

// a cerver that is not a web one runs in the event loops without a thpool: each loop runs its sources, that are
// told when the cerver ends; without who takes its connections it accepts none
static void test_group_custom (void) {

	GroupTest test;

	group_test_start (&test, group_test_cerver (CERVER_TYPE_CUSTOM));

	test_check_null_ptr (test.cerver->thpool);

	group_test_sources (&test, &group_source_methods);

	test_check_int_eq (group_test_connect (), -1, "a cerver that takes no connections accepted one");

	// the loops do not end while their sources are there: the stop tells them, and they leave
	group_test_stop (&test);

	test_check_unsigned_eq (group_test_stopped, GROUP_TEST_LOOPS, NULL);

	// a cerver that asks for no thpool threads has no thpool to drain: its drain still ends its loops, with
	// their sources told, before they are released; and without anything to wait for it ends at once
	Cerver *cerver = group_test_cerver (CERVER_TYPE_CUSTOM);
	cerver_set_thpool_n_threads (cerver, 0);

	group_test_start (&test, cerver);
	group_test_sources (&test, &group_source_methods);

	double start = test_wait_now ();
	group_test_stop (&test);

	test_check_unsigned_eq (group_test_stopped, GROUP_TEST_LOOPS, NULL);
	test_check_true ((test_wait_now () - start) < (double) (GROUP_TEST_PROMPT * test_time_scale ()));

	// without sources, the same
	cerver = group_test_cerver (CERVER_TYPE_CUSTOM);
	cerver_set_thpool_n_threads (cerver, 0);

	group_test_start (&test, cerver);

	start = test_wait_now ();
	group_test_stop (&test);

	test_check_true ((test_wait_now () - start) < (double) (GROUP_TEST_PROMPT * test_time_scale ()));

	// and with sources that take their time to leave
	cerver = group_test_cerver (CERVER_TYPE_CUSTOM);
	cerver_set_thpool_n_threads (cerver, 0);

	group_test_start (&test, cerver);
	group_test_sources (&test, &group_source_slow_methods);
	group_test_stop (&test);

	test_check_unsigned_eq (group_test_stopped, GROUP_TEST_LOOPS, NULL);
	test_check_unsigned_eq (group_test_left_on_time, GROUP_TEST_LOOPS, NULL);

}

// the connection is not taken: its loop closes it
static unsigned int group_test_accepted_refuse (
	EventLoop *loop, const int fd, const struct sockaddr_storage *address, const u32 listener
) {

	(void) address;

	if (event_loop_is_current (loop) && (fd > -1) && (listener == CERVER_LISTENER_MAIN)) {
		test_counter_add (&group_test_accepted_in_loop);
	}

	test_counter_add (&group_test_accepted);

	return 1;

}

// the connection is taken: its socket is of who took it
static unsigned int group_test_accepted_take (
	EventLoop *loop, const int fd, const struct sockaddr_storage *address, const u32 listener
) {

	(void) loop;
	(void) address;
	(void) listener;

	(void) close (fd);

	test_counter_add (&group_test_accepted);

	return 0;

}

static void group_test_clients (void) {

	int fds[GROUP_TEST_CLIENTS];
	char byte = 0;

	for (unsigned int idx = 0; idx < GROUP_TEST_CLIENTS; idx++) {
		fds[idx] = group_test_connect ();
		test_check_int_gt (fds[idx], -1);
	}

	test_check_unsigned_eq (
		test_wait_counter (&group_test_accepted, GROUP_TEST_CLIENTS, GROUP_TEST_WAIT * test_time_scale ()),
		GROUP_TEST_CLIENTS, NULL
	);

	// every one of them was closed by the cerver
	for (unsigned int idx = 0; idx < GROUP_TEST_CLIENTS; idx++) {
		test_check_long_int_eq ((long) read (fds[idx], &byte, sizeof (byte)), 0, NULL);

		(void) close (fds[idx]);
	}

}

// the connections that the loops of a cerver that is not a web one accept go to who takes them, in the thread
// of the loop that accepted each one; the ones that are not taken are closed
static void test_group_accepted (void) {

	GroupTest test;

	Cerver *cerver = group_test_cerver (CERVER_TYPE_CUSTOM);
	event_loop_group_set_accepted (cerver, group_test_accepted_refuse);

	group_test_start (&test, cerver);
	group_test_sources (&test, &group_source_methods);
	group_test_clients ();
	group_test_stop (&test);

	test_check_unsigned_eq (group_test_accepted_in_loop, GROUP_TEST_CLIENTS, NULL);
	test_check_unsigned_eq (group_test_stopped, GROUP_TEST_LOOPS, NULL);

	cerver = group_test_cerver (CERVER_TYPE_CUSTOM);
	event_loop_group_set_accepted (cerver, group_test_accepted_take);

	group_test_start (&test, cerver);
	group_test_clients ();
	group_test_stop (&test);

}

// the loops of a cerver that ends wait for the sources that take their time: their precise clocks still work
// until the last one of a loop left, and a clock that is left armed does not keep its loop
static void test_group_slow_sources (void) {

	GroupTest test;

	group_test_start (&test, group_test_cerver (CERVER_TYPE_CUSTOM));

	group_test_sources (&test, &group_source_slow_methods);

	test_check_unsigned_eq (group_test_armed, GROUP_TEST_LOOPS, NULL);

	group_test_stop (&test);

	// each one armed its two clocks, and left by the second one, at its time
	test_check_unsigned_eq (group_test_armed, 2 * GROUP_TEST_LOOPS, NULL);
	test_check_unsigned_eq (group_test_stopped, GROUP_TEST_LOOPS, NULL);
	test_check_unsigned_eq (group_test_left_on_time, GROUP_TEST_LOOPS, NULL);
	test_check_unsigned_eq (group_test_far_expired, 0, NULL);

}

// its loop ends, and the source never leaves
static void group_source_stuck_stopped (EventSource *source) {

	(void) source;

	test_counter_add (&group_test_stopped);

}

static const EventSourceMethods group_source_stuck_methods = {
	.completed = NULL,
	.expired = NULL,
	.given = group_source_given,
	.stopped = group_source_stuck_stopped
};

// the drain of a cerver that is not a web one waits for its loops with the timeout of the cerver, also without
// a thpool: with a source that never leaves, its teardown returns after that time and its grace, and the cerver
// and its loops are left as they are, never released under the thread that still runs them.
// The cerver of this test is never released: it has its own port, and it is the last one of these tests
static void test_group_drain_timeout (void) {

	// its sources stay in the loops that are never released: they outlive this test
	static GroupTest test;

	Cerver *cerver = cerver_create (
		CERVER_TYPE_CUSTOM, GROUP_TEST_NAME, GROUP_TEST_STUCK_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_io_threads (cerver, GROUP_TEST_LOOPS);
	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_thpool_n_threads (cerver, 0);
	cerver_set_drain_timeout (cerver, GROUP_TEST_DRAIN_TIMEOUT);

	group_test_start (&test, cerver);
	group_test_sources (&test, &group_source_stuck_methods);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (test.thread, NULL), 0, NULL);

	const double start = test_wait_now ();

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	const double elapsed = test_wait_now () - start;

	// it waited its timeout, and it did not wait for the source
	test_check_true (elapsed >= (double) GROUP_TEST_DRAIN_TIMEOUT);
	test_check_true (elapsed < (double) (GROUP_TEST_DRAIN_MOST * test_time_scale ()));

	// the sources were told, and the cerver still has its loops, that still have them and still run
	test_check_unsigned_eq (__atomic_load_n (&group_test_stopped, __ATOMIC_SEQ_CST), GROUP_TEST_LOOPS, NULL);
	test_check_false (cerver->drained);
	test_check_unsigned_eq (event_loop_group_loops (cerver), GROUP_TEST_LOOPS, NULL);
	test_check_unsigned_eq (event_loop_sources (event_loop_group_loop (cerver, 0)), 1, NULL);

}

// a web cerver without requests, and a cerver that is not a web one and has no event loops, end as they did:
// the first one drains its thpool, the second one has nothing to drain
static void test_group_others (void) {

	GroupTest test;

	Cerver *cerver = group_test_cerver (CERVER_TYPE_WEB);

	group_test_start (&test, cerver);

	test_check_ptr (cerver->thpool);

	double start = test_wait_now ();
	group_test_stop (&test);

	test_check_true ((test_wait_now () - start) < (double) (GROUP_TEST_PROMPT * test_time_scale ()));

	cerver = cerver_create (
		CERVER_TYPE_CUSTOM, GROUP_TEST_NAME, GROUP_TEST_THREADS_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_THREADS);
	cerver_set_thpool_n_threads (cerver, 0);

	(void) memset (&test, 0, sizeof (GroupTest));
	test.cerver = cerver;

	test_check_int_eq (pthread_create (&test.thread, NULL, group_test_thread, &test), 0, NULL);

	const double deadline = test_wait_now () + (double) (GROUP_TEST_WAIT * test_time_scale ());
	while (!cerver_is_running (cerver) && (test_wait_now () < deadline)) {
		const struct timespec interval = { 0, 1000000 };
		(void) nanosleep (&interval, NULL);
	}

	test_check_true (cerver_is_running (cerver));
	test_check_unsigned_eq (event_loop_group_loops (cerver), 0, NULL);

	start = test_wait_now ();
	group_test_stop (&test);

	test_check_true ((test_wait_now () - start) < (double) (GROUP_TEST_PROMPT * test_time_scale ()));

}

// what the threads that send to the mailboxes of the loops of a cerver use
#define GROUP_TEST_SENDERS				4
#define GROUP_TEST_SENDERS_CAPACITY		64
// the milliseconds that they send before the cerver ends, and after it
#define GROUP_TEST_SENDERS_BEFORE		50
#define GROUP_TEST_SENDERS_AFTER		200
// the least value that they send, no other test sends one like it
#define GROUP_TEST_SENDERS_VALUE		0x141000

typedef struct GroupSenders {

	EventMailbox *mailboxes[GROUP_TEST_LOOPS];

	// what the threads hold the loops with while they send
	EventLoopHold *hold;

	// the threads stop when it is set; atomic
	bool stop;

	// the times that the hold let no one in, what the mailboxes took, and what their loops received or
	// discarded; atomic
	u64 n_refused;
	u64 n_taken;
	u64 n_received;
	u64 n_discarded;

} GroupSenders;

static void group_senders_received (void *owner, void *data, const u64 value) {

	(void) data;
	(void) value;

	(void) __atomic_add_fetch (&((GroupSenders *) owner)->n_received, 1, __ATOMIC_SEQ_CST);

}

static void group_senders_discarded (void *owner, void *data, const u64 value) {

	(void) data;
	(void) value;

	(void) __atomic_add_fetch (&((GroupSenders *) owner)->n_discarded, 1, __ATOMIC_SEQ_CST);

}

static void group_test_sleep (const unsigned int milliseconds) {

	const struct timespec interval = { milliseconds / 1000, (long) (milliseconds % 1000) * 1000000L };

	(void) nanosleep (&interval, NULL);

}

// sends to every mailbox without a pause, also while the cerver of their loops ends and after it
static void *group_senders_thread (void *senders_ptr) {

	GroupSenders *senders = (GroupSenders *) senders_ptr;

	while (!__atomic_load_n (&senders->stop, __ATOMIC_SEQ_CST)) {
		if (event_loop_hold_enter (senders->hold)) {
			for (unsigned int idx = 0; idx < GROUP_TEST_LOOPS; idx++) {
				if (
					event_mailbox_send (senders->mailboxes[idx], NULL, GROUP_TEST_SENDERS_VALUE + idx)
					== EVENT_MAILBOX_RESULT_NONE
				) {
					(void) __atomic_add_fetch (&senders->n_taken, 1, __ATOMIC_SEQ_CST);
				}
			}

			event_loop_hold_leave (senders->hold);
		}

		else {
			(void) __atomic_add_fetch (&senders->n_refused, 1, __ATOMIC_SEQ_CST);
		}

		// valgrind runs one thread at a time: without it the loops never have their turn
		(void) sched_yield ();
	}

	return NULL;

}

// threads that are not of the loops send to their mailboxes while the cerver ends: the loops are not released
// under a thread that sends, and nothing that a mailbox took is lost
static void test_group_senders (void) {

	GroupTest test;
	GroupSenders senders;
	pthread_t threads[GROUP_TEST_SENDERS];

	(void) memset (&senders, 0, sizeof (GroupSenders));

	Cerver *cerver = group_test_cerver (CERVER_TYPE_CUSTOM);

	group_test_start (&test, cerver);

	for (unsigned int idx = 0; idx < GROUP_TEST_LOOPS; idx++) {
		senders.mailboxes[idx] = event_mailbox_create (
			event_loop_group_loop (cerver, idx), GROUP_TEST_SENDERS_CAPACITY,
			group_senders_received, group_senders_discarded, &senders
		);

		test_check_ptr (senders.mailboxes[idx]);
	}

	senders.hold = event_loop_group_hold (cerver);
	test_check_ptr (senders.hold);

	test_check_true (event_loop_hold_enter (senders.hold));
	test_check_true (event_loop_hold_loop (senders.hold, 0) == event_loop_group_loop (cerver, 0));
	test_check_true (event_loop_hold_loop (senders.hold, GROUP_TEST_LOOPS) == NULL);
	test_check_unsigned_eq (event_loop_hold_inside (senders.hold), 1, NULL);
	event_loop_hold_leave (senders.hold);

	for (unsigned int idx = 0; idx < GROUP_TEST_SENDERS; idx++) {
		test_check_int_eq (pthread_create (&threads[idx], NULL, group_senders_thread, &senders), 0, NULL);
	}

	group_test_sleep (GROUP_TEST_SENDERS_BEFORE);

	group_test_stop (&test);

	group_test_sleep (test_milliseconds (GROUP_TEST_SENDERS_AFTER));

	__atomic_store_n (&senders.stop, true, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; idx < GROUP_TEST_SENDERS; idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
	}

	for (unsigned int idx = 0; idx < GROUP_TEST_LOOPS; idx++) {
		test_check_true (event_mailbox_is_removed (senders.mailboxes[idx]));
		test_check_unsigned_eq (event_mailbox_delete (senders.mailboxes[idx]), 0, NULL);
	}

	test_check_true (senders.n_taken > 0);
	test_check_true (senders.n_taken == (senders.n_received + senders.n_discarded));

	// the loops were released: the hold lets no one in, and it is still valid for who has a reference of it
	test_check_true (senders.n_refused > 0);
	test_check_false (event_loop_hold_enter (senders.hold));
	test_check_unsigned_eq (event_loop_hold_inside (senders.hold), 0, NULL);
	test_check_true (event_loop_hold_loop (senders.hold, 0) == NULL);

	event_loop_hold_delete (senders.hold);

	test_check_true (event_loop_group_hold (NULL) == NULL);
	test_check_false (event_loop_hold_enter (NULL));

}

// what the teardowns of a cerver from its own loop, and from two threads, do
#define GROUP_TEST_TWICE				2
// the milliseconds that a teardown that has to wait gets to end by mistake
#define GROUP_TEST_TWICE_PAUSE			300

static Cerver *group_test_torn = NULL;

static unsigned int group_test_torn_result = 0;
static unsigned int group_test_torn_ended = 0;
static unsigned int group_test_torn_gate = 0;
static unsigned int group_test_start_held = 0;

// holds the thread of cerver_start ()
static void *group_test_started_held (void *event_data_ptr) {

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	test_counter_add (&group_test_start_held);
	(void) test_wait_counter (&group_test_torn_gate, 1, GROUP_TEST_JOIN_SECONDS * test_time_scale ());

	return NULL;

}

static void group_test_torn_reset (Cerver *cerver) {

	group_test_torn = cerver;

	group_test_torn_result = 1;
	__atomic_store_n (&group_test_torn_ended, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&group_test_torn_gate, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&group_test_start_held, 0, __ATOMIC_SEQ_CST);

}

static void group_source_teardown_given (EventSource *source) {

	group_source_given (source);

	group_test_torn_result = cerver_teardown (group_test_torn);

	test_counter_add (&group_test_torn_ended);

}

static const EventSourceMethods group_source_teardown_methods = {
	.completed = NULL,
	.expired = NULL,
	.given = group_source_teardown_given,
	.stopped = group_source_stopped
};

// a loop tears its own cerver down while cerver_start () returns: it can not wait for itself, so nothing is released
// until the next teardown, that waits for the loop
static void group_test_teardown_loop (const u32 drain_timeout) {

	GroupTest test;

	Cerver *cerver = group_test_cerver (CERVER_TYPE_CUSTOM);
	cerver_set_drain_timeout (cerver, drain_timeout);

	group_test_start (&test, cerver);
	group_test_torn_reset (cerver);

	EventLoopHold *hold = event_loop_group_hold (cerver);
	test_check_ptr (hold);

	GroupSource *group_source = &test.sources[0];
	event_source_init (&group_source->source, &group_source_teardown_methods);
	group_source->loop = event_loop_group_loop (cerver, 0);
	test_check_unsigned_eq (event_loop_source_add (group_source->loop, &group_source->source), 0, NULL);
	event_loop_source_give (&group_source->source);

	test_check_int_eq (pthread_join (test.thread, NULL), 0, NULL);
	test_check_unsigned_eq (test.start_result, 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&group_test_torn_ended, 1, GROUP_TEST_JOIN_SECONDS * test_time_scale ()), 1,
		"the cerver_teardown () of the loop did not return"
	);
	test_check_unsigned_eq (group_test_torn_result, 0, NULL);

	test_check_false (cerver->drained);
	test_check_true (event_loop_hold_enter (hold));
	event_loop_hold_leave (hold);

	// the loop still has the number of its socket
	const i32 sock = cerver->sock;
	test_check_int_gt (sock, -1);
	test_check_int_gt (fcntl (sock, F_GETFD), -1);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	test_check_unsigned_eq (__atomic_load_n (&group_test_stopped, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_false (event_loop_hold_enter (hold));

	event_loop_hold_delete (hold);

	// and its port is free
	test_check_int_eq (fcntl (sock, F_GETFD), -1, "the socket was not closed");

}

static void test_group_teardown_loop (void) { group_test_teardown_loop (GROUP_TEST_DRAIN_TIMEOUT); }

// it does not wait for itself without a limit
static void test_group_teardown_loop_forever (void) { group_test_teardown_loop (0); }

// holds the loop that ends, and the teardown that waits for it
static void group_source_held_stopped (EventSource *source) {

	test_counter_add (&group_test_stopped);

	(void) test_wait_counter (&group_test_torn_gate, 1, GROUP_TEST_JOIN_SECONDS * test_time_scale ());

	event_loop_source_remove (source);

}

static const EventSourceMethods group_source_held_methods = {
	.completed = NULL,
	.expired = NULL,
	.given = group_source_given,
	.stopped = group_source_held_stopped
};

static void *group_test_teardown_thread (void *cerver_ptr) {

	test_check_unsigned_eq (cerver_teardown ((Cerver *) cerver_ptr), 0, NULL);

	test_counter_add (&group_test_torn_ended);

	return NULL;

}

// two threads tear a cerver down while its loops end: one of them does it, and the other one waits for it
static void test_group_teardown_twice (void) {

	GroupTest test;

	Cerver *cerver = group_test_cerver (CERVER_TYPE_CUSTOM);

	group_test_start (&test, cerver);
	group_test_sources (&test, &group_source_held_methods);
	group_test_torn_reset (cerver);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (test.thread, NULL), 0, NULL);

	pthread_t threads[GROUP_TEST_TWICE];

	for (unsigned int idx = 0; idx < GROUP_TEST_TWICE; idx++) {
		test_check_int_eq (pthread_create (&threads[idx], NULL, group_test_teardown_thread, cerver), 0, NULL);

		// the first one waits for the loops, so the cerver is there when the other one enters
		test_check_unsigned_eq (
			test_wait_counter (&group_test_stopped, GROUP_TEST_LOOPS, GROUP_TEST_WAIT * test_time_scale ()),
			GROUP_TEST_LOOPS, NULL
		);
	}

	group_test_sleep (test_milliseconds (GROUP_TEST_TWICE_PAUSE));
	test_check_unsigned_eq (__atomic_load_n (&group_test_torn_ended, __ATOMIC_SEQ_CST), 0, NULL);

	test_counter_add (&group_test_torn_gate);

	for (unsigned int idx = 0; idx < GROUP_TEST_TWICE; idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
	}

	test_check_unsigned_eq (__atomic_load_n (&group_test_torn_ended, __ATOMIC_SEQ_CST), GROUP_TEST_TWICE, NULL);

}

// another thread tears the cerver down before cerver_start () returned: it is released after that
static void test_group_teardown_start (void) {

	GroupTest test;
	(void) memset (&test, 0, sizeof (GroupTest));

	test.cerver = group_test_cerver (CERVER_TYPE_CUSTOM);
	group_test_torn_reset (test.cerver);

	test_check_unsigned_eq (
		cerver_event_register (
			test.cerver, CERVER_EVENT_STARTED, group_test_started_held, NULL, NULL, false, false
		), 0, NULL
	);

	test_check_int_eq (pthread_create (&test.thread, NULL, group_test_thread, &test), 0, NULL);
	test_check_unsigned_eq (
		test_wait_counter (&group_test_start_held, 1, GROUP_TEST_WAIT * test_time_scale ()), 1, NULL
	);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, group_test_teardown_thread, test.cerver), 0, NULL);

	group_test_sleep (test_milliseconds (GROUP_TEST_TWICE_PAUSE));
	test_check_unsigned_eq (
		__atomic_load_n (&group_test_torn_ended, __ATOMIC_SEQ_CST), 0, "the teardown did not wait for cerver_start ()"
	);

	test_counter_add (&group_test_torn_gate);

	test_check_int_eq (pthread_join (test.thread, NULL), 0, NULL);
	test_check_unsigned_eq (test.start_result, 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

}

// the thread of cerver_start () tears its cerver down before its loops run
static void *group_test_started_teardown (void *event_data_ptr) {

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	group_test_torn_result = cerver_teardown (group_test_torn);

	return NULL;

}

static unsigned int group_test_released = 0;

// the arguments of an event that never happens, that are released with its cerver
static void group_test_args_delete (void *args_ptr) {

	(void) args_ptr;

	test_counter_add (&group_test_released);

}

static void group_test_teardown_start_self (const CerverType type, const u32 drain_timeout) {

	GroupTest test;
	(void) memset (&test, 0, sizeof (GroupTest));

	test.cerver = group_test_cerver (type);
	cerver_set_drain_timeout (test.cerver, drain_timeout);
	group_test_torn_reset (test.cerver);

	group_test_released = 0;
	test_check_unsigned_eq (
		cerver_event_register (
			test.cerver, CERVER_EVENT_CLIENT_CONNECTED,
			group_test_started_teardown, &group_test_released, group_test_args_delete, false, false
		), 0, NULL
	);

	test_check_unsigned_eq (
		cerver_event_register (
			test.cerver, CERVER_EVENT_STARTED, group_test_started_teardown, NULL, NULL, false, false
		), 0, NULL
	);

	test_check_int_eq (pthread_create (&test.thread, NULL, group_test_thread, &test), 0, NULL);
	test_check_int_eq (pthread_join (test.thread, NULL), 0, NULL);
	test_check_unsigned_eq (group_test_torn_result, 0, NULL);

	// it was kept for its cerver_start (), and the next one releases it at once: nothing is left to wait for
	test_check_false (test.cerver->drained);
	test_check_unsigned_eq (group_test_released, 0, NULL);

	const double start = test_wait_now ();
	test_check_unsigned_eq (cerver_teardown (test.cerver), 0, NULL);
	const double took = test_wait_now () - start;

	test_check_unsigned_eq (group_test_released, 1, "the cerver was not released");
	test_check (took < (double) (GROUP_TEST_PROMPT * test_time_scale ()), "the next teardown waited for its loops");

}

static void test_group_teardown_start_self (void) {

	group_test_teardown_start_self (CERVER_TYPE_CUSTOM, CERVER_DEFAULT_DRAIN_TIMEOUT);

}

static void test_group_teardown_start_self_forever (void) { group_test_teardown_start_self (CERVER_TYPE_CUSTOM, 0); }

static void test_group_teardown_start_self_web (void) {

	group_test_teardown_start_self (CERVER_TYPE_WEB, CERVER_DEFAULT_DRAIN_TIMEOUT);

}

static void test_group_teardown_start_self_web_forever (void) { group_test_teardown_start_self (CERVER_TYPE_WEB, 0); }

// a web cerver keeps its own connections, and it still needs its thpool
static void test_group_web (void) {

	Cerver *cerver = group_test_cerver (CERVER_TYPE_WEB);

	event_loop_group_set_accepted (cerver, group_test_accepted_refuse);
	test_check_true (cerver->event_accepted == NULL);

	cerver_set_thpool_n_threads (cerver, 0);

	test_check_unsigned_eq (cerver_start (cerver), 1, "a web cerver started without its thpool");

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

void events_tests_group (void) {

	(void) printf ("\nTesting GROUP...\n");

	test_run (test_group_custom);
	test_run (test_group_accepted);
	test_run (test_group_slow_sources);
	test_run (test_group_web);
	test_run (test_group_others);
	test_run (test_group_drain_timeout);
	test_run (test_group_senders);
	test_run (test_group_teardown_loop);
	test_run (test_group_teardown_loop_forever);
	test_run (test_group_teardown_twice);
	test_run (test_group_teardown_start);
	test_run (test_group_teardown_start_self);
	test_run (test_group_teardown_start_self_forever);
	test_run (test_group_teardown_start_self_web);
	test_run (test_group_teardown_start_self_web_forever);

	(void) printf ("Done!\n");

}
