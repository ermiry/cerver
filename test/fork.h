#ifndef _CERVER_TESTS_FORK_H_
#define _CERVER_TESTS_FORK_H_

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <sys/prctl.h>
#include <sys/types.h>

#include "test.h"

// a check that fails ends the test before it stops its child: the child ends with it, or it would keep its port and
// the output open. It is of the thread that called this, so that thread has to be there until the child ends
// returns the pid of the child, 0 in the child
static inline pid_t test_fork (void) {

	const pid_t parent = getpid ();

	(void) fflush (stdout);

	const pid_t pid = fork ();
	test_check (pid >= 0, "fork () failed");

	if (!pid) {
		(void) prctl (PR_SET_PDEATHSIG, SIGKILL);

		// the parent could have ended before that
		if (getppid () != parent) _exit (EXIT_FAILURE);
	}

	return pid;

}

#endif
