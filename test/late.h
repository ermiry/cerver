#ifndef _CERVER_TESTS_LATE_H_
#define _CERVER_TESTS_LATE_H_

#include <sched.h>
#include <string.h>
#include <unistd.h>

#include "cerver/events/internal.h"

#include "test.h"

// an event loop whose thread falls behind: what its clients send arrives after a wait that found nothing, and the
// loop goes on when the time of their connections already ended

// the read of the clock of a step that comes after its wait, the first one is before it
#define TEST_LATE_READ						2

#define TEST_LATE_MICROSECONDS				1000

typedef enum TestLateState {

	TEST_LATE_STATE_NONE		= 0,
	TEST_LATE_STATE_STOPPED		= 1,
	TEST_LATE_STATE_SENT		= 2

} TestLateState;

static EventTask test_late_task;

// of the thread of the loop
static unsigned int test_late_reads = 0;

// with __atomic
static unsigned int test_late_state = TEST_LATE_STATE_NONE;
static unsigned int test_late_time = 0;

static u64 test_late_clock (void) {

	if (test_late_reads < TEST_LATE_READ) {
		test_late_reads += 1;

		// before its wait: a loop without timers would wait forever
		if (test_late_reads < TEST_LATE_READ) event_loop_wake ((EventLoop *) test_late_task.owner);

		if (test_late_reads == TEST_LATE_READ) {
			__atomic_store_n (&test_late_state, TEST_LATE_STATE_STOPPED, __ATOMIC_SEQ_CST);
			test_wait_until_with (
				__atomic_load_n (&test_late_state, __ATOMIC_SEQ_CST) == TEST_LATE_STATE_SENT, (void) sched_yield ()
			);

			(void) usleep ((useconds_t) (__atomic_load_n (&test_late_time, __ATOMIC_SEQ_CST) * TEST_LATE_MICROSECONDS));

			__atomic_store_n (&test_late_state, TEST_LATE_STATE_NONE, __ATOMIC_SEQ_CST);
		}
	}

	return event_clock_milliseconds ();

}

static void test_late_run (EventTask *task) {

	test_late_reads = 0;

	((EventLoop *) task->owner)->clock = test_late_clock;

}

// returns when the loop stopped after a wait: what is sent from now on arrives late
static void test_late_begin (EventLoop *loop) {

	// the loop already went on after the last time
	test_wait_until_with (__atomic_load_n (&test_late_state, __ATOMIC_SEQ_CST) == TEST_LATE_STATE_NONE, (void) sched_yield ());

	(void) memset (&test_late_task, 0, sizeof (EventTask));
	test_late_task.owner = loop;
	test_late_task.run = test_late_run;

	event_loop_task_push (loop, &test_late_task);

	test_check_unsigned_eq (
		test_wait_counter (&test_late_state, TEST_LATE_STATE_STOPPED, TEST_WAIT_SECONDS), TEST_LATE_STATE_STOPPED, NULL
	);

}

// what had to arrive was sent: the loop goes on after the milliseconds
static void test_late_end (const unsigned int milliseconds) {

	__atomic_store_n (&test_late_time, milliseconds, __ATOMIC_SEQ_CST);
	__atomic_store_n (&test_late_state, TEST_LATE_STATE_SENT, __ATOMIC_SEQ_CST);

}

#endif
