#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerver/threads/thpool.h>

#include "faults.h"

// the allocators of glibc, exported for the programs that replace malloc ()
#ifdef __cplusplus
extern "C" {
#endif

extern void *__libc_malloc (size_t size);
extern void *__libc_calloc (size_t count, size_t size);
extern void *__libc_realloc (void *pointer, size_t size);
extern void __libc_free (void *pointer);

#ifdef __cplusplus
}
#endif

// the definitions match the declarations of glibc, that do not throw in C++
#ifdef __cplusplus
#define FAULTS_NO_THROW					noexcept (true)
#define FAULTS_LINKAGE					extern "C"
#else
#define FAULTS_NO_THROW
#define FAULTS_LINKAGE
#endif

typedef int (*FaultsThreadCreate) (
	pthread_t *thread, const pthread_attr_t *attributes,
	void *(*work) (void *), void *arguments
);

typedef int (*FaultsClockGettime) (clockid_t clock, struct timespec *time);

typedef int (*FaultsPoll) (struct pollfd *fds, nfds_t count, int timeout);

typedef int (*FaultsEpollControl) (int epoll_fd, int operation, int fd, struct epoll_event *event);

// what epoll_ctl () returns when it fails
#define FAULTS_EPOLL_FAILED				(-1)

typedef int (*FaultsPipe) (int *fds, int flags);

// what pipe2 () returns when it fails
#define FAULTS_PIPE_FAILED				(-1)

typedef int (*FaultsThpoolAdd) (Thpool *thpool, void (*work) (void *), void (*reject) (void *), void *args);

// what thpool_add_work_with_reject () returns when it does not take the work, and the time between two looks at the hold
#define FAULTS_THPOOL_REFUSED			1
#define FAULTS_THPOOL_NANOSECONDS		1000000

// read and written atomically
static bool faults_thpool_held = false;

// what poll () returns when it fails
#define FAULTS_POLL_FAILED				(-1)

// what clock_gettime () returns when it fails
#define FAULTS_CLOCK_FAILED				(-1)

// the seconds that CLOCK_REALTIME is moved, read and written atomically
static time_t faults_realtime_shift = 0;

typedef struct FaultsArm {

	// read and written atomically: armed is taken by the call that fails
	bool armed;
	unsigned int triggered;

	bool this_thread;
	pthread_t thread;
	size_t size;

	// the calls that match and are left to pass before the one that fails
	unsigned int passed;

} FaultsArm;

static FaultsArm faults_arms[FAULTS_FUNCTION_COUNT];

void faults_arm_after (
	const FaultsFunction function, const bool this_thread, const size_t size, const unsigned int passed
) {

	FaultsArm *arm = &faults_arms[function];

	arm->this_thread = this_thread;
	arm->thread = pthread_self ();
	arm->size = size;

	__atomic_store_n (&arm->passed, passed, __ATOMIC_RELEASE);
	__atomic_store_n (&arm->armed, true, __ATOMIC_RELEASE);

}

void faults_arm (
	const FaultsFunction function, const bool this_thread, const size_t size
) {

	faults_arm_after (function, this_thread, size, 0);

}

void faults_disarm (const FaultsFunction function) {

	__atomic_store_n (&faults_arms[function].armed, false, __ATOMIC_RELEASE);

}

unsigned int faults_triggered (const FaultsFunction function) {

	return __atomic_load_n (&faults_arms[function].triggered, __ATOMIC_ACQUIRE);

}

// the thread is inside of the pthread_create () of the system, that asks for memory of its own when it has no stack to
// use again: a test that names a size waits for the one of the library, and both can be the same
static __thread bool faults_thread_creates = false;

// a call matches its arm in its thread and its size
static bool faults_matches (const FaultsArm *arm, const size_t size) {

	const bool thread = !arm->this_thread || pthread_equal (arm->thread, pthread_self ());
	const bool sized = (arm->size == FAULTS_ANY_SIZE)
		|| ((arm->size == size) && !faults_thread_creates);

	return thread && sized;

}

// a call that matches its arm is left to pass while the arm still has calls to pass
static bool faults_passes (FaultsArm *arm) {

	unsigned int passed = __atomic_load_n (&arm->passed, __ATOMIC_ACQUIRE);

	bool passes = false;
	while (passed && !passes) {
		passes = __atomic_compare_exchange_n (
			&arm->passed, &passed, passed - 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		);
	}

	return passes;

}

