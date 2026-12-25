#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/events/events.h>

#include "cerver/events/internal.h"

#include "../handler.h"
#include "../test.h"
#include "events.h"

// the secs that a test waits for a method of its source
#define SOURCE_TEST_WAIT					16

// the milliseconds of the timer that expires, and the ones of the timer that is armed again before it does
#define SOURCE_TEST_SHORT_TIMER				16
#define SOURCE_TEST_LONG_TIMER				60000

// the bytes that a source keeps of what its socket received
#define SOURCE_TEST_DATA_SIZE				64

// the sources of the loop that ends with many of them
#define SOURCE_TEST_MANY					8

// the times that a thread gives a source to a loop right after it made a socket of the loop complete, the most
// turns that it spins between the two, and the seconds that the loop has to take what it was given
#define SOURCE_TEST_WAKE_ROUNDS				(1 << 14)
#define SOURCE_TEST_WAKE_SPINS				(1 << 6)
#define SOURCE_TEST_WAKE_WAIT				4

// the milliseconds of a step that only looks
#define SOURCE_TEST_NO_WAIT					0

// a source whose socket always has a byte and whose handler takes these nanoseconds each time, the steps that its
// loop takes at most while the timer of another source is due, and the most seconds that the timer is late: a
// few ticks of the wheel, and much less than the looks of a step take when each one is that long
#define SOURCE_TEST_LOOK_COST				((long) 3 << 24)
#define SOURCE_TEST_LOOK_STEPS				(1 << 10)
#define SOURCE_TEST_LOOK_LATE				1.5
#define SOURCE_TEST_NANOSECONDS				1000000000.0

static const char *source_test_message = { "source" };

// a source of a loop without a cerver, with one end of a pair of sockets
typedef struct SourceTest {

	EventSource source;

	// the socket of the source and the one of the test, -1 without them
	int fds[2];

	// the source that this one removes when the loop tells it that it ends, NULL without one
	struct SourceTest *other;

	unsigned int given;
	unsigned int expired;
	unsigned int received;
	unsigned int stopped;
	unsigned int removed;

	char data[SOURCE_TEST_DATA_SIZE];
	size_t length;

} SourceTest;

static void source_test_remove (SourceTest *test) {

	event_loop_source_remove (&test->source);

	test_counter_add (&test->removed);

}

// the source takes its socket and asks for its bytes; its timer is armed twice, and it expires once
static void source_test_given (EventSource *source) {

	SourceTest *test = (SourceTest *) source;

	event_loop_source_attach (source);

	if (test->fds[0] > -1) {
		event_handle_init (&source->handle, EVENT_HANDLE_TYPE_SOURCE, test->fds[0], source);

		test_check_unsigned_eq (event_backend_receive (source->loop->backend, &source->handle), 0, NULL);

		event_loop_source_timer_set (source, SOURCE_TEST_LONG_TIMER);
		event_loop_source_timer_set (source, SOURCE_TEST_SHORT_TIMER);
	}

	test_counter_add (&test->given);

}

// a timer that is cleared does not expire again
static void source_test_expired (EventSource *source) {

	SourceTest *test = (SourceTest *) source;

	event_loop_source_timer_set (source, SOURCE_TEST_SHORT_TIMER);
	event_loop_source_timer_clear (source);

	test_counter_add (&test->expired);

}

static void source_test_received (SourceTest *test, const EventCompletion *completion) {

	test_check_true (completion->result > 0);
	test_check_true ((size_t) completion->result < SOURCE_TEST_DATA_SIZE);

	(void) memcpy (test->data, completion->data, (size_t) completion->result);
	test->length = (size_t) completion->result;

	test_counter_add (&test->received);

}

static void source_test_completed (EventSource *source, const EventCompletion *completion) {

	SourceTest *test = (SourceTest *) source;

	if (completion->operation == EVENT_OPERATION_RECEIVE) source_test_received (test, completion);
	else if (completion->operation == EVENT_OPERATION_STOP) source_test_remove (test);

}

// the source leaves its loop when its socket has no operations; one with another source takes it with it
static void source_test_stopped (EventSource *source) {

	SourceTest *test = (SourceTest *) source;

	test_counter_add (&test->stopped);

	if (test->other) source_test_remove (test->other);

	if (!event_backend_stop (source->loop->backend, &source->handle)) source_test_remove (test);

}

