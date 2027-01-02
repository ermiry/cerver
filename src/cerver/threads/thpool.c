#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <unistd.h>

#ifdef __GLIBC__
#include <gnu/libc-version.h>
#endif

#include "cerver/core/internal.h"

#include "cerver/threads/internal.h"
#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

// the first glibc whose condition does not lose a signal (its bug 25847)
#define THPOOL_NOTICE_GLIBC_MAJOR			2
#define THPOOL_NOTICE_GLIBC_MINOR			41

#define THPOOL_NOTICE_GLIBC_FORMAT			"%u.%u"
#define THPOOL_NOTICE_GLIBC_FIELDS			2

// the notice is only sent without the mutex when the threads run in one processor: there the thread that wakes up
// takes the processor from the one that woke it; with more, some numbers of threads were slower without the mutex
#define THPOOL_NOTICE_PROCESSORS			1

// how long the one that waits for the notices that are on their way sleeps between its checks
#define THPOOL_NOTICE_PAUSE_NANOSECONDS		50000

// the tests run with each of the two ways of the notice: unlocked, or any other value for the locked one
#define THPOOL_NOTICE_TEST_VARIABLE			"CERVER_TEST_THPOOL_NOTICE"
#define THPOOL_NOTICE_TEST_UNLOCKED			"unlocked"

static void *thread_do (void *thread_ptr);

// the thpool of this thread, NULL in any thread that is not one of a thpool
static __thread const Thpool *thpool_of_thread = NULL;

#pragma region thread

struct _PoolThread {

	int id;
	pthread_t thread_id;
	bool started;
	Thpool *thpool;
	// the one that waits for the thread in its teardown, NULL for a thpool of the application
	const Cerver *cerver;

};

typedef struct _PoolThread PoolThread;

static PoolThread *pool_thread_new (void) {

	PoolThread *thread = (PoolThread *) malloc (sizeof (PoolThread));
	if (thread) {
		thread->id = -1;
		thread->thread_id = 0;
		thread->started = false;
		thread->thpool = NULL;
		thread->cerver = NULL;
	}

	return thread;

}

static void pool_thread_delete (void *thread_ptr) {

	if (thread_ptr) free (thread_ptr);

}

static PoolThread *pool_thread_create (int id, Thpool *thpool, const Cerver *cerver) {

	PoolThread *thread = pool_thread_new ();
	if (thread) {
		thread->id = id;
		thread->thpool = thpool;
		thread->cerver = cerver;
	}

	return thread;

}

static unsigned int pool_thread_init (PoolThread *thread) {

	unsigned int retval = 1;

	if (!thread_create_joinable (&thread->thread_id, thread_do, thread)) {
		thread->started = true;
		retval = 0;
	}

	return retval;

}

#pragma endregion

#pragma region internal

// returns the smallest power of 2 that is >= value
static unsigned int thpool_round_power_of_two (unsigned int value) {

	unsigned int retval = 1;
	while (retval < value) retval <<= 1;

	return retval;

}

// the ring has two places more for each thread: the work that it gave back, and the next one that it gives back
static unsigned int thpool_jobs_size (const Thpool *thpool, const unsigned int queue_size) {

	return thpool_round_power_of_two (queue_size + (2 * thpool->n_threads));

}

static pthread_cond_t *thpool_cond_create (void) {

	pthread_cond_t *cond = (pthread_cond_t *) malloc (sizeof (pthread_cond_t));
	if (cond) {
		// the timed waits use the monotonic clock
		pthread_condattr_t attr;
		(void) pthread_condattr_init (&attr);
		(void) pthread_condattr_setclock (&attr, CLOCK_MONOTONIC);
		(void) pthread_cond_init (cond, &attr);
		(void) pthread_condattr_destroy (&attr);
	}

	return cond;

}

static void thpool_cond_delete (pthread_cond_t *cond) {

	if (cond) {
		(void) pthread_cond_destroy (cond);
		free (cond);
	}

}

static Thpool *thpool_new (void) {

	Thpool *thpool = (Thpool *) malloc (sizeof (Thpool));
	if (thpool) {
		thpool->namelen = 0;
		(void) memset (thpool->name, 0, THPOOL_NAME_SIZE);

		thpool->n_threads = 0;
		thpool->threads = NULL;

		thpool->keep_alive = false;
		thpool->accepting = false;
		thpool->num_threads_alive = 0;
		thpool->num_threads_working = 0;

		thpool->jobs = NULL;
		thpool->queue_size = 0;
		thpool->queue_start = 0;
		thpool->queue_count = 0;

		thpool->mutex = NULL;
		thpool->has_jobs = NULL;
		thpool->has_space = NULL;
		thpool->threads_all_idle = NULL;

		thpool->space_fd = -1;
		thpool->space_waiting = false;

		(void) memset (&thpool->stats, 0, sizeof (ThpoolStats));

		thpool->queue_awaited = 0;

		(void) memset (&thpool->waiter, 0, sizeof (ThpoolWaiter));
		thpool->num_threads_waiting = 0;
		thpool->waiter_wakes = 0;

		thpool->jobs_size = 0;
		thpool->queue_returned = 0;

		thpool->notice_unlocked = false;
		thpool->notices = 0;
	}

	return thpool;

}

