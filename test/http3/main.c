#include <stdio.h>
#include <unistd.h>

#include <cerver/core/cerver.h>

#include "../test.h"
#include "http3.h"

// a guard for a test that hangs
#define HTTP3_TEST_ALARM			(1 << 7)

int main (void) {

	test_output_init ();

	(void) alarm (HTTP3_TEST_ALARM * test_time_scale ());

	cerver_init ();

	(void) printf ("Testing HTTP/3...\n");

	http3_tests_qpack ();
	http3_tests_frame ();
	http3_tests_connection ();
	http3_tests_response ();

	cerver_end ();

	(void) printf ("\nDone with HTTP/3 tests!\n\n");

	return 0;

}