static const EventSourceMethods source_test_methods = {
	.completed = source_test_completed,
	.expired = source_test_expired,
	.given = source_test_given,
	.stopped = source_test_stopped
};

static void source_test_init (SourceTest *test, const bool with_sockets) {

	(void) memset (test, 0, sizeof (SourceTest));

	event_source_init (&test->source, &source_test_methods);

	test->fds[0] = -1;
	test->fds[1] = -1;

	if (with_sockets) test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, test->fds), 0, NULL);

}

static void source_test_end (SourceTest *test) {

	if (test->fds[0] > -1) (void) close (test->fds[0]);
	if (test->fds[1] > -1) (void) close (test->fds[1]);

}

static unsigned int source_test_wait (const unsigned int *counter, const unsigned int expected) {

	return test_wait_counter (counter, expected, SOURCE_TEST_WAIT * test_time_scale ());

}

static void *source_test_thread (void *loop_ptr) {

	event_loop_run ((EventLoop *) loop_ptr);

	return NULL;

}

// io_uring is not available where its system calls are not allowed: its tests are skipped there, unless the
// backend of the tests was asked to be that one
static EventLoop *source_test_loop (const CerverEventsBackend backend) {

	EventLoop *loop = event_loop_create_alone (backend);

	if (!loop && (backend == CERVER_EVENTS_BACKEND_URING) && !test_backend_is (TEST_BACKEND_URING)) {
		(void) printf ("\nio_uring is not available, the tests of the sources with it are skipped\n");
	}

	else {
		test_check_ptr (loop);
	}

	return loop;

}

// a source of a loop without a cerver: another thread gives it, its timer expires once, its socket receives,
// and the loop that ends tells it and waits until it left; a loop that ends takes no more sources
static void test_source_lifecycle (const CerverEventsBackend backend) {

	EventLoop *loop = source_test_loop (backend);
	if (loop) {
		pthread_t thread = 0;
		test_check_int_eq (pthread_create (&thread, NULL, source_test_thread, loop), 0, NULL);

		SourceTest test;
		source_test_init (&test, true);

		test_check_unsigned_eq (event_loop_source_add (loop, &test.source), 0, NULL);
		test_check_unsigned_eq (event_loop_sources (loop), 1, NULL);

		event_loop_source_give (&test.source);

		test_check_unsigned_eq (source_test_wait (&test.given, 1), 1, NULL);
		test_check_unsigned_eq (source_test_wait (&test.expired, 1), 1, NULL);

		const size_t length = strlen (source_test_message);
		test_check_true (write (test.fds[1], source_test_message, length) == (ssize_t) length);

		test_check_unsigned_eq (source_test_wait (&test.received, 1), 1, NULL);
		test_check_unsigned_eq (test.length, length, NULL);
		test_check_int_eq (memcmp (test.data, source_test_message, length), 0, NULL);

		event_loop_finish (loop);

		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

		test_check_unsigned_eq (__atomic_load_n (&test.given, __ATOMIC_SEQ_CST), 1, NULL);
		test_check_unsigned_eq (__atomic_load_n (&test.expired, __ATOMIC_SEQ_CST), 1, NULL);
		test_check_unsigned_eq (__atomic_load_n (&test.stopped, __ATOMIC_SEQ_CST), 1, NULL);
		test_check_unsigned_eq (__atomic_load_n (&test.removed, __ATOMIC_SEQ_CST), 1, NULL);
		test_check_unsigned_eq (event_loop_sources (loop), 0, NULL);

		SourceTest late;
		source_test_init (&late, false);
		test_check_unsigned_eq (event_loop_source_add (loop, &late.source), 1, NULL);
		test_check_unsigned_eq (event_loop_sources (loop), 0, NULL);

		source_test_end (&test);

		event_loop_delete (loop);
	}

}

