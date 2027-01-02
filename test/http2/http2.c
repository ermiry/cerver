#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../test.h"
#include "http2.h"

// the part that has all the tests but the ones of each model of the server: a new test that is not one of a model is here
#define HTTP2_PART_REST				"rest"

int main (int argc, char **argv) {

	(void) argc;
	(void) argv;

	test_output_init ();

	// a peer that leaves is a failed send, never a signal
	(void) signal (SIGPIPE, SIG_IGN);

	// the deferred responses run alone to be repeated, their threads race with their loops
	if (getenv ("DEFERRED_ONLY")) {
		http2_tests_deferred ();
		return 0;
	}

	if (getenv ("EVENTS_ONLY")) {
		http2_tests_events ();
		return 0;
	}

	if (getenv ("AFTER_ONLY")) {
		http2_tests_after ();
		return 0;
	}

	if (getenv ("LEAVE_ONLY")) {
		http2_tests_leave ();
		return 0;
	}

	if (getenv ("LOAD_ONLY")) {
		http2_tests_load ();
		return 0;
	}

	// the responses cache runs alone to be repeated
	if (getenv ("CACHE_ONLY")) {
		http2_tests_cache ();
		return 0;
	}

	// the relief of the pools whose streams wait for their clients runs alone to be repeated
	if (getenv ("PRESSURE_ONLY")) {
		http2_tests_pressure ();
		return 0;
	}

	// test/run.sh runs the suite in parts at the same time; without HTTP2_PART it runs whole
	const char *part = getenv ("HTTP2_PART");
	if (part && strcmp (part, HTTP2_PART_REST)) {
		const bool found = http2_tests_server_part (part);
		if (!found) (void) fprintf (stderr, "HTTP2_PART has no tests: %s\n", part);

		return found ? 0 : 1;
	}

	(void) printf ("Testing HTTP/2...\n");

	http2_tests_huffman ();

	http2_tests_hpack ();

	http2_tests_frame ();

	http2_tests_stream ();

	http2_tests_priority ();

	http2_tests_scheduler ();

	http2_tests_headers ();

	http2_tests_request ();

	http2_tests_queue ();

	http2_tests_server (part);

	http2_tests_log ();

	http2_tests_auth ();

	http2_tests_values ();

	http2_tests_deferred ();

	http2_tests_events ();

	http2_tests_after ();

	http2_tests_leave ();

	http2_tests_load ();

	http2_tests_cache ();

	(void) printf ("\nDone with HTTP/2 tests!\n\n");

	return 0;

}
