#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __GLIBC__
#include <gnu/libc-version.h>
#endif

#include <cerver/threads/thpool.h>

#include "cerver/threads/internal.h"

#include "../fork.h"
#include "../test.h"
#include "threads.h"

// bugs that this suite pinned:
// - thpool_init busy waited for the threads, and hanged forever if one could not be created
// - thpool_is_full compared the working threads against the alive ones and ignored the queue
// - every job was a malloc and a free, and the binary semaphore merged the posts
// - thpool_destroy freed the queued jobs without running or rejecting them (leaks and open fds)
// - a thread unlocked the mutex after thpool_destroy could have destroyed it
// - the threads did not block the process signals
// coverage holes:
// - the thpool is not shared between processes

#define THPOOL_N_THREADS				4
#define THPOOL_NAME						"test-thpool"

#define THPOOL_SMALL_THREADS			2
#define THPOOL_SMALL_QUEUE				2

#define THPOOL_BURST_JOBS				16384

#define THPOOL_ROUNDED_QUEUE			100
#define THPOOL_ROUNDED_QUEUE_EXPECTED	128

#define THPOOL_DRAIN_JOBS				8
#define THPOOL_DRAIN_TIMEOUT			8
#define THPOOL_DRAIN_SHORT_TIMEOUT		1

#define THPOOL_TEST_MILLISECONDS_PER_SECOND			1000L
#define THPOOL_TEST_NANOSECONDS_PER_MILLISECOND		1000000L
#define THPOOL_TEST_NANOSECONDS_PER_SECOND			1000000000L

// less than the second that is the smallest timeout of thpool_drain ()
#define THPOOL_TEST_DEADLINE			128L
#define THPOOL_TEST_DEADLINE_MARGIN		512L

// 2^24 ns
#define THPOOL_TEST_SHORT_SLEEP			16777216L

// how many times the one that sends a notice tries to take the mutex of its thpool, and how long it waits between them
#define THPOOL_NOTICE_LOCK_TRIES		32
#define THPOOL_NOTICE_LOCK_SLEEP		1048576L

// the tests that run with one of the two ways of the notice, and the first glibc that sends it unlocked
#define THPOOL_NOTICE_VARIABLE			"CERVER_TEST_THPOOL_NOTICE"
#define THPOOL_NOTICE_GLIBC_MAJOR		2
#define THPOOL_NOTICE_GLIBC_MINOR		41

// how long the one that must wait for a notice is watched: it must not end before
#define THPOOL_NOTICE_WATCH_SLEEPS		4

// the child process that can not create its threads
#define THPOOL_FAILURE_THREADS			256
#define THPOOL_FAILURE_MEMORY_LIMIT		(64UL << 20)
#define THPOOL_FAILURE_ALARM			16

#if defined (__SANITIZE_ADDRESS__) || defined (__SANITIZE_THREAD__)
	#define THPOOL_TEST_SANITIZER
#elif defined (__has_feature)
	#if __has_feature (thread_sanitizer) || __has_feature (address_sanitizer)
		#define THPOOL_TEST_SANITIZER
	#endif
#endif

#define THPOOL_TEST_PRELOAD_VARIABLE	"LD_PRELOAD"
#define THPOOL_TEST_VALGRIND_PRELOAD	"vgpreload"

#pragma region helpers

static void thpool_test_sleep (const long nanoseconds) {

	struct timespec interval = { 0, nanoseconds };
	(void) nanosleep (&interval, NULL);

}

static unsigned int thpool_test_counter_get (unsigned int *counter) {

	return __atomic_load_n (counter, __ATOMIC_SEQ_CST);

}

static void thpool_test_counter_add (void *counter_ptr) {

	(void) __atomic_add_fetch ((unsigned int *) counter_ptr, 1, __ATOMIC_SEQ_CST);

}

// a gate that keeps the jobs working until it is opened
typedef struct ThpoolTestGate {

	pthread_mutex_t mutex;
	pthread_cond_t cond;
	bool open;

	unsigned int ran;
	unsigned int rejected;

} ThpoolTestGate;

static void thpool_test_gate_init (ThpoolTestGate *gate) {

	(void) pthread_mutex_init (&gate->mutex, NULL);
	(void) pthread_cond_init (&gate->cond, NULL);
	gate->open = false;

	gate->ran = 0;
	gate->rejected = 0;

}

static void thpool_test_gate_open (ThpoolTestGate *gate) {

	(void) pthread_mutex_lock (&gate->mutex);
	gate->open = true;
	(void) pthread_cond_broadcast (&gate->cond);
	(void) pthread_mutex_unlock (&gate->mutex);

}

static void thpool_test_gate_end (ThpoolTestGate *gate) {

	(void) pthread_mutex_destroy (&gate->mutex);
	(void) pthread_cond_destroy (&gate->cond);

}

static void thpool_test_gate_work (void *gate_ptr) {

	ThpoolTestGate *gate = (ThpoolTestGate *) gate_ptr;

	(void) pthread_mutex_lock (&gate->mutex);
	while (!gate->open) (void) pthread_cond_wait (&gate->cond, &gate->mutex);
	(void) pthread_mutex_unlock (&gate->mutex);

	thpool_test_counter_add (&gate->ran);

}

static void thpool_test_gate_reject (void *gate_ptr) {

	thpool_test_counter_add (&((ThpoolTestGate *) gate_ptr)->rejected);

}

// waits until the threads are working in the blocked jobs
static void thpool_test_wait_working (Thpool *thpool, const unsigned int working) {

	while (thpool_get_num_threads_working (thpool) != working) {
		thpool_test_sleep (THPOOL_TEST_SHORT_SLEEP);
	}

}

static Thpool *thpool_test_create_small (void) {

	Thpool *thpool = thpool_create (THPOOL_SMALL_THREADS);
	test_check_ptr (thpool);
	test_check_unsigned_eq (thpool_set_queue_size (thpool, THPOOL_SMALL_QUEUE), 0, NULL);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	return thpool;

}

// blocks every thread of a small thpool and fills its queue
static void thpool_test_fill (Thpool *thpool, ThpoolTestGate *gate) {

	for (unsigned int i = 0; i < THPOOL_SMALL_THREADS; i++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, gate), 0, NULL);
	}

	thpool_test_wait_working (thpool, THPOOL_SMALL_THREADS);

	for (unsigned int i = 0; i < THPOOL_SMALL_QUEUE; i++) {
		test_check_int_eq (
			thpool_add_work_with_reject (thpool, thpool_test_gate_work, thpool_test_gate_reject, gate),
			0, NULL
		);
	}

	test_check_unsigned_eq (thpool_get_queued (thpool), THPOOL_SMALL_QUEUE, NULL);

	// what a thread asks without the mutex
	test_check_true (thpool_has_queued (thpool));

}

#pragma endregion

#pragma region main

static void test_thpool_create (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);

	test_check_ptr (thpool);

	test_check_unsigned_eq (thpool->n_threads, THPOOL_N_THREADS, NULL);
	test_check_ptr (thpool->threads);

	test_check_bool_eq (thpool->keep_alive, false, NULL);
	test_check_bool_eq (thpool->accepting, false, NULL);
	test_check_unsigned_eq (thpool->num_threads_alive, 0, NULL);
	test_check_unsigned_eq (thpool->num_threads_working, 0, NULL);

	// the default queue is the number of threads * the factor, rounded to a power of 2
	test_check_unsigned_eq (
		thpool_get_queue_size (thpool),
		THPOOL_N_THREADS * THPOOL_DEFAULT_QUEUE_SIZE_FACTOR, NULL
	);

	test_check_ptr (thpool->jobs);
	test_check_ptr (thpool->mutex);
	test_check_ptr (thpool->has_jobs);
	test_check_ptr (thpool->has_space);
	test_check_ptr (thpool->threads_all_idle);

	// a thpool that has not been initialized does not accept jobs
	unsigned int counter = 0;
	test_check_int_eq (thpool_add_work (thpool, thpool_test_counter_add, &counter), 1, NULL);
	test_check_true (thpool_is_full (thpool));

	thpool_destroy (thpool);

}

static void test_thpool_set_name (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);

	thpool_set_name (thpool, THPOOL_NAME);

	test_check_str_eq (thpool->name, THPOOL_NAME, NULL);
	test_check_str_len (thpool->name, strlen (THPOOL_NAME), NULL);

	thpool_destroy (thpool);

}

