#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

#include "../test.h"
#include "http2.h"

// the matrix of test/disconnect.sh runs alone, without the other tests
#define DISCONNECT_ONLY_VARIABLE			"DISCONNECT_ONLY"

// the pools whose requests are taken by other threads run alone to be repeated
#define EXTERNAL_ONLY_VARIABLE				"EXTERNAL_ONLY"

// the bodies that are taken by pieces run alone to be repeated, for each backend of the loops
#define BODY_ONLY_VARIABLE					"BODY_ONLY"

// what a gateway needs runs alone to be repeated, for each backend of the loops
#define GATEWAY_ONLY_VARIABLE				"GATEWAY_ONLY"

int main (int argc, char **argv) {

	(void) argc;
	(void) argv;

	test_output_init ();

	// a peer that leaves is a failed send, never a signal
	(void) signal (SIGPIPE, SIG_IGN);

	if (getenv (DISCONNECT_ONLY_VARIABLE)) {
		http2_tests_disconnect ();
		return 0;
	}

	if (getenv (EXTERNAL_ONLY_VARIABLE)) {
		http2_tests_external ();
		return 0;
	}

	if (getenv (BODY_ONLY_VARIABLE)) {
		http2_tests_body ();
		return 0;
	}

	if (getenv (GATEWAY_ONLY_VARIABLE)) {
		http2_tests_answers ();
		return 0;
	}

	(void) printf ("Testing HTTP/2...\n");

	http2_tests_huffman ();

	http2_tests_hpack ();

	http2_tests_frame ();

	http2_tests_stream ();

	http2_tests_headers ();

	http2_tests_settings ();

	http2_tests_abuse ();

	http2_tests_priority ();

	http2_tests_scheduler ();

	http2_tests_request ();

	http2_tests_output ();

	http2_tests_response ();

	http2_tests_connection ();

	http2_tests_loop ();

	http2_tests_server ();

	http2_tests_external ();

	http2_tests_body ();

	http2_tests_answers ();

	http2_tests_tunnel ();

	http2_tests_values ();

	(void) printf ("\nDone with HTTP/2 tests!\n\n");

	return 0;

}
