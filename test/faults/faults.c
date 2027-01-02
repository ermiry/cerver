#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include "faults.h"

// the arguments that a system call has at most
#define FAULTS_SYSCALL_ARGUMENTS		6

// what a system call that fails returns
#define FAULTS_SYSCALL_FAILED			(-1L)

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

typedef long (*FaultsSyscall) (long number, ...);

typedef int (*FaultsSocketName) (int fd, __SOCKADDR_ARG address, socklen_t *length);

// what a getsockname () that fails returns
#define FAULTS_SOCKET_NAME_FAILED		(-1)

// the errno of the system call that is armed to fail
static int faults_syscall_error = 0;

typedef int (*FaultsClockGettime) (clockid_t clock, struct timespec *time);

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
	// the calls that fail after them
	unsigned int times;

} FaultsArm;

static FaultsArm faults_arms[FAULTS_FUNCTION_COUNT];

static __thread bool faults_spared = false;

static long faults_balance = 0;

void faults_spare_thread (const bool spared) { faults_spared = spared; }

long faults_alive (void) { return __atomic_load_n (&faults_balance, __ATOMIC_ACQUIRE); }

static void faults_count (const void *pointer, const long change) {

	if (pointer) (void) __atomic_add_fetch (&faults_balance, change, __ATOMIC_RELAXED);

}

void faults_arm_times (
	const FaultsFunction function, const bool this_thread, const size_t size, const unsigned int passed,
	const unsigned int times
) {

	FaultsArm *arm = &faults_arms[function];

	arm->this_thread = this_thread;
	arm->thread = pthread_self ();
	arm->size = size;

	__atomic_store_n (&arm->passed, passed, __ATOMIC_RELEASE);
	__atomic_store_n (&arm->times, times, __ATOMIC_RELEASE);
	__atomic_store_n (&arm->armed, true, __ATOMIC_RELEASE);

}

