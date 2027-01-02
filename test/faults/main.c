#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

#include "cerver/quic/provider.h"

#include "../test.h"
#include "body.h"
#include "client.h"
#include "clients.h"
#include "clock.h"
#include "compression.h"
#include "core.h"
#include "crypto.h"
#include "events.h"
#include "gateway.h"
#include "http.h"
#include "http2.h"
#include "http3.h"
#include "json.h"
#include "jwt.h"
#include "multiplex.h"
#include "quic.h"
#include "requests.h"
#include "sweep.h"
#include "tls.h"
#include "websockets.h"

int main (void) {

	test_output_init ();

	// a peer that ends its connection does not end the process
	(void) signal (SIGPIPE, SIG_IGN);

	(void) printf ("Testing FAULTS...\n");

	faults_tests_multiplex ();

	faults_tests_core ();
	faults_tests_client ();
	faults_tests_crypto ();
	faults_tests_events ();

	faults_tests_body ();
	faults_tests_http ();
	faults_tests_clients ();
	faults_tests_gateway ();
	faults_tests_json ();
	faults_tests_jwt ();
	faults_tests_compression ();
	faults_tests_tls ();
	test_quic_check (quic_provider_available ());
	faults_tests_quic ();
	faults_tests_websockets ();
	faults_tests_http2 ();
	faults_tests_http3 ();

	faults_tests_clock ();

	faults_tests_sweep ();

	faults_tests_requests ();

	(void) printf ("\nDone with FAULTS tests!\n\n");

	return 0;

}