static void thpool_delete (Thpool *thpool) {

	if (thpool->threads) {
		for (unsigned int i = 0; i < thpool->n_threads; i++) {
			pool_thread_delete (thpool->threads[i]);
		}

		free (thpool->threads);
	}

	if (thpool->jobs) free (thpool->jobs);

	if (thpool->mutex) {
		(void) pthread_mutex_destroy (thpool->mutex);
		free (thpool->mutex);
	}

	thpool_cond_delete (thpool->has_jobs);
	thpool_cond_delete (thpool->has_space);
	thpool_cond_delete (thpool->threads_all_idle);

	if (thpool->space_fd > -1) (void) close (thpool->space_fd);

	free (thpool);

}

static bool thpool_is_valid (const Thpool *thpool) {

	return (
		thpool->threads && thpool->jobs && thpool->mutex
		&& thpool->has_jobs && thpool->has_space && thpool->threads_all_idle
		&& (thpool->space_fd > -1)
	);

}

// wakes up the thread that waits in thpool_wait_space ()
// must be called with the mutex locked
static void thpool_space_notify (Thpool *thpool) {

	if (thpool->space_waiting) {
		const uint64_t value = 1;

		// it can only fail if the counter is full, then the waiter already wakes up
		if (write (thpool->space_fd, &value, sizeof (uint64_t)) < 0) {
			thpool->space_waiting = false;
		}
	}

}

static void thpool_space_clear (Thpool *thpool) {

	uint64_t value = 0;

	// a non blocking eventfd without notifications fails with EAGAIN
	if (read (thpool->space_fd, &value, sizeof (uint64_t)) < 0) {
		value = 0;
	}

}

#pragma region stats

static u64 thpool_elapsed_microseconds (
	const struct timespec *start, const struct timespec *end
) {

	const long long elapsed =
		((long long) (end->tv_sec - start->tv_sec) * THPOOL_MICROSECONDS_PER_SECOND)
		+ ((end->tv_nsec - start->tv_nsec) / THPOOL_NANOSECONDS_PER_MICROSECOND);

	return (elapsed > 0) ? (u64) elapsed : 0;

}

static u64 thpool_elapsed_since (const struct timespec *start) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return thpool_elapsed_microseconds (start, &now);

}

// the stats methods must be called with the mutex locked
static void thpool_stats_queued (Thpool *thpool) {

	thpool->stats.total_jobs += 1;

	if (thpool->queue_count > thpool->stats.max_queued) {
		thpool->stats.max_queued = thpool->queue_count;
	}

}

static void thpool_stats_waited (Thpool *thpool, const ThpoolJob *job) {

	const u64 elapsed = thpool_elapsed_since (&job->queued);

	thpool->stats.wait_total_microseconds += elapsed;
	thpool->stats.wait_histogram[thpool_histogram_bucket (elapsed)] += 1;

}

static void thpool_stats_completed (Thpool *thpool, const struct timespec *start) {

	const u64 elapsed = thpool_elapsed_since (start);

	thpool->stats.completed_jobs += 1;
	thpool->stats.run_total_microseconds += elapsed;
	thpool->stats.run_histogram[thpool_histogram_bucket (elapsed)] += 1;

}

#pragma endregion

// the jobs of the queue changed: the threads that ask whether a job waits read them without the mutex
static void thpool_queue_changed (Thpool *thpool) {

	__atomic_store_n (&thpool->queue_awaited, thpool->queue_count, __ATOMIC_RELEASE);

}

#pragma region notice

// the notice of a job that entered the queue: the one that pushed it sends it once it unlocked the mutex, so the
// thread that wakes up does not find the mutex locked
typedef struct ThpoolNotice {

	Thpool *thpool;
	ThpoolWaiter waiter;
	bool wake;

} ThpoolNotice;

// with a glibc that can lose a signal, and with any other library, the notice is still sent with the mutex locked:
// without it a thread can start to wait while another one signals, one more of the crossings that the bug needs
static bool thpool_notice_glibc_is_unlocked (void) {

	bool retval = false;

	#ifdef __GLIBC__
	unsigned int major = 0;
	unsigned int minor = 0;
	if (sscanf (gnu_get_libc_version (), THPOOL_NOTICE_GLIBC_FORMAT, &major, &minor) == THPOOL_NOTICE_GLIBC_FIELDS) {
		retval = (major > THPOOL_NOTICE_GLIBC_MAJOR)
			|| ((major == THPOOL_NOTICE_GLIBC_MAJOR) && (minor >= THPOOL_NOTICE_GLIBC_MINOR));
	}
	#endif

	return retval;

}

// the processors that the thread that creates the thpool can use, 0 when they can not be read: the threads that it
// starts inherit them
static unsigned int thpool_notice_processors (void) {

	unsigned int retval = 0;

	cpu_set_t processors;
	CPU_ZERO (&processors);
	if (!sched_getaffinity (0, sizeof (cpu_set_t), &processors)) {
		retval = (unsigned int) CPU_COUNT (&processors);
	}

	return retval;

}

