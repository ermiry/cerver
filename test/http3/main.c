#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <cerver/core/cerver.h>

#include "cerver/quic/provider.h"

#include "../test.h"
#include "../tls/tls.h"
#include "http3.h"

// a guard for a test that hangs
#define HTTP3_TEST_ALARM			(1 << 7)

int main (void) {

	test_output_init ();

	const char *port = getenv ("HTTP3_SERVE");
	if (port) {
		TestCertificates certificates;
		test_certificates_create (&certificates);

		cerver_init ();
		http3_test_serve (&certificates, port);
		cerver_end ();

		test_certificates_delete (&certificates);

		return 0;
	}

	(void) alarm (HTTP3_TEST_ALARM * test_time_scale ());

	cerver_init ();

	(void) printf ("Testing HTTP/3...\n");

	http3_tests_qpack ();
	http3_tests_frame ();
	http3_tests_connection ();
	http3_tests_response ();

	// an older OpenSSL has no QUIC: what needs it is not tested, and the images of the tests say that they have it
	if (!quic_provider_available ()) {
		(void) printf ("WITHOUT the tests of the connections: this OpenSSL has no QUIC\n");
		test_check (!getenv ("CERVER_TEST_QUIC"), "the image of the tests has to have QUIC");
	}

	if (quic_provider_available ()) {
		TestCertificates certificates;
		test_certificates_create (&certificates);
		http3_tests_served (&certificates);
		test_certificates_delete (&certificates);
	}

	cerver_end ();

	(void) printf ("\nDone with HTTP/3 tests!\n\n");

	return 0;

}