// a loop that ends with many sources tells each one once; a source that removes another one when it is told
// leaves the loop with it, and the one that was removed is not told
static void test_source_many (const CerverEventsBackend backend) {

	EventLoop *loop = source_test_loop (backend);
	if (loop) {
		pthread_t thread = 0;
		test_check_int_eq (pthread_create (&thread, NULL, source_test_thread, loop), 0, NULL);

		SourceTest tests[SOURCE_TEST_MANY];
		for (unsigned int idx = 0; idx < SOURCE_TEST_MANY; idx++) {
			source_test_init (&tests[idx], false);

			test_check_unsigned_eq (event_loop_source_add (loop, &tests[idx].source), 0, NULL);
		}

		// the sources are attached in the order that they are given, and told from the last one: the last one
		// takes the first one with it
		tests[SOURCE_TEST_MANY - 1].other = &tests[0];

		for (unsigned int idx = 0; idx < SOURCE_TEST_MANY; idx++) {
			event_loop_source_give (&tests[idx].source);

			test_check_unsigned_eq (source_test_wait (&tests[idx].given, 1), 1, NULL);
		}

		test_check_unsigned_eq (event_loop_sources (loop), SOURCE_TEST_MANY, NULL);

		event_loop_finish (loop);

		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

		test_check_unsigned_eq (__atomic_load_n (&tests[0].stopped, __ATOMIC_SEQ_CST), 0, NULL);
		test_check_unsigned_eq (__atomic_load_n (&tests[0].removed, __ATOMIC_SEQ_CST), 1, NULL);

		for (unsigned int idx = 1; idx < SOURCE_TEST_MANY; idx++) {
			test_check_unsigned_eq (__atomic_load_n (&tests[idx].stopped, __ATOMIC_SEQ_CST), 1, NULL);
			test_check_unsigned_eq (__atomic_load_n (&tests[idx].removed, __ATOMIC_SEQ_CST), 1, NULL);
		}

		test_check_unsigned_eq (event_loop_sources (loop), 0, NULL);

		event_loop_delete (loop);
	}

}

// the loop of a thread is the one whose step it took last, until that loop is deleted: the thread then runs
// none, and a loop that is created in the same memory is not taken for the one that it ran
static void test_source_current (const CerverEventsBackend backend) {

	EventLoop *loop = source_test_loop (backend);
	if (loop) {
		test_check_true (!event_loop_is_current (loop));

		test_check_true (event_loop_step (loop, SOURCE_TEST_NO_WAIT) >= 0);
		test_check_true (event_loop_is_current (loop));

		const EventLoop *deleted = loop;

		event_loop_delete (loop);

		test_check_true (!event_loop_is_current (deleted));
	}

}

// a source that asks for the bytes of its socket again each time that they arrive, and that can be given many
// times: only its loop reads whether it took its socket already
typedef struct SourceWake {

	EventSource source;

	int fds[2];

	bool started;

	unsigned int given;
	unsigned int received;
	unsigned int removed;

} SourceWake;

static void source_wake_remove (SourceWake *wake) {

	event_loop_source_remove (&wake->source);

	test_counter_add (&wake->removed);

}

static void source_wake_given (EventSource *source) {

	SourceWake *wake = (SourceWake *) source;

	if (!wake->started) {
		wake->started = true;

		event_loop_source_attach (source);

		if (wake->fds[0] > -1) {
			event_handle_init (&source->handle, EVENT_HANDLE_TYPE_SOURCE, wake->fds[0], source);

			test_check_unsigned_eq (event_backend_receive (source->loop->backend, &source->handle), 0, NULL);
		}
	}

	test_counter_add (&wake->given);

}

static void source_wake_expired (EventSource *source) {

	(void) source;

}

static void source_wake_completed (EventSource *source, const EventCompletion *completion) {

	SourceWake *wake = (SourceWake *) source;

	if (completion->operation == EVENT_OPERATION_STOP) {
		source_wake_remove (wake);
	}

	else if ((completion->operation == EVENT_OPERATION_RECEIVE) && (completion->result > 0)) {
		for (int idx = 0; idx < completion->result; idx++) test_counter_add (&wake->received);

		if (!source->stopped) {
			test_check_unsigned_eq (event_backend_receive (source->loop->backend, &source->handle), 0, NULL);
		}
	}

}

static void source_wake_stopped (EventSource *source) {

	SourceWake *wake = (SourceWake *) source;

	if (!event_backend_stop (source->loop->backend, &source->handle)) source_wake_remove (wake);

}

static const EventSourceMethods source_wake_methods = {
	.completed = source_wake_completed,
	.expired = source_wake_expired,
	.given = source_wake_given,
	.stopped = source_wake_stopped
};

static void source_wake_init (SourceWake *wake, const bool with_sockets) {

	(void) memset (wake, 0, sizeof (SourceWake));

	event_source_init (&wake->source, &source_wake_methods);

	wake->fds[0] = -1;
	wake->fds[1] = -1;

	if (with_sockets) test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, wake->fds), 0, NULL);

}