static void test_thpool_queue_size (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);

	test_check_unsigned_eq (thpool_set_queue_size (thpool, THPOOL_ROUNDED_QUEUE), 0, NULL);
	test_check_unsigned_eq (thpool_get_queue_size (thpool), THPOOL_ROUNDED_QUEUE_EXPECTED, NULL);

	// 0 is not a valid size
	test_check_unsigned_eq (thpool_set_queue_size (thpool, 0), 1, NULL);
	test_check_unsigned_eq (thpool_set_queue_size (thpool, THPOOL_MAX_QUEUE_SIZE + 1), 1, NULL);

	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	// the queue can not change while the threads are running
	test_check_unsigned_eq (thpool_set_queue_size (thpool, THPOOL_N_THREADS), 1, NULL);
	test_check_unsigned_eq (thpool_get_queue_size (thpool), THPOOL_ROUNDED_QUEUE_EXPECTED, NULL);

	thpool_destroy (thpool);

}

static void test_thpool_init (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);

	test_check_true (thpool_is_empty (thpool));

	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);
	test_check_bool_eq (thpool->keep_alive, true, NULL);
	test_check_bool_eq (thpool->accepting, true, NULL);

	// every thread is running when thpool_init () returns
	test_check_unsigned_eq (thpool_get_num_threads_alive (thpool), THPOOL_N_THREADS, NULL);
	test_check_unsigned_eq (thpool_get_num_threads_working (thpool), 0, NULL);

	test_check_true (thpool_is_empty (thpool));
	test_check_false (thpool_is_full (thpool));

	// a second init fails
	test_check_unsigned_eq (thpool_init (thpool), 1, NULL);

	thpool_destroy (thpool);

	// a thpool without threads can not be initialized
	Thpool *empty = thpool_create (0);
	test_check_ptr (empty);
	test_check_unsigned_eq (thpool_init (empty), 1, NULL);
	thpool_destroy (empty);

	// NULL values
	test_check_unsigned_eq (thpool_init (NULL), 1, NULL);
	test_check_int_eq (thpool_add_work (NULL, thpool_test_counter_add, NULL), 1, NULL);
	test_check_true (thpool_is_full (NULL));
	thpool_destroy (NULL);

}

#pragma endregion

#pragma region work

static void test_thpool_add_work (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	// a job without work is not added
	test_check_int_eq (thpool_add_work (thpool, NULL, NULL), 1, NULL);

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 0, NULL);

	thpool_test_wait_working (thpool, 1);
	test_check_false (thpool_is_empty (thpool));
	test_check_unsigned_eq (thpool_get_queued (thpool), 0, NULL);

	// the job that runs left the queue: none waits for a thread
	test_check_false (thpool_has_queued (thpool));
	test_check_false (thpool_has_queued (NULL));

	thpool_test_gate_open (&gate);
	thpool_wait (thpool);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.ran), 1, NULL);
	test_check_true (thpool_is_empty (thpool));

	thpool_destroy (thpool);
	thpool_test_gate_end (&gate);

}

// many more jobs than threads and queue slots, every job runs exactly once
static void test_thpool_burst (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	unsigned int counter = 0;
	for (unsigned int i = 0; i < THPOOL_BURST_JOBS; i++) {
		test_check_int_eq (
			thpool_add_work_wait (thpool, thpool_test_counter_add, NULL, &counter),
			0, NULL
		);
	}

	thpool_wait (thpool);

	test_check_unsigned_eq (thpool_test_counter_get (&counter), THPOOL_BURST_JOBS, NULL);
	test_check_unsigned_eq (thpool_get_queued (thpool), 0, NULL);
	test_check_unsigned_eq (thpool_get_num_threads_working (thpool), 0, NULL);

	thpool_destroy (thpool);

}

// the queue is bounded, a new job fails instead of growing it
static void test_thpool_full (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);

	test_check_true (thpool_is_full (thpool));
	test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 1, NULL);

	thpool_test_gate_open (&gate);
	thpool_wait (thpool);

	test_check_unsigned_eq (
		thpool_test_counter_get (&gate.ran), THPOOL_SMALL_THREADS + THPOOL_SMALL_QUEUE, NULL
	);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.rejected), 0, NULL);
	test_check_false (thpool_is_full (thpool));

	thpool_destroy (thpool);
	thpool_test_gate_end (&gate);

}

typedef struct ThpoolTestWaiter {

	Thpool *thpool;
	ThpoolTestGate *gate;

	int result;
	unsigned int returned;

} ThpoolTestWaiter;

static void *thpool_test_waiter (void *waiter_ptr) {

	ThpoolTestWaiter *waiter = (ThpoolTestWaiter *) waiter_ptr;

	waiter->result = thpool_add_work_wait (
		waiter->thpool, thpool_test_gate_work, thpool_test_gate_reject, waiter->gate
	);

	thpool_test_counter_add (&waiter->returned);

	return NULL;

}

// a full queue takes the works that its threads give back, and it stays full for the other ones
static void test_thpool_return_work (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);

	for (unsigned int i = 0; i < THPOOL_SMALL_THREADS; i++) {
		test_check_int_eq (
			thpool_return_work (thpool, thpool_test_gate_work, thpool_test_gate_reject, &gate), 0, NULL
		);
	}

	test_check_unsigned_eq (thpool_get_queued (thpool), THPOOL_SMALL_QUEUE + THPOOL_SMALL_THREADS, NULL);
	test_check_unsigned_eq (thpool_get_queue_size (thpool), THPOOL_SMALL_QUEUE, NULL);

	test_check_true (thpool_is_full (thpool));
	test_check_true (thpool_is_accepting (thpool));
	test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 1, NULL);

	// one that waits for a place gets it when one of the queue leaves it
	ThpoolTestWaiter waiter = { thpool, &gate, 1, 0 };
	pthread_t thread_id = 0;
	test_check_int_eq (pthread_create (&thread_id, NULL, thpool_test_waiter, &waiter), 0, NULL);
	thpool_test_sleep (THPOOL_TEST_SHORT_SLEEP);
	test_check_unsigned_eq (thpool_test_counter_get (&waiter.returned), 0, NULL);

	thpool_test_gate_open (&gate);
	(void) pthread_join (thread_id, NULL);
	thpool_wait (thpool);

	test_check_int_eq (waiter.result, 0, NULL);
	test_check_unsigned_eq (
		thpool_test_counter_get (&gate.ran), (2 * THPOOL_SMALL_THREADS) + THPOOL_SMALL_QUEUE + 1, NULL
	);
	test_check_unsigned_eq (thpool_test_counter_get (&gate.rejected), 0, NULL);

	test_check_unsigned_eq (thpool_drain (thpool, false, 1), 0, NULL);
	test_check_false (thpool_is_accepting (thpool));
	test_check_int_eq (thpool_return_work (thpool, thpool_test_gate_work, NULL, &gate), 1, NULL);
	test_check_int_eq (thpool_return_work (NULL, thpool_test_gate_work, NULL, &gate), 1, NULL);

	thpool_destroy (thpool);
	thpool_test_gate_end (&gate);

}

// the works that were given back do not take the places of the queue, they are taken in their order
static void test_thpool_return_work_places (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	for (unsigned int i = 0; i < THPOOL_SMALL_THREADS; i++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 0, NULL);
	}

	thpool_test_wait_working (thpool, THPOOL_SMALL_THREADS);

	for (unsigned int i = 0; i < THPOOL_SMALL_THREADS; i++) {
		test_check_int_eq (
			thpool_return_work (thpool, thpool_test_gate_work, thpool_test_gate_reject, &gate), 0, NULL
		);
	}

	for (unsigned int i = 0; i < THPOOL_SMALL_QUEUE; i++) {
		test_check_false (thpool_is_full (thpool));
		test_check_int_eq (
			thpool_add_work_with_reject (thpool, thpool_test_gate_work, thpool_test_gate_reject, &gate), 0, NULL
		);
	}

	test_check_true (thpool_is_full (thpool));
	test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 1, NULL);
	test_check_unsigned_eq (thpool_get_queued (thpool), THPOOL_SMALL_THREADS + THPOOL_SMALL_QUEUE, NULL);

	// each thread can still give back its next one
	for (unsigned int i = 0; i < THPOOL_SMALL_THREADS; i++) {
		test_check_int_eq (
			thpool_return_work (thpool, thpool_test_gate_work, thpool_test_gate_reject, &gate), 0, NULL
		);
	}

	thpool_test_gate_open (&gate);
	thpool_wait (thpool);
	test_check_unsigned_eq (
		thpool_test_counter_get (&gate.ran), (3 * THPOOL_SMALL_THREADS) + THPOOL_SMALL_QUEUE, NULL
	);
	test_check_unsigned_eq (thpool->queue_returned, 0, NULL);
	test_check_false (thpool_is_full (thpool));

	thpool_destroy (thpool);
	thpool_test_gate_end (&gate);

}

