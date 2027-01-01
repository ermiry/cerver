#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/events/events.h>

#include "cerver/events/internal.h"

#include "../handler.h"
#include "../test.h"
#include "events.h"

#define PRECISE_TEST_CLOCKS					5
#define PRECISE_TEST_MANY					1000

#define PRECISE_TEST_NANOSECONDS_PER_MS		1000000ULL

// the deadlines of the tests with their own clock are this far: the timer of the kernel never fires in them,
// what expires is what their clock says
#define PRECISE_TEST_FAR					(3600ULL * 1000ULL * PRECISE_TEST_NANOSECONDS_PER_MS)

// the unit of the deadlines of those tests
#define PRECISE_TEST_UNIT					PRECISE_TEST_NANOSECONDS_PER_MS

// a deadline of the test with the clock of the machine, and the wait of a step that must end before it
#define PRECISE_TEST_REAL_DELAY				(20ULL * PRECISE_TEST_NANOSECONDS_PER_MS)
#define PRECISE_TEST_REAL_WAIT				4000
#define PRECISE_TEST_REAL_STEPS				16

// the wait of a step that nothing wakes up, and the least that it sleeps
#define PRECISE_TEST_SLEEP					64
#define PRECISE_TEST_SLEEP_LEAST			32

// a step that only looks
#define PRECISE_TEST_LOOK					0

// the values of a generator of deadlines that repeats
#define PRECISE_TEST_SEED					12345u
#define PRECISE_TEST_MULTIPLIER				1103515245u
#define PRECISE_TEST_INCREMENT				12345u
#define PRECISE_TEST_SPREAD					4096u

typedef struct PreciseTest PreciseTest;

typedef struct PreciseClock {

	EventPrecise precise;

	PreciseTest *test;
	unsigned int id;

	unsigned int expirations;
	u64 expired_at;

} PreciseClock;

struct PreciseTest {

	EventLoop *loop;

	PreciseClock clocks[PRECISE_TEST_MANY];

	// the ids of the clocks that expired, in their order
	unsigned int order[PRECISE_TEST_MANY];
	unsigned int count;

	// the deadline of the last one that expired
	u64 last;
	bool sorted;

	// what the method of a clock does when it expires
	void (*action) (PreciseClock *clock, const u64 now);

};

static PreciseTest precise_test;

static u64 precise_test_time = 0;

static u64 precise_test_clock (void) {

	return precise_test_time;

}

static void precise_test_expired (EventPrecise *precise, const u64 now) {

	PreciseClock *clock = (PreciseClock *) precise->owner;
	PreciseTest *test = clock->test;

	// it is not armed when it is told, and never before its deadline
	test_check_unsigned_eq (precise->position, 0, NULL);
	test_check_true (now >= precise->deadline);

	if (precise->deadline < test->last) test->sorted = false;
	test->last = precise->deadline;

	clock->expirations += 1;
	clock->expired_at = now;

	if (test->count < PRECISE_TEST_MANY) test->order[test->count] = clock->id;
	test->count += 1;

	if (test->action) test->action (clock, now);

}

// io_uring is not available where its system calls are not allowed: its tests are skipped there, unless the
// backend of the tests was asked to be that one
static bool precise_test_start (const CerverEventsBackend backend, const bool own_clock) {

	PreciseTest *test = &precise_test;

	(void) memset (test, 0, sizeof (PreciseTest));

	test->sorted = true;

	test->loop = event_loop_create_alone (backend);

	if (!test->loop && (backend == CERVER_EVENTS_BACKEND_URING) && !test_backend_is (TEST_BACKEND_URING)) {
		(void) printf ("\nio_uring is not available, a test of the precise clocks with it is skipped\n");
	}

	else {
		test_check_ptr (test->loop);
	}

	for (unsigned int idx = 0; idx < PRECISE_TEST_MANY; idx++) {
		PreciseClock *clock = &test->clocks[idx];

		clock->precise.owner = clock;
		clock->precise.expired = precise_test_expired;
		clock->test = test;
		clock->id = idx;
	}

	if (test->loop && own_clock) {
		precise_test_time = event_clock_nanoseconds () + PRECISE_TEST_FAR;

		event_loop_set_precise_clock (test->loop, precise_test_clock);
	}

	return test->loop != NULL;

}