void faults_arm_after (
	const FaultsFunction function, const bool this_thread, const size_t size, const unsigned int passed
) {

	faults_arm_times (function, this_thread, size, passed, 1);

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

// a call matches its arm in its thread and its size
static bool faults_matches (const FaultsArm *arm, const size_t size) {

	const bool thread = !arm->this_thread || pthread_equal (arm->thread, pthread_self ());
	const bool sized = (arm->size == FAULTS_ANY_SIZE) || (arm->size == size);

	return thread && sized && !faults_spared;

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

// takes one of the failures of an arm: the last one disarms it
static bool faults_takes (FaultsArm *arm) {

	unsigned int times = __atomic_load_n (&arm->times, __ATOMIC_ACQUIRE);

	bool taken = false;
	while (times && !taken) {
		taken = __atomic_compare_exchange_n (
			&arm->times, &times, times - 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		);
	}

	if (taken && (times == 1)) __atomic_store_n (&arm->armed, false, __ATOMIC_RELEASE);

	return taken;

}

// the call fails when its function is armed and it matches: the first ones that take the arm,
// after the calls that the arm leaves to pass
static bool faults_fails (const FaultsFunction function, const size_t size) {

	FaultsArm *arm = &faults_arms[function];

	const bool armed = __atomic_load_n (&arm->armed, __ATOMIC_ACQUIRE);
	const bool fails = armed && faults_matches (arm, size) && !faults_passes (arm) && faults_takes (arm);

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

typedef struct FaultsWatch {

	// read and written atomically: free () reads the pointers in any thread
	bool watching;
	unsigned int allocated;
	void *pointers[FAULTS_WATCH_CAPACITY];

	pthread_t thread;
	size_t size;

} FaultsWatch;

static FaultsWatch faults_watch;

void faults_watch_start (const size_t size) {

	for (unsigned int i = 0; i < FAULTS_WATCH_CAPACITY; i++) {
		__atomic_store_n (&faults_watch.pointers[i], NULL, __ATOMIC_RELEASE);
	}

	__atomic_store_n (&faults_watch.allocated, 0, __ATOMIC_RELEASE);

	faults_watch.thread = pthread_self ();
	faults_watch.size = size;

	__atomic_store_n (&faults_watch.watching, true, __ATOMIC_RELEASE);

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

	return (faults_watch.size == FAULTS_ANY_SIZE) || (size == faults_watch.size);

}

// an allocation of the watched size in the watched thread is kept
static void faults_watch_add (void *pointer, const size_t size) {

	const bool watched = pointer && __atomic_load_n (&faults_watch.watching, __ATOMIC_ACQUIRE)
		&& faults_watch_sized (size) && pthread_equal (faults_watch.thread, pthread_self ());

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
	faults_count (pointer, 1);

	return pointer;

}

FAULTS_LINKAGE void *calloc (size_t count, size_t size) FAULTS_NO_THROW {

	void *pointer = NULL;

	if (faults_fails (FAULTS_FUNCTION_CALLOC, count * size)) errno = ENOMEM;
	else pointer = __libc_calloc (count, size);

	faults_watch_add (pointer, count * size);
	faults_count (pointer, 1);

	return pointer;

}

FAULTS_LINKAGE void *realloc (void *pointer, size_t size) FAULTS_NO_THROW {

	void *resized = NULL;

	const bool failed = faults_fails (FAULTS_FUNCTION_REALLOC, size);
	if (failed) errno = ENOMEM;
	else resized = __libc_realloc (pointer, size);

	// the old pointer is released when the resize succeeded, or by a resize to 0 bytes in glibc
	if (!failed && (resized || !size)) {
		faults_watch_remove (pointer);
		faults_count (pointer, -1);
	}

	faults_watch_add (resized, size);
	faults_count (resized, 1);

	return resized;

}

FAULTS_LINKAGE void free (void *pointer) FAULTS_NO_THROW {

	faults_watch_remove (pointer);
	faults_count (pointer, -1);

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

FAULTS_LINKAGE int pthread_create (
	pthread_t *thread, const pthread_attr_t *attributes,
	void *(*work) (void *), void *arguments
) FAULTS_NO_THROW {

	int result = EAGAIN;

	if (!faults_fails (FAULTS_FUNCTION_THREAD, FAULTS_ANY_SIZE)) {
		FaultsThreadCreate next = faults_thread_create_next ();
		result = next ? next (thread, attributes, work, arguments) : EAGAIN;
	}

	else if (faults_thread_failed_work) {
		void (*failed_work) (void *) = faults_thread_failed_work;
		faults_thread_failed_work = NULL;

		failed_work (faults_thread_failed_arguments);
	}

	return result;

}

// the number of the system call is what its arm matches, like the size of an allocation
void faults_arm_syscall (const long number, const int error, const unsigned int passed) {

	__atomic_store_n (&faults_syscall_error, error, __ATOMIC_RELEASE);

	faults_arm_after (FAULTS_FUNCTION_SYSCALL, false, (size_t) number, passed);

}

// the syscall () of the system, the one after this program
static FaultsSyscall faults_syscall_next (void) {

	static FaultsSyscall next = NULL;

	FaultsSyscall found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "syscall");
		(void) memcpy (&found, &symbol, sizeof (FaultsSyscall));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

// a system call takes up to six arguments of the size of a register: the ones that its caller did not pass
// are not read by the kernel
FAULTS_LINKAGE long syscall (long number, ...) FAULTS_NO_THROW {

	long result = FAULTS_SYSCALL_FAILED;

	long arguments[FAULTS_SYSCALL_ARGUMENTS];

	va_list list;
	va_start (list, number);
	for (unsigned int i = 0; i < FAULTS_SYSCALL_ARGUMENTS; i++) {
		arguments[i] = va_arg (list, long);
	}
	va_end (list);

	if (faults_fails (FAULTS_FUNCTION_SYSCALL, (size_t) number)) {
		errno = __atomic_load_n (&faults_syscall_error, __ATOMIC_ACQUIRE);
	}

	else {
		FaultsSyscall next = faults_syscall_next ();

		if (next) {
			result = next (
				number, arguments[0], arguments[1], arguments[2], arguments[3], arguments[4], arguments[5]
			);
		}

		else {
			errno = ENOSYS;
		}
	}

	return result;

}

void faults_shift_realtime (const time_t seconds) {

	__atomic_store_n (&faults_realtime_shift, seconds, __ATOMIC_RELEASE);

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

// the getsockname () of the system, the one after this program
static FaultsSocketName faults_socket_name_next (void) {

	static FaultsSocketName next = NULL;

	FaultsSocketName found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "getsockname");
		(void) memcpy (&found, &symbol, sizeof (FaultsSocketName));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

FAULTS_LINKAGE int getsockname (int fd, __SOCKADDR_ARG address, socklen_t *length) FAULTS_NO_THROW {

	int result = FAULTS_SOCKET_NAME_FAILED;

	if (faults_fails (FAULTS_FUNCTION_SOCKET_NAME, FAULTS_ANY_SIZE)) {
		errno = ENOBUFS;
	}

	else {
		FaultsSocketName next = faults_socket_name_next ();
		if (next) result = next (fd, address, length);
	}

	return result;

}

FAULTS_LINKAGE int clock_gettime (clockid_t clock, struct timespec *time) FAULTS_NO_THROW {

	FaultsClockGettime next = faults_clock_gettime_next ();

	const int result = next ? next (clock, time) : FAULTS_CLOCK_FAILED;
	if (!result && (clock == CLOCK_REALTIME)) {
		time->tv_sec += __atomic_load_n (&faults_realtime_shift, __ATOMIC_ACQUIRE);
	}

	return result;

}

typedef ssize_t (*FaultsSend) (int fd, const void *data, size_t length, int flags);

// what a send () that fails returns
#define FAULTS_SEND_FAILED				(-1)

// the steps of a send that is cut: nothing, the next send is cut, the one after it fails, both happened
#define FAULTS_SEND_IDLE				0
#define FAULTS_SEND_ARMED				1
#define FAULTS_SEND_CUT					2
#define FAULTS_SEND_DONE				3

// read and written atomically
static int faults_send_step = FAULTS_SEND_IDLE;

static size_t faults_send_left = 0;
static int faults_send_error = 0;
static pthread_t faults_send_thread;

// the bytes that what is sent has before its end
static const unsigned char *faults_send_last = NULL;
static size_t faults_send_last_size = 0;
static size_t faults_send_last_offset = 0;

void faults_arm_send (
	const unsigned char *last, const size_t size, const size_t offset, const size_t left, const int error
) {

	faults_send_last = last;
	faults_send_last_size = size;
	faults_send_last_offset = offset;

	faults_send_left = left;
	faults_send_error = error;
	faults_send_thread = pthread_self ();

	__atomic_store_n (&faults_send_step, FAULTS_SEND_ARMED, __ATOMIC_RELEASE);

}

void faults_disarm_send (void) {

	__atomic_store_n (&faults_send_step, FAULTS_SEND_IDLE, __ATOMIC_RELEASE);

}

bool faults_send_failed (void) {

	return __atomic_load_n (&faults_send_step, __ATOMIC_ACQUIRE) == FAULTS_SEND_DONE;

}

// the send () of the system, the one after this program
static FaultsSend faults_send_next (void) {

	static FaultsSend next = NULL;

	FaultsSend found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "send");
		(void) memcpy (&found, &symbol, sizeof (FaultsSend));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

// what is sent has the bytes of the arm at their place before its end, and all that is left
static bool faults_send_matches (const void *data, const size_t length) {

	return (length >= faults_send_left) && (length >= faults_send_last_offset)
		&& (faults_send_last_size <= faults_send_last_offset)
		&& !memcmp (
			((const unsigned char *) data) + (length - faults_send_last_offset), faults_send_last, faults_send_last_size
		);

}

FAULTS_LINKAGE ssize_t send (int fd, const void *data, size_t length, int flags) {

	ssize_t result = FAULTS_SEND_FAILED;

	FaultsSend next = faults_send_next ();

	const int step = __atomic_load_n (&faults_send_step, __ATOMIC_ACQUIRE);
	const bool other = (step != FAULTS_SEND_IDLE) && !pthread_equal (faults_send_thread, pthread_self ());

	// the socket takes all but the last bytes
	if (other && (step == FAULTS_SEND_ARMED) && faults_send_matches (data, length) && (length > faults_send_left)) {
		__atomic_store_n (&faults_send_step, FAULTS_SEND_CUT, __ATOMIC_RELEASE);

		if (next) result = next (fd, data, length - faults_send_left, flags);
	}

	// the client is gone before the bytes that were left, also when they are all that is sent
	else if (
		other && ((step == FAULTS_SEND_CUT) || ((step == FAULTS_SEND_ARMED) && faults_send_matches (data, length)))
	) {
		__atomic_store_n (&faults_send_step, FAULTS_SEND_DONE, __ATOMIC_RELEASE);

		errno = faults_send_error;
	}

	else if (next) {
		result = next (fd, data, length, flags);
	}

	return result;

}

typedef ssize_t (*FaultsWrite) (int fd, const void *data, size_t length);

// what a write () that fails returns
#define FAULTS_WRITE_FAILED				(-1)

// the write () of this thread that waits after it was done, without a wait when the milliseconds are 0
static __thread size_t faults_write_size = 0;
static __thread int faults_write_pause = 0;

void faults_pause_write (const size_t size, const int milliseconds) {

	faults_write_size = size;
	faults_write_pause = milliseconds;

}

// the write () of the system, the one after this program
static FaultsWrite faults_write_next (void) {

	static FaultsWrite next = NULL;

	FaultsWrite found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "write");
		(void) memcpy (&found, &symbol, sizeof (FaultsWrite));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

FAULTS_LINKAGE ssize_t write (int fd, const void *data, size_t length) {

	const int pause = (length == faults_write_size) ? faults_write_pause : 0;
	if (pause) faults_write_pause = 0;

	FaultsWrite next = faults_write_next ();
	const ssize_t result = next ? next (fd, data, length) : FAULTS_WRITE_FAILED;

	if (pause) {
		const int error = errno;
		(void) poll (NULL, 0, pause);
		errno = error;
	}

	return result;

}
