#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <cerver/core/cerver.h>

#include "cerver/quic/provider.h"

#include "../test.h"
#include "../tls/tls.h"
#include "http3.h"

// a guard for a test that hangs
#define HTTP3_TEST_ALARM			(1 << 8)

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

	test_quic_check (quic_provider_available ());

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