// thpool_add_work_wait () blocks until a thread takes a queued job
static void test_thpool_wait_space (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);

	ThpoolTestWaiter waiter = { thpool, &gate, -1, 0 };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, thpool_test_waiter, &waiter), 0, NULL);

	thpool_test_sleep (THPOOL_TEST_SHORT_SLEEP);
	test_check_unsigned_eq (thpool_test_counter_get (&waiter.returned), 0, NULL);

	thpool_test_gate_open (&gate);
	(void) pthread_join (thread_id, NULL);

	test_check_int_eq (waiter.result, 0, NULL);

	thpool_wait (thpool);
	test_check_unsigned_eq (
		thpool_test_counter_get (&gate.ran), THPOOL_SMALL_THREADS + THPOOL_SMALL_QUEUE + 1, NULL
	);

	thpool_destroy (thpool);
	thpool_test_gate_end (&gate);

}

// a drain wakes up the threads that wait for space, and they fail
static void test_thpool_wait_space_drain (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);

	ThpoolTestWaiter waiter = { thpool, &gate, -1, 0 };
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, thpool_test_waiter, &waiter), 0, NULL);

	thpool_test_sleep (THPOOL_TEST_SHORT_SLEEP);

	// the queued jobs are rejected and the working ones do not finish in time
	test_check_unsigned_eq (thpool_drain (thpool, false, THPOOL_DRAIN_SHORT_TIMEOUT), 1, NULL);

	(void) pthread_join (thread_id, NULL);
	test_check_int_eq (waiter.result, 1, NULL);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.rejected), THPOOL_SMALL_QUEUE, NULL);

	thpool_test_gate_open (&gate);
	thpool_destroy (thpool);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.ran), THPOOL_SMALL_THREADS, NULL);

	thpool_test_gate_end (&gate);

}

#pragma endregion

#pragma region drain

static void thpool_test_sleep_work (void *counter_ptr) {

	thpool_test_sleep (THPOOL_TEST_SHORT_SLEEP);

	thpool_test_counter_add (counter_ptr);

}

#pragma endregion

#pragma region stats

#define THPOOL_STATS_SLEEP_JOBS					2
#define THPOOL_STATS_WAIT_SPACE_TIMEOUT			16
#define THPOOL_STATS_SHORT_SLEEP_MICROSECONDS	(THPOOL_TEST_SHORT_SLEEP / THPOOL_NANOSECONDS_PER_MICROSECOND)

// the first bucket whose upper bound is more than the short sleep
#define THPOOL_STATS_SHORT_SLEEP_BUCKET			5

static u64 thpool_test_histogram_total (const u64 histogram[THPOOL_HISTOGRAM_BUCKETS]) {

	u64 total = 0;
	for (unsigned int i = 0; i < THPOOL_HISTOGRAM_BUCKETS; i++) total += histogram[i];

	return total;

}

static u64 thpool_test_histogram_below (
	const u64 histogram[THPOOL_HISTOGRAM_BUCKETS], const unsigned int bucket
) {

	u64 total = 0;
	for (unsigned int i = 0; i < bucket; i++) total += histogram[i];

	return total;

}

static void test_thpool_stats_bucket (void) {

	const u64 millisecond = THPOOL_MICROSECONDS_PER_MILLISECOND;
	const u64 last = ((u64) 1 << THPOOL_HISTOGRAM_MAX_EXPONENT) * millisecond;

	test_check_unsigned_eq (thpool_histogram_bucket (0), 0, NULL);
	test_check_unsigned_eq (thpool_histogram_bucket (millisecond), 0, NULL);
	test_check_unsigned_eq (thpool_histogram_bucket (millisecond + 1), 1, NULL);
	test_check_unsigned_eq (thpool_histogram_bucket (2 * millisecond), 1, NULL);
	test_check_unsigned_eq (thpool_histogram_bucket ((2 * millisecond) + 1), 2, NULL);
	test_check_unsigned_eq (thpool_histogram_bucket (last), THPOOL_HISTOGRAM_MAX_EXPONENT, NULL);
	test_check_unsigned_eq (thpool_histogram_bucket (last + 1), THPOOL_HISTOGRAM_BUCKETS - 1, NULL);
	test_check_unsigned_eq (
		thpool_histogram_bucket (THPOOL_STATS_SHORT_SLEEP_MICROSECONDS),
		THPOOL_STATS_SHORT_SLEEP_BUCKET, NULL
	);

}

// the jobs that ran, the one that did not fit and the most that were queued
static void test_thpool_stats_counts (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolStats stats;
	thpool_get_stats (thpool, &stats);
	test_check_unsigned_eq (stats.total_jobs, 0, NULL);
	test_check_unsigned_eq (thpool_test_histogram_total (stats.wait_histogram), 0, NULL);

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);
	test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 1, NULL);

	// a caller that waits for space and does not get it
	test_check_int_eq (thpool_wait_space (thpool, THPOOL_STATS_WAIT_SPACE_TIMEOUT), 1, NULL);

	thpool_test_gate_open (&gate);
	thpool_wait (thpool);

	const unsigned int expected = THPOOL_SMALL_THREADS + THPOOL_SMALL_QUEUE;

	thpool_get_stats (thpool, &stats);
	test_check_unsigned_eq (stats.total_jobs, expected, NULL);
	test_check_unsigned_eq (stats.completed_jobs, expected, NULL);
	test_check_unsigned_eq (stats.rejected_jobs, 1, NULL);
	test_check_unsigned_eq (stats.dropped_jobs, 0, NULL);
	test_check_unsigned_eq (stats.waited_jobs, 1, NULL);
	test_check_unsigned_eq (stats.max_queued, THPOOL_SMALL_QUEUE, NULL);
	test_check_unsigned_eq (thpool_test_histogram_total (stats.wait_histogram), expected, NULL);
	test_check_unsigned_eq (thpool_test_histogram_total (stats.run_histogram), expected, NULL);

	thpool_stats_print (&stats);

	thpool_destroy (thpool);
	thpool_test_gate_end (&gate);

}

// a job that sleeps runs for at least the sleep,
// and the one that is queued behind it in a single thread waits for at least the same
static void test_thpool_stats_times (void) {

	Thpool *thpool = thpool_create (1);
	test_check_ptr (thpool);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	unsigned int counter = 0;
	for (unsigned int i = 0; i < THPOOL_STATS_SLEEP_JOBS; i++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_sleep_work, &counter), 0, NULL);
	}

	thpool_wait (thpool);
	test_check_unsigned_eq (thpool_test_counter_get (&counter), THPOOL_STATS_SLEEP_JOBS, NULL);

	ThpoolStats stats;
	thpool_get_stats (thpool, &stats);

	test_check (
		stats.run_total_microseconds >= (THPOOL_STATS_SLEEP_JOBS * THPOOL_STATS_SHORT_SLEEP_MICROSECONDS),
		NULL
	);
	test_check (stats.wait_total_microseconds >= THPOOL_STATS_SHORT_SLEEP_MICROSECONDS, NULL);
	test_check_unsigned_eq (
		thpool_test_histogram_below (stats.run_histogram, THPOOL_STATS_SHORT_SLEEP_BUCKET), 0, NULL
	);

	thpool_destroy (thpool);

}

// the queued jobs that a drain rejects
static void test_thpool_stats_dropped (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);

	test_check_unsigned_eq (thpool_drain (thpool, false, THPOOL_DRAIN_SHORT_TIMEOUT), 1, NULL);

	thpool_test_gate_open (&gate);
	thpool_wait (thpool);

	ThpoolStats stats;
	thpool_get_stats (thpool, &stats);
	test_check_unsigned_eq (stats.dropped_jobs, THPOOL_SMALL_QUEUE, NULL);
	test_check_unsigned_eq (stats.completed_jobs, THPOOL_SMALL_THREADS, NULL);

	// a job after the drain is rejected
	test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 1, NULL);
	thpool_get_stats (thpool, &stats);
	test_check_unsigned_eq (stats.rejected_jobs, 1, NULL);

	thpool_destroy (thpool);
	thpool_test_gate_end (&gate);

}

