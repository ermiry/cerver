#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include <cerver/types/types.h>

#include <cerver/threads/thpool.h>

#include "cerver/events/internal.h"

#include "../test.h"
#include "events.h"

// a pool of one thread with the smallest queue: its thread is held, so what is taken after it waits
#define DISPATCH_THREADS				1
#define DISPATCH_QUEUE					2

// the works that are tried against a pool that is full: more than its thread and its queue take
#define DISPATCH_FULL_WORKS				8

// the seconds of a drain that does not run what waits
#define DISPATCH_DRAIN_SECONDS			1

// what the works of an owner did
typedef struct DispatchOwner {

	unsigned int worked;
	unsigned int dropped;

	// the thread of the work that was dropped last
	pthread_t dropper;

	// a work waits here until the test lets it go
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	bool held;
	unsigned int holding;

} DispatchOwner;

static void dispatch_owner_init (DispatchOwner *owner, const bool held) {

	(void) memset (owner, 0, sizeof (DispatchOwner));

	(void) pthread_mutex_init (&owner->mutex, NULL);
	(void) pthread_cond_init (&owner->cond, NULL);

	owner->held = held;

}

static void dispatch_owner_end (DispatchOwner *owner) {

	(void) pthread_cond_destroy (&owner->cond);
	(void) pthread_mutex_destroy (&owner->mutex);

}

static void dispatch_owner_release (DispatchOwner *owner) {

	(void) pthread_mutex_lock (&owner->mutex);

	owner->held = false;

	(void) pthread_cond_broadcast (&owner->cond);

	(void) pthread_mutex_unlock (&owner->mutex);

}

static void dispatch_work (void *owner_ptr) {

	DispatchOwner *owner = (DispatchOwner *) owner_ptr;

	(void) pthread_mutex_lock (&owner->mutex);

	test_counter_add (&owner->holding);

	while (owner->held) (void) pthread_cond_wait (&owner->cond, &owner->mutex);

	(void) pthread_mutex_unlock (&owner->mutex);

	test_counter_add (&owner->worked);

}

static void dispatch_dropped (void *owner_ptr) {

	DispatchOwner *owner = (DispatchOwner *) owner_ptr;

	owner->dropper = pthread_self ();

	test_counter_add (&owner->dropped);

}

static Thpool *dispatch_thpool (void) {

	Thpool *thpool = thpool_create (DISPATCH_THREADS);
	test_check_ptr (thpool);
	test_check_unsigned_eq (thpool_set_queue_size (thpool, DISPATCH_QUEUE), 0, NULL);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	return thpool;

}

// the work of an owner is taken without waiting and runs once, in a thread of the pool
static void test_dispatch_owner_taken (void) {

	Thpool *thpool = dispatch_thpool ();

	EventDispatcher dispatcher;
	(void) memset (&dispatcher, 0, sizeof (EventDispatcher));
	event_dispatcher_thpool (&dispatcher, thpool);

	test_check_ptr (dispatcher.submit_owner);
	test_check_false (dispatcher.in_loop);

	DispatchOwner owner;
	dispatch_owner_init (&owner, false);

	test_check_unsigned_eq (dispatcher.submit_owner (&dispatcher, &owner, dispatch_work, dispatch_dropped), 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&owner.worked, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), 0, NULL);

	thpool_destroy (thpool);

	dispatch_owner_end (&owner);

}

