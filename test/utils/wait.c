#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

// the waits of this file that never end take a second, with the scale of the run
#define TEST_WAIT_LIMIT_SECONDS			1

#include "../fork.h"
#include "../test.h"
#include "utils.h"

#define WAIT_OUTPUT_SIZE				512

// the seconds, with the scale of the run, that a child has to end after its wait
#define WAIT_CHILD_SECONDS				16

// the milliseconds that a thread takes to meet its condition
#define WAIT_LATE_MILLISECONDS			50

typedef void (*WaitChild) (void);

// with __atomic
static bool wait_met = false;

// with the mutex
static pthread_mutex_t wait_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool wait_met_locked = false;

// each wait is in the line after its number
static const int wait_until_line = __LINE__ + 1;
static void wait_until_child (void) { test_wait_until (__atomic_load_n (&wait_met, __ATOMIC_SEQ_CST)); }

static void wait_check_child (void) {

	const double limit = test_wait_limit ();
	while (!__atomic_load_n (&wait_met, __ATOMIC_SEQ_CST)) {
		test_wait_check (limit, "something that never comes");
		test_wait_pause ();
	}

}

static void *wait_until_thread (void *data) {

	(void) data;

	wait_until_child ();

	return NULL;

}

// the thread that waits ends the process while another one has the lock of an output
static void wait_locked (FILE *output) {

	flockfile (output);

	pthread_t thread;
	(void) pthread_create (&thread, NULL, wait_until_thread, NULL);
	(void) pthread_join (thread, NULL);

}

static void wait_locked_stdout_child (void) { wait_locked (stdout); }

static void wait_locked_stderr_child (void) { wait_locked (stderr); }

// the message has no place in its pipe, that nobody reads until the process ends
static void wait_full_child (void) {

	const int flags = fcntl (STDERR_FILENO, F_GETFL);
	(void) fcntl (STDERR_FILENO, F_SETFL, flags | O_NONBLOCK);
	while (write (STDERR_FILENO, ".", 1) > 0);
	(void) fcntl (STDERR_FILENO, F_SETFL, flags);

	wait_until_child ();

}

// runs the wait in a child: it has to end by itself, after its limit, with the message of the condition
static void wait_expires (const WaitChild child, const char *expected) {

	int output[2] = { -1, -1 };
	test_check_int_eq (pipe (output), 0, NULL);

	const double start = test_wait_now ();
	const pid_t pid = test_fork ();
	if (!pid) {
		(void) dup2 (output[1], STDERR_FILENO);
		child ();
		_exit (EXIT_SUCCESS);
	}

	(void) close (output[1]);

	// a child that does not end is what this looks for
	const double limit = start + (double) (WAIT_CHILD_SECONDS * test_time_scale ());
	int status = 0;
	pid_t ended = 0;
	while (!(ended = waitpid (pid, &status, WNOHANG))) {
		test_wait_check (limit, "the end of a child whose wait expired");
		test_wait_pause ();
	}

	test_check_int_eq (ended, pid, NULL);
	test_check (WIFSIGNALED (status) && (WTERMSIG (status) == SIGKILL), "a wait without its condition did not fail");
	test_check (
		(test_wait_now () - start) >= (double) (TEST_WAIT_LIMIT_SECONDS * test_time_scale ()), "a wait ended before its limit"
	);

	char message[WAIT_OUTPUT_SIZE] = { 0 };
	const ssize_t received = read (output[0], message, WAIT_OUTPUT_SIZE - 1);
	test_check (received > 0, "a wait that expired did not say its condition");
	if (!strstr (message, expected)) fail (message);

	(void) close (output[0]);

}

static void wait_test_until_expires (void) {

	char expected[WAIT_OUTPUT_SIZE] = { 0 };
	(void) snprintf (
		expected, WAIT_OUTPUT_SIZE, "%s:%d -> Waited too long for: __atomic_load_n (&wait_met, ", __FILE__, wait_until_line
	);

	wait_expires (wait_until_child, expected);
	wait_expires (wait_locked_stdout_child, expected);
	wait_expires (wait_locked_stderr_child, expected);
	wait_expires (wait_full_child, ".");

}

static void wait_test_check_expires (void) {

	wait_expires (wait_check_child, "Waited too long for: something that never comes\n");

}

static void *wait_late_thread (void *data) {

	(void) data;

	(void) usleep (WAIT_LATE_MILLISECONDS * 1000);

	(void) pthread_mutex_lock (&wait_mutex);
	wait_met_locked = true;
	(void) pthread_mutex_unlock (&wait_mutex);

	__atomic_store_n (&wait_met, true, __ATOMIC_SEQ_CST);

	return NULL;

}

// a condition that comes ends its wait, also one that needs the mutex of the thread that waits
static void wait_test_met (void) {

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, wait_late_thread, NULL), 0, NULL);

	(void) pthread_mutex_lock (&wait_mutex);
	test_wait_until_with (wait_met_locked, test_wait_pause_unlocked (&wait_mutex));
	(void) pthread_mutex_unlock (&wait_mutex);

	test_wait_until (__atomic_load_n (&wait_met, __ATOMIC_SEQ_CST));

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

}

void utils_tests_wait (void) {

	(void) printf ("Testing UTILS wait...\n");

	// before the one that meets the condition
	test_run (wait_test_until_expires);
	test_run (wait_test_check_expires);
	test_run (wait_test_met);

	(void) printf ("Done!\n");

}