// the queued jobs still run, and new jobs are not accepted
static void test_thpool_drain_run (void) {

	Thpool *thpool = thpool_create (THPOOL_SMALL_THREADS);
	test_check_unsigned_eq (thpool_set_queue_size (thpool, THPOOL_DRAIN_JOBS), 0, NULL);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	unsigned int counter = 0;
	for (unsigned int i = 0; i < THPOOL_DRAIN_JOBS; i++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_sleep_work, &counter), 0, NULL);
	}

	test_check_unsigned_eq (thpool_drain (thpool, true, THPOOL_DRAIN_TIMEOUT), 0, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&counter), THPOOL_DRAIN_JOBS, NULL);

	test_check_int_eq (thpool_add_work (thpool, thpool_test_sleep_work, &counter), 1, NULL);
	test_check_true (thpool_is_full (thpool));

	thpool_destroy (thpool);

	// a drain without a timeout waits for every job
	thpool = thpool_create (THPOOL_SMALL_THREADS);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	counter = 0;
	for (unsigned int i = 0; i < THPOOL_SMALL_THREADS; i++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_sleep_work, &counter), 0, NULL);
	}

	test_check_unsigned_eq (thpool_drain (thpool, true, THPOOL_DRAIN_TIMEOUT_NONE), 0, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&counter), THPOOL_SMALL_THREADS, NULL);

	thpool_destroy (thpool);

}

// the queued jobs are rejected right away, the working ones finish
static void test_thpool_drain_reject (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);

	test_check_unsigned_eq (thpool_drain (thpool, false, THPOOL_DRAIN_SHORT_TIMEOUT), 1, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&gate.rejected), THPOOL_SMALL_QUEUE, NULL);
	test_check_unsigned_eq (thpool_get_queued (thpool), 0, NULL);

	thpool_test_gate_open (&gate);
	thpool_wait (thpool);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.ran), THPOOL_SMALL_THREADS, NULL);

	thpool_destroy (thpool);
	thpool_test_gate_end (&gate);

}

// with the run policy, the jobs that are still queued when the timeout expires are rejected
static void test_thpool_drain_timeout (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);

	test_check_unsigned_eq (thpool_drain (thpool, true, THPOOL_DRAIN_SHORT_TIMEOUT), 1, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&gate.rejected), THPOOL_SMALL_QUEUE, NULL);
	test_check_unsigned_eq (thpool_get_num_threads_working (thpool), THPOOL_SMALL_THREADS, NULL);

	thpool_test_gate_open (&gate);
	thpool_destroy (thpool);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.ran), THPOOL_SMALL_THREADS, NULL);

	thpool_test_gate_end (&gate);

}

// a deadline from now, a negative one has already passed
static struct timespec thpool_test_deadline (const long milliseconds) {

	struct timespec deadline;
	(void) clock_gettime (CLOCK_MONOTONIC, &deadline);

	deadline.tv_sec += (time_t) (milliseconds / THPOOL_TEST_MILLISECONDS_PER_SECOND);
	deadline.tv_nsec += (milliseconds % THPOOL_TEST_MILLISECONDS_PER_SECOND) * THPOOL_TEST_NANOSECONDS_PER_MILLISECOND;

	if (deadline.tv_nsec >= THPOOL_TEST_NANOSECONDS_PER_SECOND) {
		deadline.tv_sec += 1;
		deadline.tv_nsec -= THPOOL_TEST_NANOSECONDS_PER_SECOND;
	}

	else if (deadline.tv_nsec < 0) {
		deadline.tv_sec -= 1;
		deadline.tv_nsec += THPOOL_TEST_NANOSECONDS_PER_SECOND;
	}

	return deadline;

}

static long thpool_test_milliseconds_since (const struct timespec *start) {

	struct timespec now;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((long) (now.tv_sec - start->tv_sec) * THPOOL_TEST_MILLISECONDS_PER_SECOND)
		+ ((now.tv_nsec - start->tv_nsec) / THPOOL_TEST_NANOSECONDS_PER_MILLISECOND);

}

// drains a thpool with its threads and its queue full, whose jobs do not end before the deadline
// returns the milliseconds of the drain
static long thpool_test_drain_until_full (
	const bool run_queued, const struct timespec *deadline
) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);

	const struct timespec start = thpool_test_deadline (0);
	test_check_unsigned_eq (thpool_drain_until (thpool, run_queued, deadline), 1, NULL);
	const long elapsed = thpool_test_milliseconds_since (&start);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.rejected), THPOOL_SMALL_QUEUE, NULL);
	test_check_unsigned_eq (thpool_get_queued (thpool), 0, NULL);
	test_check_unsigned_eq (thpool_get_num_threads_working (thpool), THPOOL_SMALL_THREADS, NULL);
	test_check_int_eq (thpool_add_work (thpool, thpool_test_sleep_work, NULL), 1, NULL);

	thpool_test_gate_open (&gate);
	thpool_destroy (thpool);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.ran), THPOOL_SMALL_THREADS, NULL);

	thpool_test_gate_end (&gate);

	return elapsed;

}

// the wait ends in the deadline, with more precision than the seconds of thpool_drain ()
static void test_thpool_drain_until_deadline (void) {

	const struct timespec deadline = thpool_test_deadline (THPOOL_TEST_DEADLINE);

	(void) thpool_test_drain_until_full (true, &deadline);

	test_check (thpool_test_milliseconds_since (&deadline) >= 0, "the drain ended before its deadline");
	test_check (
		thpool_test_milliseconds_since (&deadline) < (THPOOL_TEST_DEADLINE_MARGIN * test_time_scale ()),
		"the drain did not end in its deadline"
	);

}

// a deadline that passed, or that is not valid, does not wait and rejects the queued jobs
static void test_thpool_drain_until_passed (void) {

	const struct timespec passed = thpool_test_deadline (-THPOOL_TEST_DEADLINE);
	struct timespec invalid = thpool_test_deadline (THPOOL_TEST_DEADLINE);
	invalid.tv_nsec = THPOOL_TEST_NANOSECONDS_PER_SECOND;

	const long margin = THPOOL_TEST_DEADLINE_MARGIN * test_time_scale ();
	test_check (thpool_test_drain_until_full (true, &passed) < margin, "a passed deadline waited");
	test_check (thpool_test_drain_until_full (false, &passed) < margin, "a passed deadline waited");
	test_check (thpool_test_drain_until_full (true, &invalid) < margin, "an invalid deadline waited");

}

// an idle thpool is drained also when the deadline passed, and without one the drain waits for every job
static void test_thpool_drain_until_idle (void) {

	const struct timespec passed = thpool_test_deadline (-THPOOL_TEST_DEADLINE);

	Thpool *thpool = thpool_create (THPOOL_SMALL_THREADS);
	test_check_unsigned_eq (thpool_set_queue_size (thpool, THPOOL_DRAIN_JOBS), 0, NULL);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	unsigned int counter = 0;
	for (unsigned int i = 0; i < THPOOL_DRAIN_JOBS; i++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_sleep_work, &counter), 0, NULL);
	}

	test_check_unsigned_eq (thpool_drain_until (thpool, true, NULL), 0, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&counter), THPOOL_DRAIN_JOBS, NULL);

	test_check_unsigned_eq (thpool_drain_until (thpool, true, &passed), 0, NULL);

	thpool_destroy (thpool);

	test_check_unsigned_eq (thpool_drain_until (NULL, true, &passed), 0, NULL);

}

static void thpool_test_free_args (void *args) {

	free (args);

}

static void thpool_test_never_work (void *args) {

	(void) args;

	fail ("a rejected job was executed");

}

static void *thpool_test_destroy_thread (void *thpool_ptr) {

	thpool_destroy ((Thpool *) thpool_ptr);

	return NULL;

}

// every queued job is rejected, so its args can be released (checked with valgrind / asan)
static void test_thpool_destroy_full (void) {

	Thpool *thpool = thpool_test_create_small ();

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	for (unsigned int i = 0; i < THPOOL_SMALL_THREADS; i++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 0, NULL);
	}

	thpool_test_wait_working (thpool, THPOOL_SMALL_THREADS);

	for (unsigned int i = 0; i < THPOOL_SMALL_QUEUE; i++) {
		test_check_int_eq (
			thpool_add_work_with_reject (
				thpool, thpool_test_never_work, thpool_test_free_args,
				malloc (sizeof (unsigned int))
			),
			0, NULL
		);
	}

	// the destroy rejects the queued jobs while the working ones are still blocked,
	// and then it waits for them
	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, thpool_test_destroy_thread, thpool), 0, NULL);

	while (thpool_get_queued (thpool)) thpool_test_sleep (THPOOL_TEST_SHORT_SLEEP);

	thpool_test_gate_open (&gate);
	(void) pthread_join (thread_id, NULL);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.ran), THPOOL_SMALL_THREADS, NULL);

	thpool_test_gate_end (&gate);

}

