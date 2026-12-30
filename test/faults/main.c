#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

#include "../test.h"
#include "client.h"
#include "clock.h"
#include "core.h"
#include "events.h"
#include "http.h"
#include "http2.h"
#include "requests.h"
#include "stop.h"
#include "sweep.h"
#include "tls.h"
#include "websockets.h"

int main (void) {

	test_output_init ();

	// a peer that ends its connection does not end the process
	(void) signal (SIGPIPE, SIG_IGN);

	(void) printf ("Testing FAULTS...\n");

	faults_tests_core ();
	faults_tests_client ();
	faults_tests_http ();
	faults_tests_events ();
	faults_tests_http2 ();
	faults_tests_tls ();
	faults_tests_websockets ();

	faults_tests_clock ();

	faults_tests_sweep ();

	faults_tests_requests ();

	faults_tests_stop ();

	(void) printf ("\nDone with FAULTS tests!\n\n");

	return 0;

}
