#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <cerver/core/cerver.h>

#include "cerver/events/internal.h"

#include "../test.h"
#include "../wait.h"
#include "events.h"

// what is given to a loop and is not a connection: the tasks of other threads and the jobs that wait for a place

#define LOOP_TEST_ITEMS					4
#define LOOP_TEST_THREADS				4
#define LOOP_TEST_PUSHES				(1 << 10)

typedef struct LoopTestItem {

	EventTask task;
	EventWaiter waiter;
	unsigned int id;

	// the task was given and did not run
	unsigned int pushed;
	unsigned int runs;

} LoopTestItem;

static Cerver *loop_test_cerver = NULL;
static EventDispatcher loop_test_dispatcher;
static EventLoop *loop_test_loop = NULL;

// the places of the dispatcher, and the jobs that did not find the one that it told
static unsigned int loop_test_places = 0;
static unsigned int loop_test_stolen = 0;

// the items in the order in which they ran
static unsigned int loop_test_order[LOOP_TEST_ITEMS];
static unsigned int loop_test_count = 0;

static bool loop_test_was_current = false;

static bool loop_test_is_full (const EventDispatcher *dispatcher) {

	(void) dispatcher;

	return !loop_test_places;

}

static void loop_test_ran (const LoopTestItem *item) {

	test_check (loop_test_count < LOOP_TEST_ITEMS, "more items ran than the ones of the test");
	loop_test_order[loop_test_count] = item->id;
	loop_test_count += 1;

}

static unsigned int loop_test_submit (EventWaiter *waiter) {

	unsigned int retval = 0;

	loop_test_places -= 1;

	test_check_false (waiter->waiting);

	// another loop took the place first
	if (loop_test_stolen) {
		loop_test_stolen -= 1;
		retval = 1;
	}

	else loop_test_ran ((const LoopTestItem *) waiter->owner);

	return retval;

}

static void loop_test_run (EventTask *task) {

	loop_test_was_current = event_loop_is_current (loop_test_loop);

	loop_test_ran ((const LoopTestItem *) task->owner);

}

static void loop_test_items (LoopTestItem *items) {

	(void) memset (items, 0, LOOP_TEST_ITEMS * sizeof (LoopTestItem));

	for (unsigned int index = 0; index < LOOP_TEST_ITEMS; index++) {
		items[index].id = index;
		items[index].task.owner = &items[index];
		items[index].task.run = loop_test_run;
		items[index].waiter.owner = &items[index];
		items[index].waiter.submit = loop_test_submit;
	}

}

static void loop_test_start (void) {

	loop_test_cerver = cerver_create (CERVER_TYPE_CUSTOM, "loop-cerver", 7802, PROTOCOL_TCP, false, 2);
	test_check_ptr (loop_test_cerver);

	event_dispatcher_inline (&loop_test_dispatcher);
	loop_test_dispatcher.is_full = loop_test_is_full;

	loop_test_loop = event_loop_create (loop_test_cerver, &loop_test_dispatcher);
	test_check_ptr (loop_test_loop);

	loop_test_places = 0;
	loop_test_stolen = 0;
	loop_test_count = 0;

}

static void loop_test_end (void) {

	event_loop_delete (loop_test_loop);
	loop_test_loop = NULL;

	cerver_delete (loop_test_cerver);
	loop_test_cerver = NULL;

}

static void test_loop_tasks_order (void) {

	loop_test_start ();

	LoopTestItem items[LOOP_TEST_ITEMS];
	loop_test_items (items);

	loop_test_was_current = false;
	for (unsigned int index = 0; index < LOOP_TEST_ITEMS; index++) event_loop_task_push (loop_test_loop, &items[index].task);
	test_check_unsigned_eq (loop_test_count, 0, "a task ran in the thread that gave it");

	test_check_int_eq (event_loop_step (loop_test_loop, EVENT_POLLER_WAIT_FOREVER), LOOP_TEST_ITEMS, NULL);
	for (unsigned int index = 0; index < LOOP_TEST_ITEMS; index++) test_check_unsigned_eq (loop_test_order[index], index, NULL);

	test_check (loop_test_was_current, "the step of the loop is not the current one");
	test_check_false (event_loop_is_current (loop_test_loop));
	test_check_false (event_loop_is_current (NULL));

	test_check_int_eq (event_loop_step (loop_test_loop, 0), 0, "a task ran twice");

	loop_test_end ();

}

static void loop_test_run_again (EventTask *task) {

	((LoopTestItem *) task->owner)->runs += 1;

	event_loop_task_push (loop_test_loop, task);

}

// a task that is always given again runs once in each step
static void test_loop_tasks_again (void) {

	loop_test_start ();

	LoopTestItem items[LOOP_TEST_ITEMS];
	loop_test_items (items);
	items[0].task.run = loop_test_run_again;

	event_loop_task_push (loop_test_loop, &items[0].task);

	for (unsigned int step = 1; step <= LOOP_TEST_ITEMS; step++) {
		test_check_int_eq (event_loop_step (loop_test_loop, EVENT_POLLER_WAIT_FOREVER), 1, NULL);
		test_check_unsigned_eq (items[0].runs, step, NULL);
	}

	loop_test_end ();

}

static void loop_test_run_pushed (EventTask *task) {

	LoopTestItem *item = (LoopTestItem *) task->owner;

	item->runs += 1;
	__atomic_store_n (&item->pushed, 0, __ATOMIC_RELEASE);

}