static bool thpool_notice_is_unlocked (void) {

	#ifdef CERVER_TEST_HOOKS
	const char *forced = getenv (THPOOL_NOTICE_TEST_VARIABLE);
	if (forced) return !strcmp (forced, THPOOL_NOTICE_TEST_UNLOCKED);
	#endif

	return thpool_notice_glibc_is_unlocked () && (thpool_notice_processors () == THPOOL_NOTICE_PROCESSORS);

}

#ifdef CERVER_TEST_HOOKS

void (*thpool_notice_hook)(Thpool *thpool) = NULL;

static void thpool_notice_test (Thpool *thpool) {

	void (*hook)(Thpool *) = __atomic_load_n (&thpool_notice_hook, __ATOMIC_SEQ_CST);
	if (hook) hook (thpool);

}

#endif

// neither the job nor its args are touched here: a thread can have taken it, and a drain can have rejected it
static void thpool_notice_send (const ThpoolNotice *notice) {

	Thpool *thpool = notice->thpool;

	#ifdef CERVER_TEST_HOOKS
	thpool_notice_test (thpool);
	#endif

	(void) pthread_cond_signal (thpool->has_jobs);

	if (notice->wake) notice->waiter.wake (notice->waiter.args, 1);

	// the last time that the thpool is used: the one that deletes it, or that clears its waiter, waits for it
	(void) __atomic_sub_fetch (&thpool->notices, 1, __ATOMIC_RELEASE);

}

// the notice that was not sent with the mutex locked, once it is unlocked
static void thpool_notice_send_pending (const ThpoolNotice *notice) {

	if (notice->thpool) thpool_notice_send (notice);

}

// waits until no notice is on its way: the ones that send them do not take the mutex, and a wait that spins would
// keep the only processor from them
// must be called with the mutex locked, so that no other notice starts
static void thpool_notices_wait (Thpool *thpool) {

	const struct timespec pause = { 0, THPOOL_NOTICE_PAUSE_NANOSECONDS };

	while (__atomic_load_n (&thpool->notices, __ATOMIC_ACQUIRE)) {
		(void) nanosleep (&pause, NULL);
	}

}

#pragma endregion

// the queue methods must be called with the mutex locked
// the notice is sent here when the thpool keeps the mutex for it; if not, the caller sends it once it unlocked it
static void thpool_queue_push (
	Thpool *thpool,
	void (*work) (void *), void (*reject) (void *),
	void *args, const bool returned,
	ThpoolNotice *notice
) {

	unsigned int idx = (thpool->queue_start + thpool->queue_count) & (thpool->jobs_size - 1);

	thpool->jobs[idx].work = work;
	thpool->jobs[idx].reject = reject;
	thpool->jobs[idx].args = args;
	thpool->jobs[idx].returned = returned;
	(void) clock_gettime (CLOCK_MONOTONIC, &thpool->jobs[idx].queued);

	thpool->queue_count += 1;
	if (returned) thpool->queue_returned += 1;
	thpool_queue_changed (thpool);

	thpool_stats_queued (thpool);

	notice->thpool = thpool;
	notice->waiter = thpool->waiter;
	notice->wake = false;

	// a thread that waits on the waiter does not see the condition: one more wake up only when no other one
	// is already going to wake each of them
	// a wake up that is counted is always sent: the one that wakes every thread up does not send it again
	if (thpool->waiter.wake && (thpool->num_threads_waiting > thpool->waiter_wakes)) {
		thpool->waiter_wakes += 1;
		notice->wake = true;
	}

	(void) __atomic_add_fetch (&thpool->notices, 1, __ATOMIC_RELEASE);

	if (!thpool->notice_unlocked) {
		thpool_notice_send (notice);
		notice->thpool = NULL;
	}

}

// wakes up every thread that waits on the waiter, with the mutex
static void thpool_waiter_wake_all (Thpool *thpool, const ThpoolWaiter *waiter) {

	const unsigned int missing = (thpool->num_threads_waiting > thpool->waiter_wakes) ?
		(thpool->num_threads_waiting - thpool->waiter_wakes) : 0;

	if (waiter->wake && missing) {
		thpool->waiter_wakes += missing;
		waiter->wake (waiter->args, missing);
	}

}

// the works that were given back do not count: a queue full of them would not take any other one while they wait
// a place for each thread is always left for the next work that it gives back
static bool thpool_queue_is_full (const Thpool *thpool) {

	return ((thpool->queue_count - thpool->queue_returned) >= thpool->queue_size)
		|| (thpool->queue_count >= (thpool->jobs_size - thpool->n_threads));

}

static ThpoolJob thpool_queue_pop (Thpool *thpool) {

	ThpoolJob job = thpool->jobs[thpool->queue_start];

	thpool->jobs[thpool->queue_start].work = NULL;
	thpool->jobs[thpool->queue_start].reject = NULL;
	thpool->jobs[thpool->queue_start].args = NULL;

	thpool->queue_start = (thpool->queue_start + 1) & (thpool->jobs_size - 1);
	thpool->queue_count -= 1;
	if (job.returned) thpool->queue_returned -= 1;
	thpool_queue_changed (thpool);

	// it can still be full: the job was one that was given back
	if (!thpool_queue_is_full (thpool)) {
		(void) pthread_cond_signal (thpool->has_space);
		thpool_space_notify (thpool);
	}

	return job;

}