// the call fails when its function is armed and it matches: the first one that takes the arm,
// after the calls that the arm leaves to pass
static bool faults_fails (const FaultsFunction function, const size_t size) {

	FaultsArm *arm = &faults_arms[function];

	bool armed = __atomic_load_n (&arm->armed, __ATOMIC_ACQUIRE);
	const bool fails = armed && faults_matches (arm, size) && !faults_passes (arm)
		&& __atomic_compare_exchange_n (&arm->armed, &armed, false, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);

	if (fails) (void) __atomic_add_fetch (&arm->triggered, 1, __ATOMIC_ACQ_REL);

	return fails;

}

unsigned int faults_sweep (FaultsSweepWork work, void *data) {

	unsigned int runs = 0;

	bool failed = true;
	while (failed) {
		const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

		faults_arm_after (FAULTS_FUNCTION_MALLOC, true, FAULTS_ANY_SIZE, runs);
		work (data);
		faults_disarm (FAULTS_FUNCTION_MALLOC);

		failed = faults_triggered (FAULTS_FUNCTION_MALLOC) != triggered;
		if (failed) runs += 1;
	}

	return runs;

}

void faults_hold_thpool (const bool hold) {

	__atomic_store_n (&faults_thpool_held, hold, __ATOMIC_RELEASE);

}

// the one of libcerver.so, the one after this program
static FaultsThpoolAdd faults_thpool_add_next (void) {

	static FaultsThpoolAdd next = NULL;

	FaultsThpoolAdd found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "thpool_add_work_with_reject");
		(void) memcpy (&found, &symbol, sizeof (FaultsThpoolAdd));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

FAULTS_LINKAGE int thpool_add_work_with_reject (
	Thpool *thpool, void (*work) (void *), void (*reject) (void *), void *args
) {

	static const struct timespec interval = { 0, FAULTS_THPOOL_NANOSECONDS };

	int result = FAULTS_THPOOL_REFUSED;

	if (faults_fails (FAULTS_FUNCTION_THPOOL, FAULTS_ANY_SIZE)) {
		while (__atomic_load_n (&faults_thpool_held, __ATOMIC_ACQUIRE)) (void) nanosleep (&interval, NULL);
	}

	else {
		FaultsThpoolAdd next = faults_thpool_add_next ();
		if (next) result = next (thpool, work, reject, args);
	}

	return result;

}

typedef struct FaultsWatch {

	// read and written atomically: free () reads the pointers in any thread
	bool watching;
	unsigned int allocated;
	void *pointers[FAULTS_WATCH_CAPACITY];

	pthread_t thread;
	size_t size;

	// the allocations of every thread are watched, not only the ones of the thread that started the watch
	bool any_thread;

} FaultsWatch;

static FaultsWatch faults_watch;

static void faults_watch_begin (const size_t size, const bool any_thread) {

	for (unsigned int i = 0; i < FAULTS_WATCH_CAPACITY; i++) {
		__atomic_store_n (&faults_watch.pointers[i], NULL, __ATOMIC_RELEASE);
	}

	__atomic_store_n (&faults_watch.allocated, 0, __ATOMIC_RELEASE);

	faults_watch.thread = pthread_self ();
	faults_watch.size = size;
	faults_watch.any_thread = any_thread;

	__atomic_store_n (&faults_watch.watching, true, __ATOMIC_RELEASE);

}

void faults_watch_start (const size_t size) {

	faults_watch_begin (size, false);

}

void faults_watch_start_any_thread (const size_t size) {

	faults_watch_begin (size, true);

}

void faults_watch_stop (void) {

	__atomic_store_n (&faults_watch.watching, false, __ATOMIC_RELEASE);

}

unsigned int faults_watch_allocated (void) {

	return __atomic_load_n (&faults_watch.allocated, __ATOMIC_ACQUIRE);

}

unsigned int faults_watch_alive (void) {

	unsigned int alive = 0;
	for (unsigned int i = 0; i < FAULTS_WATCH_CAPACITY; i++) {
		if (__atomic_load_n (&faults_watch.pointers[i], __ATOMIC_ACQUIRE)) alive += 1;
	}

	return alive;

}

void *faults_watch_alive_first (void) {

	void *first = NULL;
	for (unsigned int i = 0; (i < FAULTS_WATCH_CAPACITY) && !first; i++) {
		first = __atomic_load_n (&faults_watch.pointers[i], __ATOMIC_ACQUIRE);
	}

	return first;

}