// a pool that is full takes no more: the work that has no place is told to nobody, neither as run nor as
// dropped, and every one that was taken runs once when the pool goes on. Many works of the same owner are
// taken at the same time
static void test_dispatch_owner_full (void) {

	Thpool *thpool = dispatch_thpool ();

	EventDispatcher dispatcher;
	(void) memset (&dispatcher, 0, sizeof (EventDispatcher));
	event_dispatcher_thpool (&dispatcher, thpool);

	DispatchOwner owner;
	dispatch_owner_init (&owner, true);

	// the thread of the pool has the first work before the others are given
	test_check_unsigned_eq (dispatcher.submit_owner (&dispatcher, &owner, dispatch_work, dispatch_dropped), 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&owner.holding, 1, TEST_WAIT_SECONDS), 1, NULL);

	unsigned int taken = 1;
	unsigned int refused = 0;
	for (unsigned int i = 0; i < DISPATCH_FULL_WORKS; i++) {
		if (dispatcher.submit_owner (&dispatcher, &owner, dispatch_work, dispatch_dropped)) refused += 1;
		else taken += 1;
	}

	test_check (taken > 1, "the queue of the pool took no work of an owner that already had one");
	test_check (refused >= 1, "the pool was never full");
	test_check_true (dispatcher.is_full (&dispatcher));

	// the ones without a place were not run and were not dropped
	test_check_unsigned_eq (__atomic_load_n (&owner.worked, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), 0, NULL);

	dispatch_owner_release (&owner);

	test_check_unsigned_eq (test_wait_counter (&owner.worked, taken, TEST_WAIT_SECONDS), taken, NULL);
	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), 0, NULL);

	thpool_destroy (thpool);

	dispatch_owner_end (&owner);

}

// a pool that is drained without running what waits drops it: each work that waited is told as dropped, once,
// in the thread that drains; the one that already ran is not; and nothing is taken after the drain
static void test_dispatch_owner_drained (void) {

	Thpool *thpool = dispatch_thpool ();

	EventDispatcher dispatcher;
	(void) memset (&dispatcher, 0, sizeof (EventDispatcher));
	event_dispatcher_thpool (&dispatcher, thpool);

	DispatchOwner owner;
	dispatch_owner_init (&owner, true);

	test_check_unsigned_eq (dispatcher.submit_owner (&dispatcher, &owner, dispatch_work, dispatch_dropped), 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&owner.holding, 1, TEST_WAIT_SECONDS), 1, NULL);

	unsigned int waiting = 0;
	for (unsigned int i = 0; i < DISPATCH_QUEUE; i++) {
		if (!dispatcher.submit_owner (&dispatcher, &owner, dispatch_work, dispatch_dropped)) waiting += 1;
	}

	test_check (waiting >= 1, "no work waited in the queue of the pool");

	// the thread of the pool still has its work: the drain ends with its time, after it dropped what waited
	test_check_unsigned_eq (thpool_drain (thpool, false, DISPATCH_DRAIN_SECONDS), 1, NULL);

	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), waiting, NULL);
	test_check (pthread_equal (owner.dropper, pthread_self ()), "the works were not dropped by the thread that drains");
	test_check_unsigned_eq (__atomic_load_n (&owner.worked, __ATOMIC_SEQ_CST), 0, NULL);

	// a pool that was drained takes nothing, and tells nothing of it
	test_check_unsigned_eq (dispatcher.submit_owner (&dispatcher, &owner, dispatch_work, dispatch_dropped), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), waiting, NULL);

	dispatch_owner_release (&owner);

	// the work that the thread had ends as one that ran
	test_check_unsigned_eq (test_wait_counter (&owner.worked, 1, TEST_WAIT_SECONDS), 1, NULL);

	thpool_destroy (thpool);

	test_check_unsigned_eq (__atomic_load_n (&owner.worked, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), waiting, NULL);

	dispatch_owner_end (&owner);

}

// the works of an owner that wait behind the one that the thread of the pool holds; returns how many
static unsigned int dispatch_owner_queue (EventDispatcher *dispatcher, DispatchOwner *owner) {

	test_check_unsigned_eq (dispatcher->submit_owner (dispatcher, owner, dispatch_work, dispatch_dropped), 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&owner->holding, 1, TEST_WAIT_SECONDS), 1, NULL);

	unsigned int waiting = 0;
	for (unsigned int i = 0; i < DISPATCH_QUEUE; i++) {
		if (!dispatcher->submit_owner (dispatcher, owner, dispatch_work, dispatch_dropped)) waiting += 1;
	}

	test_check (waiting >= 1, "no work waited in the queue of the pool");

	return waiting;

}