static void precise_test_end (void) {

	event_loop_delete (precise_test.loop);

}

// the deadline of a clock of a test with its own clock, in units from its start
static void precise_test_set (const unsigned int idx, const u64 units) {

	PreciseTest *test = &precise_test;

	test_check_unsigned_eq (
		event_loop_precise_set (test->loop, &test->clocks[idx].precise, precise_test_time + (units * PRECISE_TEST_UNIT)),
		0, NULL
	);

}

static void precise_test_step (const u64 units) {

	precise_test_time += units * PRECISE_TEST_UNIT;

	test_check_int_gt (event_loop_step (precise_test.loop, PRECISE_TEST_LOOK), -1);

}

// the clocks expire in the order of their deadlines, each one once, at its deadline or after it and never before
static void test_precise_order (const CerverEventsBackend backend) {

	static const u64 deadlines[PRECISE_TEST_CLOCKS] = { 40, 10, 50, 20, 30 };
	static const unsigned int order[PRECISE_TEST_CLOCKS] = { 1, 3, 4, 0, 2 };

	PreciseTest *test = &precise_test;

	if (precise_test_start (backend, true)) {
		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) precise_test_set (idx, deadlines[idx]);

		test_check_unsigned_eq (event_loop_precise_armed (test->loop), PRECISE_TEST_CLOCKS, NULL);

		// before the first deadline
		precise_test_step (9);
		test_check_unsigned_eq (test->count, 0, NULL);

		// at it
		precise_test_step (1);
		test_check_unsigned_eq (test->count, 1, NULL);
		test_check_unsigned_eq (test->order[0], 1, NULL);
		test_check_true (test->clocks[1].expired_at == precise_test_time);

		// the loop comes back late: the ones that are due expire together, in their order
		precise_test_step (25);
		test_check_unsigned_eq (test->count, 3, NULL);

		precise_test_step (100);
		test_check_unsigned_eq (test->count, PRECISE_TEST_CLOCKS, NULL);

		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) {
			test_check_unsigned_eq (test->order[idx], order[idx], NULL);
			test_check_unsigned_eq (test->clocks[idx].expirations, 1, NULL);
		}

		test_check_true (test->sorted);
		test_check_unsigned_eq (event_loop_precise_armed (test->loop), 0, NULL);

		// nothing is left to expire
		precise_test_step (100);
		test_check_unsigned_eq (test->count, PRECISE_TEST_CLOCKS, NULL);

		precise_test_end ();
	}

}

// a clock that is not armed is cleared without touching any other one; one that is armed leaves the others in
// their order
static void test_precise_clear (const CerverEventsBackend backend) {

	PreciseTest *test = &precise_test;

	if (precise_test_start (backend, true)) {
		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) precise_test_set (idx, 10 * (idx + 1));

		u32 positions[PRECISE_TEST_CLOCKS];
		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) positions[idx] = test->clocks[idx].precise.position;

		// one that was never armed
		event_loop_precise_clear (test->loop, &test->clocks[PRECISE_TEST_CLOCKS].precise);

		test_check_unsigned_eq (event_loop_precise_armed (test->loop), PRECISE_TEST_CLOCKS, NULL);
		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) {
			test_check_unsigned_eq (test->clocks[idx].precise.position, positions[idx], NULL);
		}

		// the first one, one in the middle and the last one
		event_loop_precise_clear (test->loop, &test->clocks[0].precise);
		event_loop_precise_clear (test->loop, &test->clocks[2].precise);
		event_loop_precise_clear (test->loop, &test->clocks[4].precise);

		// twice is the same as once
		event_loop_precise_clear (test->loop, &test->clocks[2].precise);

		test_check_unsigned_eq (event_loop_precise_armed (test->loop), 2, NULL);
		test_check_unsigned_eq (test->clocks[2].precise.position, 0, NULL);

		precise_test_step (100);

		test_check_unsigned_eq (test->count, 2, NULL);
		test_check_unsigned_eq (test->order[0], 1, NULL);
		test_check_unsigned_eq (test->order[1], 3, NULL);

		// one that was cleared is armed again
		precise_test_set (2, 5);
		precise_test_step (5);
		test_check_unsigned_eq (test->count, 3, NULL);
		test_check_unsigned_eq (test->order[2], 2, NULL);

		precise_test_end ();
	}

}