// the watched size, or any size with FAULTS_ANY_SIZE
static bool faults_watch_sized (const size_t size) {

	return (faults_watch.size == FAULTS_ANY_SIZE)
		|| ((size == faults_watch.size) && !faults_thread_creates);

}

// the thread that started the watch, or any one when the watch takes them all
static bool faults_watch_threaded (void) {

	return faults_watch.any_thread || pthread_equal (faults_watch.thread, pthread_self ());

}

// an allocation of the watched size in the watched thread is kept
static void faults_watch_add (void *pointer, const size_t size) {

	const bool watched = pointer && __atomic_load_n (&faults_watch.watching, __ATOMIC_ACQUIRE)
		&& faults_watch_sized (size) && faults_watch_threaded ();

	if (!watched) return;

	const unsigned int index = __atomic_fetch_add (&faults_watch.allocated, 1, __ATOMIC_ACQ_REL);
	if (index < FAULTS_WATCH_CAPACITY) __atomic_store_n (&faults_watch.pointers[index], pointer, __ATOMIC_RELEASE);

}

// a watched pointer that is freed is forgotten
static void faults_watch_remove (const void *pointer) {

	if (!pointer) return;

	const unsigned int allocated = __atomic_load_n (&faults_watch.allocated, __ATOMIC_ACQUIRE);
	const unsigned int count = (allocated < FAULTS_WATCH_CAPACITY) ? allocated : FAULTS_WATCH_CAPACITY;

	for (unsigned int i = 0; i < count; i++) {
		void *expected = (void *) pointer;
		const bool found = (__atomic_load_n (&faults_watch.pointers[i], __ATOMIC_ACQUIRE) == pointer)
			&& __atomic_compare_exchange_n (
				&faults_watch.pointers[i], &expected, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
			);

		if (found) break;
	}

}

FAULTS_LINKAGE void *malloc (size_t size) FAULTS_NO_THROW {

	void *pointer = NULL;

	if (faults_fails (FAULTS_FUNCTION_MALLOC, size)) errno = ENOMEM;
	else pointer = __libc_malloc (size);

	faults_watch_add (pointer, size);

	return pointer;

}

FAULTS_LINKAGE void *calloc (size_t count, size_t size) FAULTS_NO_THROW {

	void *pointer = NULL;

	if (faults_fails (FAULTS_FUNCTION_CALLOC, count * size)) errno = ENOMEM;
	else pointer = __libc_calloc (count, size);

	faults_watch_add (pointer, count * size);

	return pointer;

}

FAULTS_LINKAGE void *realloc (void *pointer, size_t size) FAULTS_NO_THROW {

	void *resized = NULL;

	const bool failed = faults_fails (FAULTS_FUNCTION_REALLOC, size);
	if (failed) errno = ENOMEM;
	else resized = __libc_realloc (pointer, size);

	// the old pointer is released when the resize succeeded, or by a resize to 0 bytes in glibc
	if (!failed && (resized || !size)) faults_watch_remove (pointer);

	faults_watch_add (resized, size);

	return resized;

}

FAULTS_LINKAGE void free (void *pointer) FAULTS_NO_THROW {

	faults_watch_remove (pointer);

	__libc_free (pointer);

}