// removes every queued job and rejects them without the lock
static void thpool_queue_reject_all (Thpool *thpool) {

	(void) pthread_mutex_lock (thpool->mutex);

	while (thpool->queue_count) {
		ThpoolJob job = thpool_queue_pop (thpool);
		thpool->stats.dropped_jobs += 1;

		(void) pthread_mutex_unlock (thpool->mutex);

		if (job.reject) job.reject (job.args);

		(void) pthread_mutex_lock (thpool->mutex);
	}

	if (!thpool->num_threads_working) {
		(void) pthread_cond_broadcast (thpool->threads_all_idle);
	}

	(void) pthread_mutex_unlock (thpool->mutex);

}

static void thread_do_waiting_set (Thpool *thpool, const unsigned int waiting) {

	__atomic_store_n (&thpool->num_threads_waiting, waiting, __ATOMIC_RELEASE);

}

// the thread waits on the waiter without the mutex; one that clears the waiter waits until none uses it
// must be called with the mutex locked, returns true with a work for the thread in job
static bool thread_do_wait_waiter (Thpool *thpool, ThpoolJob *job) {

	const ThpoolWaiter waiter = thpool->waiter;

	thread_do_waiting_set (thpool, thpool->num_threads_waiting + 1);

	(void) pthread_mutex_unlock (thpool->mutex);

	const ThpoolWaited waited = waiter.wait (waiter.args, job);

	(void) pthread_mutex_lock (thpool->mutex);

	thread_do_waiting_set (thpool, thpool->num_threads_waiting - 1);

	if ((waited == THPOOL_WAITED_WOKEN) && thpool->waiter_wakes) thpool->waiter_wakes -= 1;

	if (!thpool->num_threads_waiting) (void) pthread_cond_broadcast (thpool->threads_all_idle);

	return (waited == THPOOL_WAITED_WORK);

}

// the work that the waiter gave is a job that entered and left at once: it never waited in the queue
static void thread_do_waiter_job (Thpool *thpool) {

	thpool->stats.total_jobs += 1;

}

// waits for a job: the one of the queue goes first, then the waiter, or the condition without it
// returns false when the thread must exit, with the mutex locked
static bool thread_do_wait (Thpool *thpool, ThpoolJob *job) {

	bool has_job = false;

	while (!has_job && (thpool->queue_count || thpool->keep_alive)) {
		if (thpool->queue_count) {
			*job = thpool_queue_pop (thpool);
			thpool_stats_waited (thpool, job);

			has_job = true;
		}

		else if (thpool->waiter.wait) {
			has_job = thread_do_wait_waiter (thpool, job);
			if (has_job) thread_do_waiter_job (thpool);
		}

		else {
			(void) pthread_cond_wait (thpool->has_jobs, thpool->mutex);
		}
	}

	return has_job;

}

static void thread_do_finish_job (Thpool *thpool) {

	thpool->num_threads_working -= 1;

	if (!thpool->num_threads_working && !thpool->queue_count) {
		(void) pthread_cond_broadcast (thpool->threads_all_idle);
	}

}

static void *thread_do (void *thread_ptr) {

	PoolThread *thread = (PoolThread *) thread_ptr;
	Thpool *thpool = thread->thpool;

	thpool_of_thread = thpool;

	(void) cerver_thread_enter (thread->cerver);

	if (thpool->namelen) {
		(void) thread_set_name (
			"thpool-%s-%d",
			thpool->name, thread->id
		);
	}

	(void) pthread_mutex_lock (thpool->mutex);

	// mark thread as alive
	thpool->num_threads_alive += 1;
	(void) pthread_cond_broadcast (thpool->threads_all_idle);

	// the queued jobs are still executed after keep_alive is false,
	// except when thpool_destroy () rejected them first
	ThpoolJob job = { NULL, NULL, NULL, { 0, 0 }, false };
	while (thread_do_wait (thpool, &job)) {
		thpool->num_threads_working += 1;

		(void) pthread_mutex_unlock (thpool->mutex);

		struct timespec start = { 0, 0 };
		(void) clock_gettime (CLOCK_MONOTONIC, &start);

		if (job.work) job.work (job.args);

		(void) pthread_mutex_lock (thpool->mutex);

		thpool_stats_completed (thpool, &start);

		thread_do_finish_job (thpool);
	}

	thpool->num_threads_alive -= 1;
	(void) pthread_cond_broadcast (thpool->threads_all_idle);

	(void) pthread_mutex_unlock (thpool->mutex);

	return NULL;

}

// stops every thread and joins the ones that were started
static void thpool_threads_stop (Thpool *thpool) {

	(void) pthread_mutex_lock (thpool->mutex);

	thpool->keep_alive = false;
	thpool->accepting = false;

	(void) pthread_cond_broadcast (thpool->has_jobs);
	(void) pthread_cond_broadcast (thpool->has_space);
	thpool_space_notify (thpool);

	thpool_waiter_wake_all (thpool, &thpool->waiter);

	(void) pthread_mutex_unlock (thpool->mutex);

	for (unsigned int i = 0; i < thpool->n_threads; i++) {
		PoolThread *thread = thpool->threads[i];
		if (thread && thread->started) {
			(void) pthread_join (thread->thread_id, NULL);
			thread->started = false;
		}
	}

}

