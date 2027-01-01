#include <stdio.h>
#include <stdlib.h>

#include "../test.h"
#include "events.h"

int main (void) {

	int result = 0;

	test_output_init ();

	if (events_tools_run (&result)) return result;

	(void) printf ("Testing EVENTS...\n");

	events_tests_ring ();

	events_tests_backend ();

	events_tests_datagram ();

	events_tests_dispatch ();

	events_tests_group ();

	events_tests_mailbox ();

	events_tests_precise ();

	events_tests_settings ();

	events_tests_source ();

	events_tests_turns ();

	events_tests_wheel ();

	(void) printf ("\nDone with EVENTS tests!\n\n");

	return 0;

}