#pragma endregion

#pragma region threads

typedef struct ThpoolTestSignals {

	unsigned int checked;
	unsigned int blocked;

} ThpoolTestSignals;

static void thpool_test_signals_work (void *signals_ptr) {

	ThpoolTestSignals *signals = (ThpoolTestSignals *) signals_ptr;

	sigset_t current;
	(void) pthread_sigmask (SIG_BLOCK, NULL, &current);

	if (sigismember (&current, SIGINT) && sigismember (&current, SIGTERM)) {
		thpool_test_counter_add (&signals->blocked);
	}

	thpool_test_counter_add (&signals->checked);

}

// the process signals are only delivered to the main thread
static void test_thpool_signals (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	ThpoolTestSignals signals = { 0, 0 };
	for (unsigned int i = 0; i < THPOOL_N_THREADS; i++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_signals_work, &signals), 0, NULL);
	}

	thpool_wait (thpool);

	test_check_unsigned_eq (signals.checked, THPOOL_N_THREADS, NULL);
	test_check_unsigned_eq (signals.blocked, THPOOL_N_THREADS, NULL);

	// the creator keeps its own mask
	sigset_t current;
	(void) pthread_sigmask (SIG_BLOCK, NULL, &current);
	test_check_false (sigismember (&current, SIGTERM));

	thpool_destroy (thpool);

}

// the sanitizers need more address space than the limit, so they do not run the failure child
#ifndef THPOOL_TEST_SANITIZER

// the child can not allocate the stacks of every thread,
// thpool_init () must fail and stop the threads that did start, instead of hanging
static void thpool_test_failure_child (void) {

	(void) alarm (THPOOL_FAILURE_ALARM);

	struct rlimit limit = { THPOOL_FAILURE_MEMORY_LIMIT, THPOOL_FAILURE_MEMORY_LIMIT };
	if (setrlimit (RLIMIT_AS, &limit)) _exit (EXIT_FAILURE);

	Thpool *thpool = thpool_create (THPOOL_FAILURE_THREADS);
	if (!thpool) _exit (EXIT_FAILURE);

	const unsigned int result = thpool_init (thpool);
	const unsigned int alive = thpool_get_num_threads_alive (thpool);

	thpool_destroy (thpool);

	_exit ((result == 1) && (alive == 0) ? EXIT_SUCCESS : EXIT_FAILURE);

}

// valgrind and the sanitizers need more address space than the limit
static bool thpool_test_memory_limit_is_valid (void) {

	const char *preload = getenv (THPOOL_TEST_PRELOAD_VARIABLE);

	return !(preload && strstr (preload, THPOOL_TEST_VALGRIND_PRELOAD));

}

#endif

static void test_thpool_init_failure (void) {

	#ifndef THPOOL_TEST_SANITIZER
	if (!thpool_test_memory_limit_is_valid ()) return;

	pid_t pid = test_fork ();

	if (pid == 0) thpool_test_failure_child ();

	int status = 0;
	(void) waitpid (pid, &status, 0);

	test_check (WIFEXITED (status), "the thpool init failure child did not exit (it hanged or crashed)");
	test_check_int_eq (WEXITSTATUS (status), EXIT_SUCCESS, NULL);
	#endif

}

#pragma endregion

#pragma region waiter

// the works that a waiter gives in these tests
#define THPOOL_WAITER_WORKS				8

// a waiter that gives the works that the test asks for, and returns when it is woken up
typedef struct ThpoolTestWorks {

	pthread_mutex_t mutex;
	pthread_cond_t cond;

	unsigned int works;
	unsigned int wakes;

	unsigned int ran;

} ThpoolTestWorks;

static void thpool_test_works_init (ThpoolTestWorks *waiter) {

	(void) pthread_mutex_init (&waiter->mutex, NULL);
	(void) pthread_cond_init (&waiter->cond, NULL);

	waiter->works = 0;
	waiter->wakes = 0;
	waiter->ran = 0;

}

static void thpool_test_works_end (ThpoolTestWorks *waiter) {

	(void) pthread_mutex_destroy (&waiter->mutex);
	(void) pthread_cond_destroy (&waiter->cond);

}

static ThpoolWaited thpool_test_works_wait (void *waiter_ptr, ThpoolJob *job) {

	ThpoolTestWorks *waiter = (ThpoolTestWorks *) waiter_ptr;

	(void) pthread_mutex_lock (&waiter->mutex);

	while (!waiter->works && !waiter->wakes) (void) pthread_cond_wait (&waiter->cond, &waiter->mutex);

	ThpoolWaited waited = THPOOL_WAITED_WOKEN;
	if (waiter->works) {
		waiter->works -= 1;

		job->work = thpool_test_counter_add;
		job->reject = NULL;
		job->args = &waiter->ran;

		waited = THPOOL_WAITED_WORK;
	}

	else {
		waiter->wakes -= 1;
	}

	(void) pthread_mutex_unlock (&waiter->mutex);

	return waited;

}

static void thpool_test_works_wake (void *waiter_ptr, const unsigned int count) {

	ThpoolTestWorks *waiter = (ThpoolTestWorks *) waiter_ptr;

	(void) pthread_mutex_lock (&waiter->mutex);
	waiter->wakes += count;
	(void) pthread_cond_broadcast (&waiter->cond);
	(void) pthread_mutex_unlock (&waiter->mutex);

}

static void thpool_test_works_give (ThpoolTestWorks *waiter, const unsigned int count) {

	(void) pthread_mutex_lock (&waiter->mutex);
	waiter->works += count;
	(void) pthread_cond_broadcast (&waiter->cond);
	(void) pthread_mutex_unlock (&waiter->mutex);

}

static void thpool_test_wait_waiting (const Thpool *thpool, const unsigned int waiting) {

	while (thpool_get_num_threads_waiting (thpool) != waiting) {
		thpool_test_sleep (THPOOL_TEST_SHORT_SLEEP);
	}

}

static void thpool_test_wait_counter (unsigned int *counter, const unsigned int count) {

	while (thpool_test_counter_get (counter) != count) {
		thpool_test_sleep (THPOOL_TEST_SHORT_SLEEP);
	}

}

// the threads wait on the waiter when the queue is empty: they run what it gives them, counted like the jobs of
// the queue but not in the histogram of the wait, and the jobs of the queue still go first; once it is cleared,
// none of them uses it and they wait for the jobs of the queue again
static void test_thpool_waiter (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);
	test_check_ptr (thpool);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	test_check_unsigned_eq (thpool_get_num_threads_waiting (thpool), 0, NULL);

	ThpoolTestWorks test_waiter;
	thpool_test_works_init (&test_waiter);

	const ThpoolWaiter waiter = { thpool_test_works_wait, thpool_test_works_wake, &test_waiter };
	test_check_unsigned_eq (thpool_set_waiter (thpool, &waiter), 0, NULL);

	// the threads that waited on the condition of the queue wait on the waiter now
	thpool_test_wait_waiting (thpool, THPOOL_N_THREADS);

	ThpoolStats before;
	thpool_get_stats (thpool, &before);

	thpool_test_works_give (&test_waiter, THPOOL_WAITER_WORKS);
	thpool_test_wait_counter (&test_waiter.ran, THPOOL_WAITER_WORKS);

	// a job of the queue wakes a thread up from the waiter
	unsigned int queued = 0;
	for (unsigned int idx = 0; idx < THPOOL_WAITER_WORKS; idx++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_counter_add, &queued), 0, NULL);
	}

	thpool_test_wait_counter (&queued, THPOOL_WAITER_WORKS);
	thpool_wait (thpool);

	ThpoolStats after;
	thpool_get_stats (thpool, &after);

	test_check_unsigned_eq (after.total_jobs - before.total_jobs, 2 * THPOOL_WAITER_WORKS, NULL);
	test_check_unsigned_eq (after.completed_jobs - before.completed_jobs, 2 * THPOOL_WAITER_WORKS, NULL);

	u64 waited = 0;
	for (unsigned int idx = 0; idx < THPOOL_HISTOGRAM_BUCKETS; idx++) {
		waited += after.wait_histogram[idx] - before.wait_histogram[idx];
	}

	test_check_unsigned_eq (waited, THPOOL_WAITER_WORKS, NULL);

	// cleared: none of the threads waits on it after the call
	test_check_unsigned_eq (thpool_set_waiter (thpool, NULL), 0, NULL);
	test_check_unsigned_eq (thpool_get_num_threads_waiting (thpool), 0, NULL);

	queued = 0;
	test_check_int_eq (thpool_add_work (thpool, thpool_test_counter_add, &queued), 0, NULL);
	thpool_test_wait_counter (&queued, 1);

	thpool_destroy (thpool);

	test_check_unsigned_eq (test_waiter.works, 0, NULL);

	thpool_test_works_end (&test_waiter);

}