// a thread that gives its task again once it ran: each time the loop has to wake up
static void *loop_test_pusher (void *item_ptr) {

	LoopTestItem *item = (LoopTestItem *) item_ptr;

	for (unsigned int push = 0; push < LOOP_TEST_PUSHES; push++) {
		test_wait_until_with (!__atomic_load_n (&item->pushed, __ATOMIC_ACQUIRE), (void) sched_yield ());

		__atomic_store_n (&item->pushed, 1, __ATOMIC_RELEASE);
		event_loop_task_push (loop_test_loop, &item->task);
	}

	// the loop waits without a timeout, so the last wake up is looked at from here too
	test_wait_until_with (!__atomic_load_n (&item->pushed, __ATOMIC_ACQUIRE), (void) sched_yield ());

	return NULL;

}

// no wake up is lost: a loop that waits without a timeout runs every task of the other threads
static void test_loop_tasks_threads (void) {

	loop_test_start ();

	LoopTestItem items[LOOP_TEST_ITEMS];
	loop_test_items (items);

	pthread_t threads[LOOP_TEST_THREADS];
	for (unsigned int index = 0; index < LOOP_TEST_THREADS; index++) {
		items[index].task.run = loop_test_run_pushed;
		test_check_int_eq (pthread_create (&threads[index], NULL, loop_test_pusher, &items[index]), 0, NULL);
	}

	unsigned int handled = 0;
	while (handled < (LOOP_TEST_THREADS * LOOP_TEST_PUSHES)) {
		handled += (unsigned int) event_loop_step (loop_test_loop, EVENT_POLLER_WAIT_FOREVER);
	}

	for (unsigned int index = 0; index < LOOP_TEST_THREADS; index++) {
		test_check_int_eq (pthread_join (threads[index], NULL), 0, NULL);
		test_check_unsigned_eq (items[index].runs, LOOP_TEST_PUSHES, NULL);
	}

	loop_test_end ();

}

static void test_loop_waiters_order (void) {

	loop_test_start ();

	LoopTestItem items[LOOP_TEST_ITEMS];
	loop_test_items (items);

	for (unsigned int index = 0; index < LOOP_TEST_ITEMS; index++) {
		event_loop_waiter_add (loop_test_loop, &items[index].waiter);
		event_loop_waiter_add (loop_test_loop, &items[index].waiter);
	}

	test_check_unsigned_eq (event_loop_parked (loop_test_loop), LOOP_TEST_ITEMS, "a waiter was added twice");

	(void) event_loop_step (loop_test_loop, 0);
	test_check_unsigned_eq (loop_test_count, 0, "a waiter ran without a place");

	// the place of the first one goes to another loop: it keeps its turn
	loop_test_places = 1;
	loop_test_stolen = 1;
	(void) event_loop_step (loop_test_loop, 0);
	test_check_unsigned_eq (loop_test_count, 0, NULL);
	test_check_unsigned_eq (event_loop_parked (loop_test_loop), LOOP_TEST_ITEMS, NULL);

	for (unsigned int index = 0; index < LOOP_TEST_ITEMS; index++) {
		loop_test_places = 1;
		(void) event_loop_step (loop_test_loop, EVENT_POLLER_WAIT_FOREVER);

		test_check_unsigned_eq (loop_test_count, index + 1, NULL);
		test_check_unsigned_eq (loop_test_order[index], index, NULL);
	}

	test_check_unsigned_eq (event_loop_parked (loop_test_loop), 0, NULL);

	loop_test_end ();

}

// the waiters that leave, from the middle, from the end and from the start, do not break the ones that stay
static void test_loop_waiters_remove (void) {

	loop_test_start ();

	LoopTestItem items[LOOP_TEST_ITEMS];
	loop_test_items (items);

	event_loop_waiter_remove (loop_test_loop, &items[0].waiter);
	test_check_unsigned_eq (event_loop_parked (loop_test_loop), 0, NULL);

	for (unsigned int index = 0; index < LOOP_TEST_ITEMS; index++) event_loop_waiter_add (loop_test_loop, &items[index].waiter);

	event_loop_waiter_remove (loop_test_loop, &items[1].waiter);
	event_loop_waiter_remove (loop_test_loop, &items[3].waiter);
	event_loop_waiter_remove (loop_test_loop, &items[0].waiter);
	event_loop_waiter_add (loop_test_loop, &items[1].waiter);

	test_check_unsigned_eq (event_loop_parked (loop_test_loop), 2, NULL);

	loop_test_places = LOOP_TEST_ITEMS;
	(void) event_loop_step (loop_test_loop, 0);

	test_check_unsigned_eq (loop_test_count, 2, NULL);
	test_check_unsigned_eq (loop_test_order[0], 2, NULL);
	test_check_unsigned_eq (loop_test_order[1], 1, NULL);

	loop_test_end ();

}

void events_tests_loop (void) {

	(void) printf ("Testing EVENTS loop...\n");

	(void) alarm (TEST_WAIT_SECONDS * test_time_scale ());

	test_run (test_loop_tasks_order);
	test_run (test_loop_tasks_again);
	test_run (test_loop_tasks_threads);
	test_run (test_loop_waiters_order);
	test_run (test_loop_waiters_remove);

	(void) alarm (0);

	(void) printf ("Done!\n");

}