static unsigned int thpool_threads_start (Thpool *thpool, const Cerver *cerver) {

	unsigned int errors = 0;

	for (unsigned int i = 0; i < thpool->n_threads; i++) {
		thpool->threads[i] = pool_thread_create ((int) i, thpool, cerver);
		if (!thpool->threads[i] || pool_thread_init (thpool->threads[i])) {
			errors = 1;
			break;
		}
	}

	return errors;

}

static void thpool_threads_wait_alive (Thpool *thpool) {

	(void) pthread_mutex_lock (thpool->mutex);

	while (thpool->num_threads_alive != thpool->n_threads) {
		(void) pthread_cond_wait (thpool->threads_all_idle, thpool->mutex);
	}

	(void) pthread_mutex_unlock (thpool->mutex);

}

static void thpool_deadline_create (
	struct timespec *deadline, time_t timeout
) {

	(void) clock_gettime (CLOCK_MONOTONIC, deadline);
	deadline->tv_sec += timeout;

}

// waits until there is nothing queued nor running
// returns 0 when idle, 1 if the deadline was reached or it is not valid
static unsigned int thpool_wait_idle (
	Thpool *thpool, const struct timespec *deadline
) {

	unsigned int retval = 0;

	(void) pthread_mutex_lock (thpool->mutex);

	while (thpool->queue_count || thpool->num_threads_working) {
		int result = deadline ?
			pthread_cond_timedwait (thpool->threads_all_idle, thpool->mutex, deadline) :
			pthread_cond_wait (thpool->threads_all_idle, thpool->mutex);

		// also with a deadline that is not valid, that would fail forever
		if (result) {
			retval = 1;
			break;
		}
	}

	(void) pthread_mutex_unlock (thpool->mutex);

	return retval;

}

static int thpool_add_work_internal (
	Thpool *thpool,
	void (*work) (void *), void (*reject) (void *),
	void *args, bool wait
) {

	int retval = 1;

	ThpoolNotice notice = { NULL, { NULL, NULL, NULL }, false };

	(void) pthread_mutex_lock (thpool->mutex);

	if (wait && thpool->accepting && thpool_queue_is_full (thpool)) {
		thpool->stats.waited_jobs += 1;
	}

	while (wait && thpool->accepting && thpool_queue_is_full (thpool)) {
		(void) pthread_cond_wait (thpool->has_space, thpool->mutex);
	}

	if (thpool->accepting && !thpool_queue_is_full (thpool)) {
		thpool_queue_push (thpool, work, reject, args, false, &notice);
		retval = 0;
	}

	else {
		thpool->stats.rejected_jobs += 1;
	}

	(void) pthread_mutex_unlock (thpool->mutex);

	thpool_notice_send_pending (&notice);

	return retval;

}

#pragma endregion

#pragma region public

// creates a new thpool with n threads
Thpool *thpool_create (unsigned int n_threads) {

	Thpool *thpool = thpool_new ();
	if (thpool) {
		thpool->n_threads = n_threads;
		thpool->threads = (PoolThread **) calloc (thpool->n_threads ? thpool->n_threads : 1, sizeof (PoolThread *));

		thpool->queue_size = thpool_round_power_of_two (
			n_threads * THPOOL_DEFAULT_QUEUE_SIZE_FACTOR
		);

		thpool->jobs_size = thpool_jobs_size (thpool, thpool->queue_size);
		thpool->jobs = (ThpoolJob *) calloc (thpool->jobs_size, sizeof (ThpoolJob));

		thpool->mutex = (pthread_mutex_t *) malloc (sizeof (pthread_mutex_t));
		if (thpool->mutex) (void) pthread_mutex_init (thpool->mutex, NULL);

		thpool->has_jobs = thpool_cond_create ();
		thpool->has_space = thpool_cond_create ();
		thpool->threads_all_idle = thpool_cond_create ();

		thpool->space_fd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);

		thpool->notice_unlocked = thpool_notice_is_unlocked ();

		if (!thpool_is_valid (thpool)) {
			thpool_delete (thpool);
			thpool = NULL;
		}
	}

	return thpool;

}

// sets how many jobs can wait in the queue
// it is always rounded up to a power of 2
// must be called before thpool_init ()
// returns 0 on success, 1 on error
unsigned int thpool_set_queue_size (
	Thpool *thpool, unsigned int queue_size
) {

	unsigned int retval = 1;

	if (thpool && queue_size && (queue_size <= THPOOL_MAX_QUEUE_SIZE) && !thpool->keep_alive) {
		unsigned int size = thpool_round_power_of_two (queue_size);

		const unsigned int jobs_size = thpool_jobs_size (thpool, size);

		ThpoolJob *jobs = (ThpoolJob *) calloc (jobs_size, sizeof (ThpoolJob));
		if (jobs) {
			free (thpool->jobs);

			thpool->jobs = jobs;
			thpool->jobs_size = jobs_size;
			thpool->queue_size = size;
			thpool->queue_start = 0;
			thpool->queue_count = 0;
			thpool->queue_returned = 0;

			retval = 0;
		}
	}

	return retval;

}

// initializes the thpool
// must be called after thpool_create ()
// returns 0 on success, 1 on error
unsigned int thpool_init (Thpool *thpool) {

	return thpool_init_of (thpool, NULL);

}