// a thpool whose threads wait on a waiter is destroyed without clearing it: its wake makes them return
static void test_thpool_waiter_destroy (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);
	test_check_ptr (thpool);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	ThpoolTestWorks test_waiter;
	thpool_test_works_init (&test_waiter);

	const ThpoolWaiter waiter = { thpool_test_works_wait, thpool_test_works_wake, &test_waiter };
	test_check_unsigned_eq (thpool_set_waiter (thpool, &waiter), 0, NULL);

	thpool_test_wait_waiting (thpool, THPOOL_N_THREADS);

	thpool_destroy (thpool);

	thpool_test_works_end (&test_waiter);

}

static void test_thpool_waiter_invalid (void) {

	const ThpoolWaiter waiter = { thpool_test_works_wait, NULL, NULL };

	test_check_unsigned_eq (thpool_set_waiter (NULL, NULL), 1, NULL);
	test_check_unsigned_eq (thpool_get_num_threads_waiting (NULL), 0, NULL);

	Thpool *thpool = thpool_create (THPOOL_SMALL_THREADS);
	test_check_ptr (thpool);

	// a waiter that can not be woken up would keep the threads forever
	test_check_unsigned_eq (thpool_set_waiter (thpool, &waiter), 1, NULL);
	test_check (!thpool->waiter.wait, "a waiter without wake was set");

	thpool_destroy (thpool);

}

#pragma endregion

#ifdef CERVER_TEST_HOOKS

#pragma region notice

// stops a thread where the test needs it, once, until the test lets it go
typedef struct ThpoolTestHold {

	pthread_mutex_t mutex;
	pthread_cond_t cond;

	bool armed;
	bool held;
	bool released;

	// what taking the mutex of the thpool returned to the thread that is held
	int locked;

} ThpoolTestHold;

// the hook of the notice has no argument of its own
static ThpoolTestHold *thpool_test_notice_hold = NULL;

static void thpool_test_hold_init (ThpoolTestHold *hold) {

	(void) pthread_mutex_init (&hold->mutex, NULL);
	(void) pthread_cond_init (&hold->cond, NULL);

	hold->armed = true;
	hold->held = false;
	hold->released = false;

	hold->locked = 0;

}

static void thpool_test_hold_end (ThpoolTestHold *hold) {

	(void) pthread_mutex_destroy (&hold->mutex);
	(void) pthread_cond_destroy (&hold->cond);

}

// only the first thread that enters is held
static void thpool_test_hold_enter (ThpoolTestHold *hold, const int locked) {

	(void) pthread_mutex_lock (&hold->mutex);

	if (hold->armed) {
		hold->armed = false;
		hold->held = true;
		hold->locked = locked;
		(void) pthread_cond_broadcast (&hold->cond);

		while (!hold->released) (void) pthread_cond_wait (&hold->cond, &hold->mutex);
	}

	(void) pthread_mutex_unlock (&hold->mutex);

}

static void thpool_test_hold_wait_held (ThpoolTestHold *hold) {

	(void) pthread_mutex_lock (&hold->mutex);
	while (!hold->held) (void) pthread_cond_wait (&hold->cond, &hold->mutex);
	(void) pthread_mutex_unlock (&hold->mutex);

}

static void thpool_test_hold_release (ThpoolTestHold *hold) {

	(void) pthread_mutex_lock (&hold->mutex);
	hold->released = true;
	(void) pthread_cond_broadcast (&hold->cond);
	(void) pthread_mutex_unlock (&hold->mutex);

}

// a thread of the thpool can have its mutex for a moment, so it is asked for some times
static int thpool_test_notice_lock (Thpool *thpool) {

	int locked = EBUSY;

	for (unsigned int tries = 0; locked && (tries < THPOOL_NOTICE_LOCK_TRIES); tries++) {
		locked = pthread_mutex_trylock (thpool->mutex);
		if (locked) thpool_test_sleep (THPOOL_NOTICE_LOCK_SLEEP);
	}

	if (!locked) (void) pthread_mutex_unlock (thpool->mutex);

	return locked;

}

static bool thpool_test_hold_is_armed (ThpoolTestHold *hold) {

	(void) pthread_mutex_lock (&hold->mutex);
	const bool armed = hold->armed;
	(void) pthread_mutex_unlock (&hold->mutex);

	return armed;

}

// only the notice that is held asks for the mutex of its thpool
static void thpool_test_notice_hook (Thpool *thpool) {

	ThpoolTestHold *hold = thpool_test_notice_hold;

	if (thpool_test_hold_is_armed (hold)) {
		thpool_test_hold_enter (hold, thpool_test_notice_lock (thpool));
	}

}

// the next notice is held right before it is sent
static void thpool_test_notice_hold_start (ThpoolTestHold *hold) {

	thpool_test_hold_init (hold);

	thpool_test_notice_hold = hold;
	__atomic_store_n (&thpool_notice_hook, &thpool_test_notice_hook, __ATOMIC_SEQ_CST);

}

static void thpool_test_notice_hold_end (ThpoolTestHold *hold) {

	__atomic_store_n (&thpool_notice_hook, NULL, __ATOMIC_SEQ_CST);
	thpool_test_notice_hold = NULL;

	thpool_test_hold_end (hold);

}

static void thpool_test_notice_set (Thpool *thpool, const bool unlocked) {

	(void) pthread_mutex_lock (thpool->mutex);
	thpool->notice_unlocked = unlocked;
	(void) pthread_mutex_unlock (thpool->mutex);

}

// the thread that adds the job whose notice is held
typedef struct ThpoolTestAdder {

	Thpool *thpool;

	void (*work) (void *);
	void (*reject) (void *);
	void *args;

	int result;

} ThpoolTestAdder;

static void *thpool_test_adder_thread (void *adder_ptr) {

	ThpoolTestAdder *adder = (ThpoolTestAdder *) adder_ptr;

	adder->result = thpool_add_work_with_reject (adder->thpool, adder->work, adder->reject, adder->args);

	return NULL;

}

// a thread that ends something of the thpool while the notice is held
typedef struct ThpoolTestEnder {

	Thpool *thpool;
	unsigned int ended;

} ThpoolTestEnder;

static void *thpool_test_ender_destroy (void *ender_ptr) {

	ThpoolTestEnder *ender = (ThpoolTestEnder *) ender_ptr;

	thpool_destroy (ender->thpool);
	thpool_test_counter_add (&ender->ended);

	return NULL;

}

static void *thpool_test_ender_clear (void *ender_ptr) {

	ThpoolTestEnder *ender = (ThpoolTestEnder *) ender_ptr;

	(void) thpool_set_waiter (ender->thpool, NULL);
	thpool_test_counter_add (&ender->ended);

	return NULL;

}

// the one that ends must still be waiting for the notice after a while
static void thpool_test_ender_check_waits (ThpoolTestEnder *ender) {

	for (unsigned int idx = 0; idx < THPOOL_NOTICE_WATCH_SLEEPS; idx++) {
		thpool_test_sleep (THPOOL_TEST_SHORT_SLEEP);
	}

	test_check_unsigned_eq (thpool_test_counter_get (&ender->ended), 0, "it did not wait for the notice");

}