// arms itself again with a deadline that already passed
static void precise_action_again (PreciseClock *clock, const u64 now) {

	test_check_unsigned_eq (event_loop_precise_set (clock->test->loop, &clock->precise, now), 0, NULL);

}

// only the first clock arms itself again, with the oldest deadline that there is
static void precise_action_first_again (PreciseClock *clock, const u64 now) {

	(void) now;

	if (clock->id == 0) {
		test_check_unsigned_eq (event_loop_precise_set (clock->test->loop, &clock->precise, 0), 0, NULL);
	}

}

// the first clock clears the second one, that is due too, and arms the fourth one
static void precise_action_others (PreciseClock *clock, const u64 now) {

	PreciseTest *test = clock->test;

	if (clock->id == 0) {
		event_loop_precise_clear (test->loop, &test->clocks[1].precise);

		test_check_unsigned_eq (
			event_loop_precise_set (test->loop, &test->clocks[3].precise, now + PRECISE_TEST_UNIT), 0, NULL
		);
	}

}

// a clock can arm itself again when it expires, and it can clear and arm the others
static void test_precise_self (const CerverEventsBackend backend) {

	PreciseTest *test = &precise_test;

	if (precise_test_start (backend, true)) {
		test->action = precise_action_again;

		precise_test_set (0, 10);
		precise_test_set (1, 10);

		// each one expires once for each step: one that is always due does not keep the loop
		precise_test_step (10);
		test_check_unsigned_eq (test->count, 2, NULL);
		test_check_unsigned_eq (event_loop_precise_armed (test->loop), 2, NULL);

		// the deadline that passed was taken as right after that time: at the same time it is not due
		test_check_true (test->clocks[0].precise.deadline > precise_test_time);
		precise_test_step (0);
		test_check_unsigned_eq (test->count, 2, NULL);

		precise_test_step (1);
		test_check_unsigned_eq (test->count, 4, NULL);
		test_check_unsigned_eq (test->clocks[0].expirations, 2, NULL);
		test_check_unsigned_eq (test->clocks[1].expirations, 2, NULL);

		// a clock clears itself by not arming itself again
		test->action = NULL;
		precise_test_step (1);
		test_check_unsigned_eq (test->count, 6, NULL);
		test_check_unsigned_eq (event_loop_precise_armed (test->loop), 0, NULL);

		precise_test_end ();
	}

	// one that is always due among others that are not: it expires once for each step, not once for each clock
	// that is armed; and it does not take the turn of one that becomes due later
	if (precise_test_start (backend, true)) {
		test->action = precise_action_first_again;

		precise_test_set (0, 10);
		precise_test_set (1, 1000);
		precise_test_set (2, 1000);
		precise_test_set (3, 20);

		precise_test_step (10);
		test_check_unsigned_eq (test->clocks[0].expirations, 1, NULL);
		test_check_unsigned_eq (test->count, 1, NULL);

		precise_test_step (10);
		test_check_unsigned_eq (test->clocks[0].expirations, 2, NULL);
		test_check_unsigned_eq (test->clocks[3].expirations, 1, NULL);
		test_check_unsigned_eq (test->count, 3, NULL);

		precise_test_step (1);
		test_check_unsigned_eq (test->clocks[0].expirations, 3, NULL);
		test_check_unsigned_eq (test->count, 4, NULL);

		precise_test_end ();
	}

	if (precise_test_start (backend, true)) {
		test->action = precise_action_others;

		precise_test_set (0, 10);
		precise_test_set (1, 10);
		precise_test_set (2, 10);

		precise_test_step (10);

		// the one that was cleared by the first did not expire, though it was due
		test_check_unsigned_eq (test->clocks[0].expirations, 1, NULL);
		test_check_unsigned_eq (test->clocks[1].expirations, 0, NULL);
		test_check_unsigned_eq (test->clocks[2].expirations, 1, NULL);
		test_check_unsigned_eq (test->clocks[3].expirations, 0, NULL);
		test_check_unsigned_eq (event_loop_precise_armed (test->loop), 1, NULL);

		precise_test_step (1);
		test_check_unsigned_eq (test->clocks[3].expirations, 1, NULL);

		precise_test_end ();
	}

}