// the pthread_create () of the system, the one after this program
static FaultsThreadCreate faults_thread_create_next (void) {

	static FaultsThreadCreate next = NULL;

	FaultsThreadCreate found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		// a function pointer can not be converted from a void * in ISO C, its bytes are copied
		void *symbol = dlsym (RTLD_NEXT, "pthread_create");
		(void) memcpy (&found, &symbol, sizeof (FaultsThreadCreate));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

static void (*faults_thread_failed_work) (void *) = NULL;
static void *faults_thread_failed_arguments = NULL;

void faults_set_thread_failed (void (*work) (void *), void *arguments) {

	faults_thread_failed_work = work;
	faults_thread_failed_arguments = arguments;

}

static void (*faults_thread_created_work) (void *) = NULL;
static void *faults_thread_created_arguments = NULL;

void faults_set_thread_created (void (*work) (void *), void *arguments) {

	faults_thread_created_work = work;
	faults_thread_created_arguments = arguments;

}

FAULTS_LINKAGE int pthread_create (
	pthread_t *thread, const pthread_attr_t *attributes,
	void *(*work) (void *), void *arguments
) FAULTS_NO_THROW {

	int result = EAGAIN;

	if (!faults_fails (FAULTS_FUNCTION_THREAD, FAULTS_ANY_SIZE)) {
		FaultsThreadCreate next = faults_thread_create_next ();

		faults_thread_creates = true;
		result = next ? next (thread, attributes, work, arguments) : EAGAIN;
		faults_thread_creates = false;

		if (!result && faults_thread_created_work) faults_thread_created_work (faults_thread_created_arguments);
	}

	else if (faults_thread_failed_work) {
		void (*failed_work) (void *) = faults_thread_failed_work;
		faults_thread_failed_work = NULL;

		failed_work (faults_thread_failed_arguments);
	}

	return result;

}

// the poll () of the system, the one after this program
static FaultsPoll faults_poll_next (void) {

	static FaultsPoll next = NULL;

	FaultsPoll found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "poll");
		(void) memcpy (&found, &symbol, sizeof (FaultsPoll));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

static int faults_poll (struct pollfd *fds, const nfds_t count, const int timeout) {

	FaultsPoll next = faults_poll_next ();

	int result = FAULTS_POLL_FAILED;

	if (!next || faults_fails (FAULTS_FUNCTION_POLL, FAULTS_ANY_SIZE)) errno = ENOMEM;

	else result = next (fds, count, timeout);

	return result;

}

FAULTS_LINKAGE int poll (struct pollfd *fds, nfds_t count, int timeout) {

	return faults_poll (fds, count, timeout);

}

// the poll () that checks the size of its descriptors, the one that clang calls with _FORTIFY_SOURCE
FAULTS_LINKAGE int __poll_chk (struct pollfd *fds, nfds_t count, int timeout, size_t size);

FAULTS_LINKAGE int __poll_chk (struct pollfd *fds, nfds_t count, int timeout, size_t size) {

	(void) size;

	return faults_poll (fds, count, timeout);

}

static FaultsEpollControl faults_epoll_control_next (void) {

	static FaultsEpollControl next = NULL;

	FaultsEpollControl found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "epoll_ctl");

		(void) memcpy (&found, &symbol, sizeof (FaultsEpollControl));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

FAULTS_LINKAGE int epoll_ctl (int epoll_fd, int operation, int fd, struct epoll_event *event) FAULTS_NO_THROW {

	FaultsEpollControl next = faults_epoll_control_next ();

	const bool fails = !next
		|| ((operation != EPOLL_CTL_DEL) && faults_fails (FAULTS_FUNCTION_EPOLL_CONTROL, FAULTS_ANY_SIZE));

	int result = FAULTS_EPOLL_FAILED;

	if (fails) errno = ENOMEM;

	else result = next (epoll_fd, operation, fd, event);

	return result;

}

static FaultsPipe faults_pipe_next (void) {

	static FaultsPipe next = NULL;

	FaultsPipe found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "pipe2");

		(void) memcpy (&found, &symbol, sizeof (FaultsPipe));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

FAULTS_LINKAGE int pipe2 (int *fds, int flags) FAULTS_NO_THROW {

	FaultsPipe next = faults_pipe_next ();

	int result = FAULTS_PIPE_FAILED;

	if (!next || faults_fails (FAULTS_FUNCTION_PIPE, FAULTS_ANY_SIZE)) errno = EMFILE;

	else result = next (fds, flags);

	return result;

}

void faults_shift_realtime (const time_t seconds) {

	__atomic_store_n (&faults_realtime_shift, seconds, __ATOMIC_RELEASE);

}

typedef int (*FaultsShutdown) (int fd, int how);

// what shutdown () returns when it fails
#define FAULTS_SHUTDOWN_FAILED			(-1)

static __thread void (*faults_shutdown_work) (void *) = NULL;
static __thread void *faults_shutdown_arguments = NULL;

void faults_set_shutdown_done (void (*work) (void *), void *arguments) {

	faults_shutdown_work = work;
	faults_shutdown_arguments = arguments;

}

static void (*faults_listener_work) (void) = NULL;

void faults_set_listener_shutdown (void (*work) (void)) {

	__atomic_store_n (&faults_listener_work, work, __ATOMIC_SEQ_CST);

}

static bool faults_socket_listens (const int fd) {

	int listens = 0;
	socklen_t length = sizeof (listens);

	return !getsockopt (fd, SOL_SOCKET, SO_ACCEPTCONN, &listens, &length) && listens;

}

// the level of the options of the family of the socket
static int faults_socket_family (const int fd) {

	int family = 0;
	socklen_t length = sizeof (family);

	return (!getsockopt (fd, SOL_SOCKET, SO_DOMAIN, &family, &length) && (family == AF_INET6)) ? IPPROTO_IPV6 : IPPROTO_IP;

}

static void faults_listener_shutdown (const int fd) {

	if (__atomic_load_n (&faults_listener_work, __ATOMIC_SEQ_CST) && faults_socket_listens (fd)) {
		void (*work) (void) = __atomic_exchange_n (&faults_listener_work, NULL, __ATOMIC_SEQ_CST);
		if (work) work ();
	}

}

// the shutdown () of the system, the one after this program
static FaultsShutdown faults_shutdown_next (void) {

	static FaultsShutdown next = NULL;

	FaultsShutdown found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "shutdown");

		(void) memcpy (&found, &symbol, sizeof (FaultsShutdown));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

typedef int (*FaultsSetsockopt) (int fd, int level, int name, const void *value, socklen_t length);

// what setsockopt () returns when it fails
#define FAULTS_SETSOCKOPT_FAILED		(-1)

static void (*faults_filter_work) (void) = NULL;

void faults_set_listener_filter (void (*work) (void)) {

	__atomic_store_n (&faults_filter_work, work, __ATOMIC_SEQ_CST);

}

static void (*faults_hops_work) (void) = NULL;

void faults_set_listener_hops (void (*work) (void)) {

	__atomic_store_n (&faults_hops_work, work, __ATOMIC_SEQ_CST);

}

static bool faults_filter_refused = false;

void faults_set_filter_refused (const bool refused) {

	__atomic_store_n (&faults_filter_refused, refused, __ATOMIC_SEQ_CST);

}

// the setsockopt () of the system, the one after this program
static FaultsSetsockopt faults_setsockopt_next (void) {

	static FaultsSetsockopt next = NULL;

	FaultsSetsockopt found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "setsockopt");

		(void) memcpy (&found, &symbol, sizeof (FaultsSetsockopt));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

FAULTS_LINKAGE int setsockopt (
	int fd, int level, int name, const void *value, socklen_t length
) FAULTS_NO_THROW {

	FaultsSetsockopt next = faults_setsockopt_next ();

	if ((level == SOL_SOCKET) && (name == SO_ATTACH_FILTER)) {
		void (*work) (void) = __atomic_exchange_n (&faults_filter_work, NULL, __ATOMIC_SEQ_CST);
		if (work) work ();

		if (__atomic_load_n (&faults_filter_refused, __ATOMIC_SEQ_CST)) {
			errno = EPERM;
			return FAULTS_SETSOCKOPT_FAILED;
		}
	}

	const int result = next ? next (fd, level, name, value, length) : FAULTS_SETSOCKOPT_FAILED;

	const bool hops = (level == IPPROTO_IP) ? (name == IP_MINTTL) : (level == IPPROTO_IPV6) && (name == IPV6_MINHOPCOUNT);
	if (hops && (faults_socket_family (fd) == level) && faults_socket_listens (fd)) {
		void (*work) (void) = __atomic_exchange_n (&faults_hops_work, NULL, __ATOMIC_SEQ_CST);
		if (work) work ();
	}

	return result;

}

FAULTS_LINKAGE int shutdown (int fd, int how) FAULTS_NO_THROW {

	FaultsShutdown next = faults_shutdown_next ();

	faults_listener_shutdown (fd);

	const int result = next ? next (fd, how) : FAULTS_SHUTDOWN_FAILED;

	if (faults_shutdown_work) faults_shutdown_work (faults_shutdown_arguments);

	return result;

}

// the clock_gettime () of the system, the one after this program
static FaultsClockGettime faults_clock_gettime_next (void) {

	static FaultsClockGettime next = NULL;

	FaultsClockGettime found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "clock_gettime");
		(void) memcpy (&found, &symbol, sizeof (FaultsClockGettime));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

FAULTS_LINKAGE int clock_gettime (clockid_t clock, struct timespec *time) FAULTS_NO_THROW {

	FaultsClockGettime next = faults_clock_gettime_next ();

	const int result = next ? next (clock, time) : FAULTS_CLOCK_FAILED;
	if (!result && (clock == CLOCK_REALTIME)) {
		time->tv_sec += __atomic_load_n (&faults_realtime_shift, __ATOMIC_ACQUIRE);
	}

	return result;

}