// with each of the two ways, the notice is sent with the mutex of the thpool locked or without it, and the job runs
static void thpool_test_notice_way (const bool unlocked) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);
	test_check_ptr (thpool);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	thpool_test_notice_set (thpool, unlocked);

	ThpoolTestHold hold;
	thpool_test_notice_hold_start (&hold);

	unsigned int ran = 0;
	ThpoolTestAdder adder = { thpool, thpool_test_counter_add, NULL, &ran, 1 };

	pthread_t thread_id;
	test_check_int_eq (pthread_create (&thread_id, NULL, thpool_test_adder_thread, &adder), 0, NULL);

	thpool_test_hold_wait_held (&hold);
	test_check_int_eq (hold.locked, unlocked ? 0 : EBUSY, NULL);

	thpool_test_hold_release (&hold);
	(void) pthread_join (thread_id, NULL);

	test_check_int_eq (adder.result, 0, NULL);

	thpool_test_wait_counter (&ran, 1);

	for (unsigned int idx = 0; idx < THPOOL_BURST_JOBS; idx++) {
		while (thpool_add_work (thpool, thpool_test_counter_add, &ran)) thpool_wait (thpool);
	}

	thpool_wait (thpool);
	test_check_unsigned_eq (thpool_test_counter_get (&ran), THPOOL_BURST_JOBS + 1, NULL);

	thpool_test_notice_hold_end (&hold);

	thpool_destroy (thpool);

}

static bool thpool_test_notice_glibc (void) {

	bool retval = false;

	#ifdef __GLIBC__
	unsigned int major = 0;
	unsigned int minor = 0;
	if (sscanf (gnu_get_libc_version (), "%u.%u", &major, &minor) == 2) {
		retval = (major > THPOOL_NOTICE_GLIBC_MAJOR)
			|| ((major == THPOOL_NOTICE_GLIBC_MAJOR) && (minor >= THPOOL_NOTICE_GLIBC_MINOR));
	}
	#endif

	return retval;

}

static bool thpool_test_notice_created (void) {

	Thpool *thpool = thpool_create (THPOOL_SMALL_THREADS);
	test_check_ptr (thpool);

	const bool unlocked = thpool->notice_unlocked;

	thpool_destroy (thpool);

	return unlocked;

}

// a thpool only sends its notices unlocked when the thread that creates it can use one processor, with a glibc that
// does not lose a signal; with more processors it is created with the way that it always had
static void test_thpool_notice_processors (void) {

	cpu_set_t all;
	CPU_ZERO (&all);
	test_check_int_eq (sched_getaffinity (0, sizeof (cpu_set_t), &all), 0, NULL);

	if (!getenv (THPOOL_NOTICE_VARIABLE)) {
		if (CPU_COUNT (&all) > 1) test_check_false (thpool_test_notice_created ());

		int first = 0;
		while (!CPU_ISSET (first, &all)) first += 1;

		cpu_set_t one;
		CPU_ZERO (&one);
		CPU_SET (first, &one);
		test_check_int_eq (sched_setaffinity (0, sizeof (cpu_set_t), &one), 0, NULL);

		test_check_bool_eq (thpool_test_notice_created (), thpool_test_notice_glibc (), NULL);

		test_check_int_eq (sched_setaffinity (0, sizeof (cpu_set_t), &all), 0, NULL);
	}

}

static void test_thpool_notice_ways (void) {

	thpool_test_notice_way (false);
	thpool_test_notice_way (true);

}

// the thpool is destroyed while the one that added a job is about to send its notice: the destroy waits for it,
// without it the notice would use a thpool that was deleted
static void test_thpool_notice_destroy (void) {

	Thpool *thpool = thpool_test_create_small ();
	thpool_test_notice_set (thpool, true);

	ThpoolTestHold hold;
	thpool_test_notice_hold_start (&hold);

	unsigned int ended = 0;
	ThpoolTestAdder adder = { thpool, thpool_test_counter_add, thpool_test_counter_add, &ended, 1 };

	pthread_t adder_id;
	test_check_int_eq (pthread_create (&adder_id, NULL, thpool_test_adder_thread, &adder), 0, NULL);

	thpool_test_hold_wait_held (&hold);

	ThpoolTestEnder ender = { thpool, 0 };

	pthread_t ender_id;
	test_check_int_eq (pthread_create (&ender_id, NULL, thpool_test_ender_destroy, &ender), 0, NULL);

	thpool_test_ender_check_waits (&ender);

	thpool_test_hold_release (&hold);
	(void) pthread_join (adder_id, NULL);
	(void) pthread_join (ender_id, NULL);

	test_check_int_eq (adder.result, 0, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&ender.ended), 1, NULL);

	// no thread was told about the job: it ran, or the destroy rejected it, once
	test_check_unsigned_eq (thpool_test_counter_get (&ended), 1, NULL);

	thpool_test_notice_hold_end (&hold);

}

// a waiter whose wake is held after it woke its thread up
typedef struct ThpoolTestHeldWaiter {

	ThpoolTestWorks works;
	ThpoolTestHold hold;

} ThpoolTestHeldWaiter;

static ThpoolWaited thpool_test_held_wait (void *waiter_ptr, ThpoolJob *job) {

	return thpool_test_works_wait (&((ThpoolTestHeldWaiter *) waiter_ptr)->works, job);

}

static void thpool_test_held_wake (void *waiter_ptr, const unsigned int count) {

	ThpoolTestHeldWaiter *waiter = (ThpoolTestHeldWaiter *) waiter_ptr;

	thpool_test_works_wake (&waiter->works, count);

	thpool_test_hold_enter (&waiter->hold, 0);

}

// the waiter is cleared while the wake up of a job is still inside its wake: the clear waits for it, without it
// the owner of the waiter could release it while the wake up still uses it
static void test_thpool_notice_waiter_clear (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);
	test_check_ptr (thpool);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	thpool_test_notice_set (thpool, true);

	ThpoolTestHeldWaiter test_waiter;
	thpool_test_works_init (&test_waiter.works);
	thpool_test_hold_init (&test_waiter.hold);

	const ThpoolWaiter waiter = { thpool_test_held_wait, thpool_test_held_wake, &test_waiter };
	test_check_unsigned_eq (thpool_set_waiter (thpool, &waiter), 0, NULL);

	thpool_test_wait_waiting (thpool, THPOOL_N_THREADS);

	unsigned int ran = 0;
	ThpoolTestAdder adder = { thpool, thpool_test_counter_add, NULL, &ran, 1 };

	pthread_t adder_id;
	test_check_int_eq (pthread_create (&adder_id, NULL, thpool_test_adder_thread, &adder), 0, NULL);

	// its thread already woke up and ran the job
	thpool_test_hold_wait_held (&test_waiter.hold);
	thpool_test_wait_counter (&ran, 1);

	ThpoolTestEnder ender = { thpool, 0 };

	pthread_t ender_id;
	test_check_int_eq (pthread_create (&ender_id, NULL, thpool_test_ender_clear, &ender), 0, NULL);

	thpool_test_ender_check_waits (&ender);

	thpool_test_hold_release (&test_waiter.hold);
	(void) pthread_join (adder_id, NULL);
	(void) pthread_join (ender_id, NULL);

	test_check_int_eq (adder.result, 0, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&ender.ended), 1, NULL);
	test_check_unsigned_eq (thpool_get_num_threads_waiting (thpool), 0, NULL);

	// the threads wait for the jobs of the queue again
	test_check_int_eq (thpool_add_work (thpool, thpool_test_counter_add, &ran), 0, NULL);
	thpool_test_wait_counter (&ran, 2);

	thpool_destroy (thpool);

	thpool_test_hold_end (&test_waiter.hold);
	thpool_test_works_end (&test_waiter.works);

}

// a thpool whose threads wait on a waiter is destroyed while the wake up of a job was counted and not sent yet:
// the one that wakes every thread up does not send it again, so the last thread only leaves with the one that is
// held, and the job runs or is rejected once
static void test_thpool_notice_waiter_destroy (void) {

	Thpool *thpool = thpool_create (THPOOL_N_THREADS);
	test_check_ptr (thpool);
	test_check_unsigned_eq (thpool_init (thpool), 0, NULL);

	thpool_test_notice_set (thpool, true);

	ThpoolTestWorks test_waiter;
	thpool_test_works_init (&test_waiter);

	const ThpoolWaiter waiter = { thpool_test_works_wait, thpool_test_works_wake, &test_waiter };
	test_check_unsigned_eq (thpool_set_waiter (thpool, &waiter), 0, NULL);

	thpool_test_wait_waiting (thpool, THPOOL_N_THREADS);

	ThpoolTestHold hold;
	thpool_test_notice_hold_start (&hold);

	unsigned int ended = 0;
	ThpoolTestAdder adder = { thpool, thpool_test_counter_add, thpool_test_counter_add, &ended, 1 };

	pthread_t adder_id;
	test_check_int_eq (pthread_create (&adder_id, NULL, thpool_test_adder_thread, &adder), 0, NULL);

	thpool_test_hold_wait_held (&hold);

	// its wake up is counted, and no thread got it
	test_check_unsigned_eq (thpool_get_num_threads_waiting (thpool), THPOOL_N_THREADS, NULL);

	ThpoolTestEnder ender = { thpool, 0 };

	pthread_t ender_id;
	test_check_int_eq (pthread_create (&ender_id, NULL, thpool_test_ender_destroy, &ender), 0, NULL);

	thpool_test_ender_check_waits (&ender);

	thpool_test_hold_release (&hold);
	(void) pthread_join (adder_id, NULL);
	(void) pthread_join (ender_id, NULL);

	test_check_int_eq (adder.result, 0, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&ender.ended), 1, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&ended), 1, NULL);

	thpool_test_notice_hold_end (&hold);

	thpool_test_works_end (&test_waiter);

}