// the kernel is told of the first deadline only: moving any other clock makes no system call, and many changes
// of the first one in a step are one
static void test_precise_move (const CerverEventsBackend backend) {

	PreciseTest *test = &precise_test;

	if (precise_test_start (backend, true)) {
		test_check_unsigned_eq (event_loop_precise_arms (test->loop), 0, NULL);

		precise_test_set (0, 100);
		precise_test_set (1, 200);
		precise_test_set (2, 300);

		// nothing is told before the wait of the loop
		test_check_unsigned_eq (event_loop_precise_arms (test->loop), 0, NULL);

		precise_test_step (0);
		test_check_unsigned_eq (event_loop_precise_arms (test->loop), 1, NULL);

		// the ones that are not the first, as many times as they want
		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) {
			precise_test_set (1, 150 + idx);
			precise_test_set (2, 400 - idx);
			precise_test_step (0);
		}

		test_check_unsigned_eq (event_loop_precise_arms (test->loop), 1, NULL);

		// the first one, many times in one step
		precise_test_set (0, 90);
		precise_test_set (0, 80);
		precise_test_set (0, 70);
		precise_test_step (0);
		test_check_unsigned_eq (event_loop_precise_arms (test->loop), 2, NULL);

		// moved away and back before the wait: the kernel already has that deadline
		precise_test_set (0, 60);
		precise_test_set (0, 70);
		precise_test_step (0);
		test_check_unsigned_eq (event_loop_precise_arms (test->loop), 2, NULL);

		// another one becomes the first
		precise_test_set (2, 10);
		precise_test_step (0);
		test_check_unsigned_eq (event_loop_precise_arms (test->loop), 3, NULL);

		// without clocks the timer of the kernel is cleared
		for (unsigned int idx = 0; idx < 3; idx++) event_loop_precise_clear (test->loop, &test->clocks[idx].precise);
		precise_test_step (0);
		test_check_unsigned_eq (event_loop_precise_arms (test->loop), 4, NULL);

		precise_test_step (1000);
		test_check_unsigned_eq (test->count, 0, NULL);

		precise_test_end ();
	}

}