// a drain that runs what waits, with a deadline that already passed, has no time to run it: the works that
// waited are dropped, once, in the thread that drains, and the drain does not wait for the one that runs
static void test_dispatch_owner_drained_late (void) {

	Thpool *thpool = dispatch_thpool ();

	EventDispatcher dispatcher;
	(void) memset (&dispatcher, 0, sizeof (EventDispatcher));
	event_dispatcher_thpool (&dispatcher, thpool);

	DispatchOwner owner;
	dispatch_owner_init (&owner, true);

	const unsigned int waiting = dispatch_owner_queue (&dispatcher, &owner);

	struct timespec passed = { 0, 0 };
	test_check_int_eq (clock_gettime (CLOCK_MONOTONIC, &passed), 0, NULL);

	test_check_unsigned_eq (thpool_drain_until (thpool, true, &passed), 1, NULL);

	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), waiting, NULL);
	test_check (pthread_equal (owner.dropper, pthread_self ()), "the works were not dropped by the thread that drains");
	test_check_unsigned_eq (__atomic_load_n (&owner.worked, __ATOMIC_SEQ_CST), 0, NULL);

	test_check_unsigned_eq (dispatcher.submit_owner (&dispatcher, &owner, dispatch_work, dispatch_dropped), 1, NULL);

	dispatch_owner_release (&owner);

	test_check_unsigned_eq (test_wait_counter (&owner.worked, 1, TEST_WAIT_SECONDS), 1, NULL);

	thpool_destroy (thpool);

	test_check_unsigned_eq (__atomic_load_n (&owner.worked, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), waiting, NULL);

	dispatch_owner_end (&owner);

}

// what lets the work that a thread holds go when the works that waited were dropped
typedef struct DispatchReleaser {

	DispatchOwner *owner;
	unsigned int waiting;

} DispatchReleaser;

static void *dispatch_releaser_thread (void *releaser_ptr) {

	const DispatchReleaser *releaser = (const DispatchReleaser *) releaser_ptr;

	(void) test_wait_counter (&releaser->owner->dropped, releaser->waiting, TEST_WAIT_SECONDS);

	dispatch_owner_release (releaser->owner);

	return NULL;

}

// a pool that is destroyed with works in its queue drops them, once, in the thread that destroys it, and it
// waits for the one that runs
static void test_dispatch_owner_destroyed (void) {

	Thpool *thpool = dispatch_thpool ();

	EventDispatcher dispatcher;
	(void) memset (&dispatcher, 0, sizeof (EventDispatcher));
	event_dispatcher_thpool (&dispatcher, thpool);

	DispatchOwner owner;
	dispatch_owner_init (&owner, true);

	DispatchReleaser releaser = { &owner, dispatch_owner_queue (&dispatcher, &owner) };

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, dispatch_releaser_thread, &releaser), 0, NULL);

	thpool_destroy (thpool);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), releaser.waiting, NULL);
	test_check (pthread_equal (owner.dropper, pthread_self ()), "the works were not dropped by the thread that destroys");
	test_check_unsigned_eq (__atomic_load_n (&owner.worked, __ATOMIC_SEQ_CST), 1, NULL);

	dispatch_owner_end (&owner);

}

// the dispatcher of a loop that runs its own jobs runs the work of an owner inside the submit
static void test_dispatch_owner_inline (void) {

	EventDispatcher dispatcher;
	(void) memset (&dispatcher, 0, sizeof (EventDispatcher));
	event_dispatcher_inline (&dispatcher);

	test_check_ptr (dispatcher.submit_owner);
	test_check_true (dispatcher.in_loop);

	DispatchOwner owner;
	dispatch_owner_init (&owner, false);

	test_check_unsigned_eq (dispatcher.submit_owner (&dispatcher, &owner, dispatch_work, dispatch_dropped), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&owner.worked, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&owner.dropped, __ATOMIC_SEQ_CST), 0, NULL);

	dispatch_owner_end (&owner);

}

void events_tests_dispatch (void) {

	(void) printf ("Testing EVENTS dispatch...\n");

	test_run (test_dispatch_owner_taken);
	test_run (test_dispatch_owner_full);
	test_run (test_dispatch_owner_drained);
	test_run (test_dispatch_owner_drained_late);
	test_run (test_dispatch_owner_destroyed);
	test_run (test_dispatch_owner_inline);

	(void) printf ("Done!\n");

}