unsigned int thpool_init_of (Thpool *thpool, const Cerver *cerver) {

	unsigned int retval = 1;

	if (thpool && thpool->n_threads && !thpool->keep_alive) {
		(void) pthread_mutex_lock (thpool->mutex);
		thpool->keep_alive = true;
		thpool->accepting = true;
		(void) pthread_mutex_unlock (thpool->mutex);

		if (!thpool_threads_start (thpool, cerver)) {
			thpool_threads_wait_alive (thpool);
			retval = 0;
		}

		else {
			cerver_log_error (
				"thpool_init () - failed to start thpool %s threads",
				thpool->name
			);

			// the threads that did start are stopped
			thpool_threads_stop (thpool);
		}
	}

	return retval;

}

// sets the name for the thpool
void thpool_set_name (Thpool *thpool, const char *name) {

	if (thpool && name) {
		(void) c_string_copy_bounded (thpool->name, name, THPOOL_NAME_SIZE);
		thpool->namelen = strlen (thpool->name);
	}

}

// gets the current number of threads that are alive (running) in the thpool
unsigned int thpool_get_num_threads_alive (Thpool *thpool) {

	unsigned int retval = 0;

	if (thpool) {
		(void) pthread_mutex_lock (thpool->mutex);
		retval = thpool->num_threads_alive;
		(void) pthread_mutex_unlock (thpool->mutex);
	}

	return retval;

}

// gets the current number of threads that are busy working in a job
unsigned int thpool_get_num_threads_working (Thpool *thpool) {

	unsigned int retval = 0;

	if (thpool) {
		(void) pthread_mutex_lock (thpool->mutex);
		retval = thpool->num_threads_working;
		(void) pthread_mutex_unlock (thpool->mutex);
	}

	return retval;

}

// gets how many jobs are waiting in the queue
unsigned int thpool_get_queued (Thpool *thpool) {

	unsigned int retval = 0;

	if (thpool) {
		(void) pthread_mutex_lock (thpool->mutex);
		retval = thpool->queue_count;
		(void) pthread_mutex_unlock (thpool->mutex);
	}

	return retval;

}

// the jobs that wait and are not ones that a thread gave back a moment ago: the queue is in the order in which they
// entered it, so the first one that is too new ends the count of the ones that were given back
unsigned int thpool_get_queued_waiting (
	Thpool *thpool, const unsigned int age, const unsigned int each, const unsigned int most
) {

	unsigned int retval = 0;

	if (thpool) {
		(void) pthread_mutex_lock (thpool->mutex);

		retval = thpool->queue_count - thpool->queue_returned;

		if (thpool->queue_returned) {
			u64 needed = (u64) age + ((u64) each * thpool->queue_returned);
			if (needed > most) needed = most;

			needed *= THPOOL_MICROSECONDS_PER_MILLISECOND;

			struct timespec now = { 0, 0 };
			(void) clock_gettime (CLOCK_MONOTONIC, &now);

			bool old = true;
			for (unsigned int idx = 0; old && (idx < thpool->queue_count); idx++) {
				const ThpoolJob *job = &thpool->jobs[(thpool->queue_start + idx) & (thpool->jobs_size - 1)];

				old = (thpool_elapsed_microseconds (&job->queued, &now) >= needed);
				if (old && job->returned) retval += 1;
			}
		}

		(void) pthread_mutex_unlock (thpool->mutex);
	}

	return retval;

}

// whether a job waits in the queue, without the mutex
bool thpool_has_queued (const Thpool *thpool) {

	return thpool && (__atomic_load_n (&thpool->queue_awaited, __ATOMIC_ACQUIRE) > 0);

}

// the threads that wait on the waiter that is cleared are woken up, and none of them uses it after the call:
// they wait on the condition of the queue from now on
// must be called with the mutex locked
static void thpool_waiter_clear (Thpool *thpool) {

	const ThpoolWaiter waiter = thpool->waiter;

	(void) memset (&thpool->waiter, 0, sizeof (ThpoolWaiter));

	thpool_waiter_wake_all (thpool, &waiter);

	while (thpool->num_threads_waiting) {
		(void) pthread_cond_wait (thpool->threads_all_idle, thpool->mutex);
	}

	// a notice that copied the waiter can still be on its way: its owner can end it after the call
	thpool_notices_wait (thpool);

}

unsigned int thpool_set_waiter (Thpool *thpool, const ThpoolWaiter *waiter) {

	unsigned int retval = 1;

	const bool sets = waiter && waiter->wait;

	if (thpool && (!sets || waiter->wake)) {
		(void) pthread_mutex_lock (thpool->mutex);

		if (thpool->waiter.wait) thpool_waiter_clear (thpool);

		// the wake ups of a waiter that was cleared are not the ones of another
		thpool->waiter_wakes = 0;

		if (sets) thpool->waiter = *waiter;

		// the threads that wait on the condition wait on the waiter from now on
		(void) pthread_cond_broadcast (thpool->has_jobs);

		(void) pthread_mutex_unlock (thpool->mutex);

		retval = 0;
	}

	return retval;

}