// waits without sleeping, the loop answers in much less than a turn of the clock of a sleep
static unsigned int source_wake_wait (const unsigned int *counter, const unsigned int expected) {

	const double deadline = test_wait_now () + (double) (SOURCE_TEST_WAKE_WAIT * test_time_scale ());

	unsigned int value = __atomic_load_n (counter, __ATOMIC_SEQ_CST);
	while ((value < expected) && (test_wait_now () < deadline)) {
		(void) sched_yield ();

		value = __atomic_load_n (counter, __ATOMIC_SEQ_CST);
	}

	return value;

}

// a loop is awake from the first completion of a wait, so what the handler of a completion gives to it does not
// wake its backend up. What another thread gives right then is never lost: a byte makes a socket of the loop
// complete, and a source is given a moment later, sooner or later than the handler of the byte; the loop has no
// timer and nothing else arrives, so one that went back to sleep with the source in its queue would never take it
static void test_source_wakes (const CerverEventsBackend backend) {

	EventLoop *loop = source_test_loop (backend);
	if (loop) {
		pthread_t thread = 0;
		test_check_int_eq (pthread_create (&thread, NULL, source_test_thread, loop), 0, NULL);

		SourceWake reader;
		source_wake_init (&reader, true);

		SourceWake given;
		source_wake_init (&given, false);

		test_check_unsigned_eq (event_loop_source_add (loop, &reader.source), 0, NULL);
		test_check_unsigned_eq (event_loop_source_add (loop, &given.source), 0, NULL);

		event_loop_source_give (&reader.source);
		test_check_unsigned_eq (source_wake_wait (&reader.given, 1), 1, NULL);

		unsigned int lost = 0;
		for (unsigned int round = 1; !lost && (round <= SOURCE_TEST_WAKE_ROUNDS); round++) {
			const char byte = 'w';
			test_check_true (write (reader.fds[1], &byte, sizeof (byte)) == (ssize_t) sizeof (byte));

			// a read of the clock is a short turn
			for (unsigned int spin = 0; spin < (round % SOURCE_TEST_WAKE_SPINS); spin++) (void) test_wait_now ();

			event_loop_source_give (&given.source);

			if (source_wake_wait (&given.given, round) != round) lost = round;
			if (source_wake_wait (&reader.received, round) != round) lost = round;
		}

		if (lost) (void) fprintf (stderr, "\t\tthe loop did not take what it was given in round %u\n", lost);

		test_check_unsigned_eq (lost, 0, "a loop lost what a thread gave to it");

		event_loop_finish (loop);

		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

		test_check_unsigned_eq (__atomic_load_n (&reader.removed, __ATOMIC_SEQ_CST), 1, NULL);
		test_check_unsigned_eq (__atomic_load_n (&given.removed, __ATOMIC_SEQ_CST), 1, NULL);

		(void) close (reader.fds[0]);
		(void) close (reader.fds[1]);

		event_loop_delete (loop);
	}

}

// a source with a timer, and when it was armed and how late it expired
typedef struct SourceLate {

	SourceTest test;

	struct timespec armed;
	double late;

} SourceLate;

static double source_test_seconds_since (const struct timespec *start) {

	struct timespec now;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) (now.tv_sec - start->tv_sec)
		+ ((double) (now.tv_nsec - start->tv_nsec) / SOURCE_TEST_NANOSECONDS);

}

static void source_late_given (EventSource *source) {

	SourceLate *late = (SourceLate *) source;

	event_loop_source_attach (source);

	(void) clock_gettime (CLOCK_MONOTONIC, &late->armed);

	event_loop_source_timer_set (source, SOURCE_TEST_SHORT_TIMER);

	test_counter_add (&late->test.given);

}

static void source_late_expired (EventSource *source) {

	SourceLate *late = (SourceLate *) source;

	late->late = source_test_seconds_since (&late->armed);

	test_counter_add (&late->test.expired);

}

static const EventSourceMethods source_late_methods = {
	.completed = source_test_completed,
	.expired = source_late_expired,
	.given = source_late_given,
	.stopped = source_test_stopped
};

