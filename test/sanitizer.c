#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

#ifdef __cplusplus
extern "C" {
#endif

// UBSan has it, it is NULL in a build without the sanitizer
extern void __ubsan_handle_add_overflow (void *data, void *first, void *second) __attribute__ ((weak));

#ifdef __cplusplus
}
#endif

// the child has an error of UBSan, and it only gets to its end when the sanitizer goes on after it
static void sanitizer_test_child (void) {

	// the error is expected, it is not printed in the output of the tests
	(void) close (STDERR_FILENO);

	volatile int number = INT_MAX;
	number = number + 1;

	_exit (EXIT_SUCCESS);

}

// an error of UBSan fails its test: test/run.sh sets the options for it
int main (void) {

	test_output_init ();

	(void) printf ("Testing SANITIZER...\n");

	const bool available = &__ubsan_handle_add_overflow != NULL;

	if (available) {
		(void) fflush (stdout);
		const pid_t pid = fork ();
		test_check (pid >= 0, "fork () failed");

		if (!pid) sanitizer_test_child ();

		int status = 0;
		test_check_int_eq (waitpid (pid, &status, 0), pid, NULL);
		test_check (
			!WIFEXITED (status) || (WEXITSTATUS (status) != EXIT_SUCCESS),
			"an error of UBSan did not end its process, UBSAN_OPTIONS needs halt_on_error=1"
		);
	}

	else {
		(void) printf ("\tskipped: a build without UBSan\n");
	}

	(void) printf ("\nDone with SANITIZER tests!\n\n");

	return 0;

}