unsigned int thpool_get_num_threads_waiting (const Thpool *thpool) {

	return thpool ? __atomic_load_n (&thpool->num_threads_waiting, __ATOMIC_ACQUIRE) : 0;

}

bool thpool_is_of_thread (const Thpool *thpool) {

	return thpool && (thpool_of_thread == thpool);

}

// gets how many jobs can wait in the queue
unsigned int thpool_get_queue_size (Thpool *thpool) {

	unsigned int retval = 0;

	if (thpool) {
		(void) pthread_mutex_lock (thpool->mutex);
		retval = thpool->queue_size;
		(void) pthread_mutex_unlock (thpool->mutex);
	}

	return retval;

}

// copies the current stats of the thpool
void thpool_get_stats (Thpool *thpool, ThpoolStats *stats) {

	if (thpool && stats) {
		(void) pthread_mutex_lock (thpool->mutex);
		(void) memcpy (stats, &thpool->stats, sizeof (ThpoolStats));
		(void) pthread_mutex_unlock (thpool->mutex);
	}

}

// returns the bucket of the histograms for an elapsed time
unsigned int thpool_histogram_bucket (const u64 microseconds) {

	unsigned int bucket = 0;
	while (
		(bucket <= THPOOL_HISTOGRAM_MAX_EXPONENT)
		&& (microseconds > (((u64) 1 << bucket) * THPOOL_MICROSECONDS_PER_MILLISECOND))
	) {
		bucket += 1;
	}

	return bucket;

}

static void thpool_histogram_print (
	const char *name, const u64 histogram[THPOOL_HISTOGRAM_BUCKETS]
) {

	cerver_log_msg ("%s:", name);

	for (unsigned int i = 0; i <= THPOOL_HISTOGRAM_MAX_EXPONENT; i++) {
		if (histogram[i]) {
			cerver_log_msg ("\t<= %lu ms: %lu", ((u64) 1 << i), histogram[i]);
		}
	}

	if (histogram[THPOOL_HISTOGRAM_BUCKETS - 1]) {
		cerver_log_msg (
			"\t> %lu ms: %lu",
			((u64) 1 << THPOOL_HISTOGRAM_MAX_EXPONENT),
			histogram[THPOOL_HISTOGRAM_BUCKETS - 1]
		);
	}

}

// prints the stats with the cerver log
void thpool_stats_print (const ThpoolStats *stats) {

	if (stats) {
		cerver_log_msg ("Thpool total jobs:             %lu", stats->total_jobs);
		cerver_log_msg ("Thpool completed jobs:         %lu", stats->completed_jobs);
		cerver_log_msg ("Thpool rejected jobs:          %lu", stats->rejected_jobs);
		cerver_log_msg ("Thpool dropped jobs:           %lu", stats->dropped_jobs);
		cerver_log_msg ("Thpool waited jobs:            %lu", stats->waited_jobs);
		cerver_log_msg ("Thpool max queued:             %u", stats->max_queued);
		cerver_log_msg ("Thpool wait total (us):        %lu", stats->wait_total_microseconds);
		cerver_log_msg ("Thpool run total (us):         %lu", stats->run_total_microseconds);

		thpool_histogram_print ("Thpool wait", stats->wait_histogram);
		thpool_histogram_print ("Thpool run", stats->run_histogram);
	}

}

// returns true if the thpool does NOT have any working thread
bool thpool_is_empty (Thpool *thpool) {

	bool retval = false;

	if (thpool) {
		(void) pthread_mutex_lock (thpool->mutex);

		retval = (thpool->num_threads_working == 0);

		(void) pthread_mutex_unlock (thpool->mutex);
	}

	return retval;

}

// returns true if a new job can NOT be queued right now
bool thpool_is_full (Thpool *thpool) {

	bool retval = true;

	if (thpool) {
		(void) pthread_mutex_lock (thpool->mutex);

		retval = (!thpool->accepting || thpool_queue_is_full (thpool));

		(void) pthread_mutex_unlock (thpool->mutex);
	}

	return retval;

}

// adds a work to the thpool's job queue without blocking
int thpool_add_work (
	Thpool *thpool, void (*work) (void *), void *args
) {

	return (thpool && work) ? thpool_add_work_internal (
		thpool, work, NULL, args, false
	) : 1;

}

// works like thpool_add_work () but reject is called
// with the args if the job is dropped before it runs
int thpool_add_work_with_reject (
	Thpool *thpool,
	void (*work) (void *), void (*reject) (void *),
	void *args
) {

	return (thpool && work) ? thpool_add_work_internal (
		thpool, work, reject, args, false
	) : 1;

}

// gives back the work of a thread of the thpool, that ends right after this and takes the first one of the queue:
// each thread gives back one at most before that, so there is always a place for it
int thpool_return_work (
	Thpool *thpool,
	void (*work) (void *), void (*reject) (void *),
	void *args
) {

	int retval = 1;

	if (thpool && work) {
		ThpoolNotice notice = { NULL, { NULL, NULL, NULL }, false };

		(void) pthread_mutex_lock (thpool->mutex);

		if (thpool->accepting && (thpool->queue_count < thpool->jobs_size)) {
			thpool_queue_push (thpool, work, reject, args, true, &notice);
			retval = 0;
		}

		else {
			thpool->stats.rejected_jobs += 1;
		}

		(void) pthread_mutex_unlock (thpool->mutex);

		thpool_notice_send_pending (&notice);
	}

	return retval;

}

