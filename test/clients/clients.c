#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

#include "../test.h"
#include "clients.h"

int main (int argc, char **argv) {

	(void) argc;
	(void) argv;

	test_output_init ();

	// a peer that leaves is a failed send, never a signal
	(void) signal (SIGPIPE, SIG_IGN);

	(void) printf ("Testing HTTP clients...\n");

	clients_tests_url ();

	clients_tests_reader ();

	clients_tests_client ();

	(void) printf ("\nDone with HTTP clients tests!\n\n");

	return 0;

}