// many clocks: the heap grows, and they still expire in the order of their deadlines after some of them are
// moved and cleared
static void test_precise_many (const CerverEventsBackend backend) {

	PreciseTest *test = &precise_test;

	if (precise_test_start (backend, true)) {
		unsigned int value = PRECISE_TEST_SEED;

		for (unsigned int idx = 0; idx < PRECISE_TEST_MANY; idx++) {
			value = (value * PRECISE_TEST_MULTIPLIER) + PRECISE_TEST_INCREMENT;

			precise_test_set (idx, 1 + ((value >> 8) % PRECISE_TEST_SPREAD));
		}

		// one of each three is moved, one of each seven is cleared
		unsigned int cleared = 0;
		for (unsigned int idx = 0; idx < PRECISE_TEST_MANY; idx++) {
			value = (value * PRECISE_TEST_MULTIPLIER) + PRECISE_TEST_INCREMENT;

			if (!(idx % 7)) {
				event_loop_precise_clear (test->loop, &test->clocks[idx].precise);
				cleared += 1;
			}

			else if (!(idx % 3)) {
				precise_test_set (idx, 1 + ((value >> 8) % PRECISE_TEST_SPREAD));
			}
		}

		test_check_unsigned_eq (event_loop_precise_armed (test->loop), PRECISE_TEST_MANY - cleared, NULL);

		// some of them first, then the others
		precise_test_step (PRECISE_TEST_SPREAD / 2);
		test_check_true (test->count > 0);
		test_check_true (test->count < (PRECISE_TEST_MANY - cleared));

		precise_test_step (PRECISE_TEST_SPREAD);
		test_check_unsigned_eq (test->count, PRECISE_TEST_MANY - cleared, NULL);
		test_check_true (test->sorted);
		test_check_unsigned_eq (event_loop_precise_armed (test->loop), 0, NULL);

		for (unsigned int idx = 0; idx < PRECISE_TEST_MANY; idx++) {
			test_check_unsigned_eq (test->clocks[idx].expirations, (idx % 7) ? 1 : 0, NULL);
		}

		precise_test_end ();
	}

}

// with the clock of the machine: the timer of the kernel wakes a loop that waits much longer than the deadline
static void test_precise_real (const CerverEventsBackend backend) {

	PreciseTest *test = &precise_test;

	if (precise_test_start (backend, false)) {
		const u64 start = event_clock_nanoseconds ();
		const u64 deadline = start + PRECISE_TEST_REAL_DELAY;

		test_check_unsigned_eq (event_loop_precise_set (test->loop, &test->clocks[0].precise, deadline), 0, NULL);

		for (unsigned int step = 0; (step < PRECISE_TEST_REAL_STEPS) && !test->count; step++) {
			test_check_int_gt (event_loop_step (test->loop, PRECISE_TEST_REAL_WAIT), -1);
		}

		test_check_unsigned_eq (test->count, 1, NULL);
		test_check_true (test->clocks[0].expired_at >= deadline);

		// it did not wait for the timeout of its step
		test_check_true (
			(event_clock_nanoseconds () - start) < ((u64) PRECISE_TEST_REAL_WAIT * PRECISE_TEST_NANOSECONDS_PER_MS)
		);

		// a deadline that already passed expires in the next step
		test_check_unsigned_eq (event_loop_precise_set (test->loop, &test->clocks[1].precise, start), 0, NULL);
		test_check_int_gt (event_loop_step (test->loop, PRECISE_TEST_REAL_WAIT), -1);
		test_check_unsigned_eq (test->count, 2, NULL);

		// and the deadline 0, that the timer of the kernel takes as none: the clock is armed, it is first in
		// its heap and it expires in the next step too
		test_check_unsigned_eq (
			event_loop_precise_set (test->loop, &test->clocks[3].precise, start + PRECISE_TEST_FAR), 0, NULL
		);
		test_check_unsigned_eq (event_loop_precise_set (test->loop, &test->clocks[2].precise, 0), 0, NULL);
		test_check_unsigned_eq (test->clocks[2].precise.position, EVENT_PRECISE_FIRST, NULL);

		const u64 before = event_clock_nanoseconds ();
		test_check_int_gt (event_loop_step (test->loop, PRECISE_TEST_REAL_WAIT), -1);
		test_check_unsigned_eq (test->count, 3, NULL);
		test_check_unsigned_eq (test->order[2], 2, NULL);
		test_check_true (
			(event_clock_nanoseconds () - before) < ((u64) PRECISE_TEST_REAL_WAIT * PRECISE_TEST_NANOSECONDS_PER_MS)
		);

		// the one that is left does not keep the loop awake: a step sleeps its wait, the first one or one of
		// the next ones when something else of the kernel interrupted it
		bool slept = false;
		for (unsigned int step = 0; (step < PRECISE_TEST_REAL_STEPS) && !slept; step++) {
			const u64 asleep = event_clock_nanoseconds ();

			test_check_int_gt (event_loop_step (test->loop, PRECISE_TEST_SLEEP), -1);

			slept = (event_clock_nanoseconds () - asleep)
				>= ((u64) PRECISE_TEST_SLEEP_LEAST * PRECISE_TEST_NANOSECONDS_PER_MS);
		}

		test_check_true (slept);
		test_check_unsigned_eq (test->count, 3, NULL);

		event_loop_precise_clear (test->loop, &test->clocks[3].precise);

		precise_test_end ();
	}

}