bool thpool_is_accepting (Thpool *thpool) {

	(void) pthread_mutex_lock (thpool->mutex);

	const bool accepting = thpool->accepting;

	(void) pthread_mutex_unlock (thpool->mutex);

	return accepting;

}

// blocks while the queue is full until there is space
int thpool_add_work_wait (
	Thpool *thpool,
	void (*work) (void *), void (*reject) (void *),
	void *args
) {

	return (thpool && work) ? thpool_add_work_internal (
		thpool, work, reject, args, true
	) : 1;

}

// returns 0 if a job can be queued, 1 if the queue is full
// or the thpool is not accepting jobs, -1 if the caller must wait
static int thpool_wait_space_check (Thpool *thpool, const bool wait) {

	int retval = 1;

	(void) pthread_mutex_lock (thpool->mutex);

	if (thpool->accepting) {
		if (!thpool_queue_is_full (thpool)) retval = 0;
		else if (wait) retval = -1;
	}

	// a notification is only written while there is someone waiting
	thpool->space_waiting = (retval == -1);

	if (retval == -1) thpool->stats.waited_jobs += 1;

	(void) pthread_mutex_unlock (thpool->mutex);

	return retval;

}

// ends a wait of thpool_wait_space () like its timeout, a signal handler can call it
// without a wait it ends the next one
void thpool_wait_space_end (const Thpool *thpool) {

	const uint64_t value = 1;

	// a full counter already ends the wait
	const ssize_t written = write (thpool->space_fd, &value, sizeof (uint64_t));
	(void) written;

}

// waits until a new job can be queued, the thpool stops accepting jobs,
// the timeout (in ms) expires or a signal interrupts the wait
int thpool_wait_space (Thpool *thpool, int timeout) {

	int retval = 1;

	if (thpool) {
		retval = thpool_wait_space_check (thpool, true);
		if (retval == -1) {
			struct pollfd poll_fd = { thpool->space_fd, POLLIN, 0 };
			const int result = poll (&poll_fd, 1, timeout);
			const int error = errno;

			if (result > 0) thpool_space_clear (thpool);

			retval = thpool_wait_space_check (thpool, false);

			// the signal is reported only if the wait did not end with space
			if ((result < 0) && (error == EINTR) && retval) {
				errno = EINTR;
				retval = -1;
			}
		}
	}

	return retval;

}

// wait until all jobs have finished
void thpool_wait (Thpool *thpool) {

	if (thpool) {
		(void) thpool_wait_idle (thpool, NULL);
	}

}

// stops accepting new jobs, the queued ones are rejected when they are not going to run
static void thpool_drain_start (Thpool *thpool, bool run_queued) {

	(void) pthread_mutex_lock (thpool->mutex);

	thpool->accepting = false;
	(void) pthread_cond_broadcast (thpool->has_space);
	thpool_space_notify (thpool);

	(void) pthread_mutex_unlock (thpool->mutex);

	if (!run_queued) thpool_queue_reject_all (thpool);

}

// waits until the deadline, the jobs that could not run in time are rejected
// returns 0 when every job finished, 1 if the deadline was reached
static unsigned int thpool_drain_wait (
	Thpool *thpool, const struct timespec *deadline
) {

	const unsigned int retval = thpool_wait_idle (thpool, deadline);

	if (retval) thpool_queue_reject_all (thpool);

	return retval;

}

// stops accepting new jobs and waits for the current ones
unsigned int thpool_drain (
	Thpool *thpool, bool run_queued, time_t timeout
) {

	unsigned int retval = 0;

	if (thpool) {
		thpool_drain_start (thpool, run_queued);

		// the rejected jobs do not take time from the timeout
		struct timespec deadline;
		thpool_deadline_create (&deadline, timeout);

		retval = thpool_drain_wait (
			thpool, (timeout == THPOOL_DRAIN_TIMEOUT_NONE) ? NULL : &deadline
		);
	}

	return retval;

}

// works like thpool_drain () but with a deadline of CLOCK_MONOTONIC
unsigned int thpool_drain_until (
	Thpool *thpool, bool run_queued, const struct timespec *deadline
) {

	unsigned int retval = 0;

	if (thpool) {
		thpool_drain_start (thpool, run_queued);

		retval = thpool_drain_wait (thpool, deadline);
	}

	return retval;

}

// stops the threads, waits for them to finish their current job
// rejects every job that is still queued and deletes the thpool
void thpool_destroy (Thpool *thpool) {

	if (thpool) {
		(void) pthread_mutex_lock (thpool->mutex);
		thpool->accepting = false;
		(void) pthread_mutex_unlock (thpool->mutex);

		thpool_queue_reject_all (thpool);

		thpool_threads_stop (thpool);

		// a job that was added while the threads stopped
		thpool_queue_reject_all (thpool);

		// the one that added the last job can still be about to send its notice
		(void) pthread_mutex_lock (thpool->mutex);
		thpool_notices_wait (thpool);
		(void) pthread_mutex_unlock (thpool->mutex);

		thpool_delete (thpool);
	}

}

#pragma endregion