static void source_busy_given (EventSource *source) {

	SourceTest *test = (SourceTest *) source;

	event_loop_source_attach (source);

	event_handle_init (&source->handle, EVENT_HANDLE_TYPE_SOURCE, test->fds[0], source);

	test_check_unsigned_eq (event_backend_receive (source->loop->backend, &source->handle), 0, NULL);

	test_counter_add (&test->given);

}

// what its socket received takes long to handle, and its socket has another byte before it reads again: its loop
// always finds it ready
static void source_busy_completed (EventSource *source, const EventCompletion *completion) {

	SourceTest *test = (SourceTest *) source;

	if (completion->operation == EVENT_OPERATION_STOP) source_test_remove (test);

	else if ((completion->operation == EVENT_OPERATION_RECEIVE) && !test->stopped) {
		const struct timespec cost = { 0, SOURCE_TEST_LOOK_COST };
		(void) nanosleep (&cost, NULL);

		test_counter_add (&test->received);

		test_check_true (write (test->fds[1], source_test_message, 1) == 1);

		test_check_unsigned_eq (event_backend_receive (source->loop->backend, &source->handle), 0, NULL);
	}

}

static const EventSourceMethods source_busy_methods = {
	.completed = source_busy_completed,
	.expired = source_test_expired,
	.given = source_busy_given,
	.stopped = source_test_stopped
};

// a loop with a source that is always ready and takes long each time, and the timer of another source: the
// loop looks at what is ready before its timers expire, and stops looking when that has taken a tick, so the timer
// is a few ticks late and not as many as the looks of a step would take
static void test_source_looks (const CerverEventsBackend backend) {

	EventLoop *loop = source_test_loop (backend);
	if (loop) {
		SourceTest busy;
		source_test_init (&busy, true);
		busy.source.methods = &source_busy_methods;

		SourceLate late;
		(void) memset (&late, 0, sizeof (SourceLate));
		source_test_init (&late.test, false);
		late.test.source.methods = &source_late_methods;

		test_check_unsigned_eq (event_loop_source_add (loop, &busy.source), 0, NULL);
		test_check_unsigned_eq (event_loop_source_add (loop, &late.test.source), 0, NULL);

		test_check_true (write (busy.fds[1], source_test_message, 1) == 1);

		event_loop_source_give (&busy.source);
		event_loop_source_give (&late.test.source);

		for (
			unsigned int steps = 0;
			!__atomic_load_n (&late.test.expired, __ATOMIC_SEQ_CST) && (steps < SOURCE_TEST_LOOK_STEPS);
			steps++
		) {
			test_check_true (event_loop_step (loop, SOURCE_TEST_NO_WAIT) >= 0);
		}

		(void) printf (
			"\t\tthe timer of %u milliseconds expired after %.3f seconds, with %u looks of its loop\n",
			(unsigned int) SOURCE_TEST_SHORT_TIMER, late.late, __atomic_load_n (&busy.received, __ATOMIC_SEQ_CST)
		);

		test_check_unsigned_eq (__atomic_load_n (&late.test.expired, __ATOMIC_SEQ_CST), 1, NULL);
		test_check_true (__atomic_load_n (&busy.received, __ATOMIC_SEQ_CST) > 1);
		test_check (late.late < SOURCE_TEST_LOOK_LATE, "a timer waited for the looks of its loop");

		event_loop_finish (loop);

		for (
			unsigned int steps = 0;
			event_loop_sources (loop) && (steps < SOURCE_TEST_LOOK_STEPS);
			steps++
		) {
			test_check_true (event_loop_step (loop, SOURCE_TEST_NO_WAIT) >= 0);
		}

		test_check_unsigned_eq (event_loop_sources (loop), 0, NULL);

		source_test_end (&busy);

		event_loop_delete (loop);
	}

}

static void source_tests_backend (const CerverEventsBackend backend) {

	test_source_lifecycle (backend);
	test_source_many (backend);
	test_source_current (backend);
	test_source_wakes (backend);
	test_source_looks (backend);

}

void events_tests_source (void) {

	(void) printf ("\nTesting the sources of the event loops...\n");

	if (!test_backend_is (TEST_BACKEND_URING)) source_tests_backend (CERVER_EVENTS_BACKEND_EPOLL);

	if (!test_backend_is (TEST_BACKEND_EPOLL)) source_tests_backend (CERVER_EVENTS_BACKEND_URING);

	(void) printf ("Done!\n");

}
