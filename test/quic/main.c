#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <cerver/core/cerver.h>

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include "../test.h"
#include "quic.h"

// a guard for a test that hangs
#define QUIC_TEST_ALARM				(1 << 8)

int main (void) {

	test_output_init ();

	(void) signal (SIGPIPE, SIG_IGN);
	(void) alarm (QUIC_TEST_ALARM * test_time_scale ());

	cerver_init ();

	const char *serve = getenv ("QUIC_SERVE");
	if (serve) {
		TestCertificates own;
		test_certificates_create (&own);
		(void) alarm (0);
		quic_test_serve (&own, serve);
		test_certificates_delete (&own);
		cerver_end ();
		return 0;
	}

	(void) printf ("Testing QUIC...\n");

	quic_tests_varint ();
	quic_tests_packet ();
	quic_tests_protection ();
	quic_tests_frames ();
	quic_tests_parameters ();
	quic_tests_crypto ();
	quic_tests_buffer ();
	quic_tests_stream ();
	quic_tests_recovery ();
	quic_tests_ids ();
	quic_tests_path ();
	quic_tests_token ();

	// an older OpenSSL has no QUIC: what needs it is not tested, and the images of the tests say that they have it
	if (!quic_provider_available ()) {
		(void) printf ("WITHOUT the tests of the connections: this OpenSSL has no QUIC\n");
		test_check (!getenv ("CERVER_TEST_QUIC"), "the image of the tests has to have QUIC");
	}

	TestCertificates certificates;
	test_certificates_create (&certificates);

	quic_tests_handshake (&certificates);
	quic_tests_moves (&certificates);
	quic_tests_network (&certificates);
	quic_tests_endpoint (&certificates);
	quic_tests_server (&certificates);
	if (quic_provider_available ()) quic_tests_peers (&certificates);

	test_certificates_delete (&certificates);

	cerver_end ();

	(void) printf ("\nDone with QUIC tests!\n\n");

	return 0;

}