// the work that a thread of the thpool gives back
typedef struct ThpoolTestReturner {

	Thpool *thpool;

	unsigned int ran;
	int result;

} ThpoolTestReturner;

static void thpool_test_returner_work (void *returner_ptr) {

	ThpoolTestReturner *returner = (ThpoolTestReturner *) returner_ptr;

	returner->result = thpool_return_work (returner->thpool, thpool_test_counter_add, NULL, &returner->ran);

}

// a thread of the thpool that gives a work back sends its notice like the one that adds a job: without the mutex,
// and the work that it gave back waits in the queue while its notice is held
static void test_thpool_notice_return_work (void) {

	Thpool *thpool = thpool_test_create_small ();
	thpool_test_notice_set (thpool, true);

	ThpoolTestReturner returner = { thpool, 0, 1 };

	// the notice of the job that gives the work back is not the one that is held
	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 0, NULL);
	thpool_test_wait_working (thpool, 1);

	test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 0, NULL);
	thpool_test_wait_working (thpool, THPOOL_SMALL_THREADS);

	test_check_int_eq (thpool_add_work (thpool, thpool_test_returner_work, &returner), 0, NULL);

	ThpoolTestHold hold;
	thpool_test_notice_hold_start (&hold);

	thpool_test_gate_open (&gate);

	thpool_test_hold_wait_held (&hold);
	test_check_int_eq (hold.locked, 0, NULL);

	// the other thread finds it, or it waits for the thread that is held
	thpool_test_hold_release (&hold);

	thpool_test_wait_counter (&returner.ran, 1);
	thpool_wait (thpool);

	test_check_int_eq (returner.result, 0, NULL);

	ThpoolStats stats;
	thpool_get_stats (thpool, &stats);
	test_check_unsigned_eq (stats.total_jobs, THPOOL_SMALL_THREADS + 2, NULL);
	test_check_unsigned_eq (stats.completed_jobs, stats.total_jobs, NULL);

	thpool_test_notice_hold_end (&hold);

	thpool_destroy (thpool);

	thpool_test_gate_end (&gate);

}

// the job is rejected, and its args released, while its notice is held: the notice does not use them
// (checked with valgrind / asan)
static void test_thpool_notice_reject (void) {

	Thpool *thpool = thpool_test_create_small ();
	thpool_test_notice_set (thpool, true);

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	for (unsigned int i = 0; i < THPOOL_SMALL_THREADS; i++) {
		test_check_int_eq (thpool_add_work (thpool, thpool_test_gate_work, &gate), 0, NULL);
	}

	thpool_test_wait_working (thpool, THPOOL_SMALL_THREADS);

	ThpoolTestHold hold;
	thpool_test_notice_hold_start (&hold);

	ThpoolTestAdder adder = {
		thpool, thpool_test_never_work, thpool_test_free_args, malloc (sizeof (unsigned int)), 1
	};

	pthread_t adder_id;
	test_check_int_eq (pthread_create (&adder_id, NULL, thpool_test_adder_thread, &adder), 0, NULL);

	thpool_test_hold_wait_held (&hold);

	// the threads are still working: only the job that waits is rejected
	const struct timespec passed = thpool_test_deadline (-THPOOL_TEST_DEADLINE);
	test_check_unsigned_eq (thpool_drain_until (thpool, false, &passed), 1, NULL);

	ThpoolStats stats;
	thpool_get_stats (thpool, &stats);
	test_check_unsigned_eq (stats.dropped_jobs, 1, NULL);

	thpool_test_hold_release (&hold);
	(void) pthread_join (adder_id, NULL);

	test_check_int_eq (adder.result, 0, NULL);

	thpool_test_gate_open (&gate);
	thpool_wait (thpool);

	test_check_unsigned_eq (thpool_test_counter_get (&gate.ran), THPOOL_SMALL_THREADS, NULL);

	thpool_test_notice_hold_end (&hold);

	thpool_destroy (thpool);

	thpool_test_gate_end (&gate);

}

// a thread that was busy takes the job before its notice is sent, and the queue is filled and emptied meanwhile:
// the late notice wakes a thread up for nothing, and no job runs twice nor is lost
static void test_thpool_notice_late (void) {

	Thpool *thpool = thpool_test_create_small ();
	thpool_test_notice_set (thpool, true);

	ThpoolTestHold hold;
	thpool_test_notice_hold_start (&hold);

	unsigned int ran = 0;
	ThpoolTestAdder adder = { thpool, thpool_test_counter_add, NULL, &ran, 1 };

	pthread_t adder_id;
	test_check_int_eq (pthread_create (&adder_id, NULL, thpool_test_adder_thread, &adder), 0, NULL);

	thpool_test_hold_wait_held (&hold);

	// the thread that the notice of the second job wakes up takes the two of them
	test_check_int_eq (thpool_add_work (thpool, thpool_test_counter_add, &ran), 0, NULL);
	thpool_test_wait_counter (&ran, 2);

	ThpoolTestGate gate;
	thpool_test_gate_init (&gate);

	thpool_test_fill (thpool, &gate);
	test_check_true (thpool_is_full (thpool));

	thpool_test_gate_open (&gate);
	thpool_wait (thpool);

	thpool_test_hold_release (&hold);
	(void) pthread_join (adder_id, NULL);

	test_check_int_eq (adder.result, 0, NULL);

	thpool_wait (thpool);

	ThpoolStats stats;
	thpool_get_stats (thpool, &stats);
	test_check_unsigned_eq (stats.total_jobs, 2 + THPOOL_SMALL_THREADS + THPOOL_SMALL_QUEUE, NULL);
	test_check_unsigned_eq (stats.completed_jobs, stats.total_jobs, NULL);
	test_check_unsigned_eq (thpool_test_counter_get (&ran), 2, NULL);

	thpool_test_notice_hold_end (&hold);

	thpool_destroy (thpool);

	thpool_test_gate_end (&gate);

}

#pragma endregion

#endif

void threads_tests_thpool (void) {

	(void) printf ("Testing THREADS thpool...\n");

	test_thpool_create ();
	test_thpool_set_name ();
	test_thpool_queue_size ();
	test_thpool_init ();
	test_thpool_add_work ();
	test_thpool_burst ();
	test_thpool_full ();
	test_thpool_return_work ();
	test_thpool_return_work_places ();
	test_thpool_wait_space ();
	test_thpool_wait_space_drain ();
	test_thpool_drain_run ();
	test_thpool_drain_reject ();
	test_thpool_drain_timeout ();
	test_thpool_drain_until_deadline ();
	test_thpool_drain_until_passed ();
	test_thpool_drain_until_idle ();
	test_thpool_stats_bucket ();
	test_thpool_stats_counts ();
	test_thpool_stats_times ();
	test_thpool_stats_dropped ();
	test_thpool_destroy_full ();
	test_thpool_signals ();
	test_thpool_init_failure ();
	test_thpool_waiter ();
	test_thpool_waiter_destroy ();
	test_thpool_waiter_invalid ();

	#ifdef CERVER_TEST_HOOKS
	test_thpool_notice_processors ();
	test_thpool_notice_ways ();
	test_thpool_notice_destroy ();
	test_thpool_notice_waiter_clear ();
	test_thpool_notice_waiter_destroy ();
	test_thpool_notice_return_work ();
	test_thpool_notice_reject ();
	test_thpool_notice_late ();
	#endif

	(void) printf ("Done!\n");

}