// a loop that ends with clocks that are armed, and with its timer in its backend, ends: it does not wait for
// them, and no clock is armed after it
static void test_precise_end (const CerverEventsBackend backend) {

	PreciseTest *test = &precise_test;

	if (precise_test_start (backend, true)) {
		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) precise_test_set (idx, 10 * (idx + 1));

		// its backend has the operation of its timer
		precise_test_step (0);

		event_loop_finish (test->loop);

		// the step that ends its clocks: the ones that were left armed are not armed anymore
		precise_test_step (0);

		test_check_unsigned_eq (event_loop_precise_armed (test->loop), 0, NULL);
		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) {
			test_check_unsigned_eq (test->clocks[idx].precise.position, 0, NULL);
		}

		// and none of them expires in the steps that the loop still takes, with their deadlines long passed
		precise_test_step (1000);

		// clearing one of them is still nothing
		event_loop_precise_clear (test->loop, &test->clocks[0].precise);

		event_loop_run (test->loop);

		test_check_unsigned_eq (test->count, 0, NULL);

		// the loop ended after its backend let go of its timer: nothing of it is left in the kernel
		test_check_unsigned_eq (test->loop->precise.handle.operations, EVENT_OPERATION_NONE, NULL);

		test_check_unsigned_eq (
			event_loop_precise_set (test->loop, &test->clocks[PRECISE_TEST_CLOCKS].precise, precise_test_time), 1, NULL
		);
		test_check_unsigned_eq (test->clocks[PRECISE_TEST_CLOCKS].precise.position, 0, NULL);

		precise_test_end ();
	}

	// told to end with its timer in its backend, and run until it ends: it does not end before its backend let
	// go of the timer
	if (precise_test_start (backend, true)) {
		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) precise_test_set (idx, 10 * (idx + 1));

		precise_test_step (0);

		test_check_true ((test->loop->precise.handle.operations & EVENT_OPERATION_READABLE) != 0);

		event_loop_finish (test->loop);
		event_loop_run (test->loop);

		test_check_unsigned_eq (test->loop->precise.handle.operations, EVENT_OPERATION_NONE, NULL);
		test_check_unsigned_eq (test->count, 0, NULL);

		precise_test_end ();
	}

	// one that never had a clock, and one that is deleted without ending
	if (precise_test_start (backend, true)) {
		event_loop_finish (test->loop);
		event_loop_run (test->loop);

		precise_test_end ();
	}

	if (precise_test_start (backend, true)) {
		for (unsigned int idx = 0; idx < PRECISE_TEST_CLOCKS; idx++) precise_test_set (idx, 10 * (idx + 1));

		precise_test_end ();
	}

}

static void precise_tests_backend (const CerverEventsBackend backend) {

	test_precise_order (backend);
	test_precise_clear (backend);
	test_precise_self (backend);
	test_precise_move (backend);
	test_precise_many (backend);
	test_precise_real (backend);
	test_precise_end (backend);

}

void events_tests_precise (void) {

	(void) printf ("\nTesting PRECISE...\n");

	if (!test_backend_is (TEST_BACKEND_EPOLL)) precise_tests_backend (CERVER_EVENTS_BACKEND_URING);

	if (!test_backend_is (TEST_BACKEND_URING)) precise_tests_backend (CERVER_EVENTS_BACKEND_EPOLL);

	(void) printf ("Done!\n");

}
