#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>

#include "../test.h"
#include "tls.h"

// a guard for a test that hangs
#define TLS_TEST_ALARM				(1 << 9)

// the configuration of the provider of a system that allows everything: the old versions of TLS and every cipher.
// What cerver refuses in these tests it refuses by itself, not because the system of the tests does
#define TLS_TEST_SYSTEM_PATH		"/tmp/cerver-tls-system.cnf"
#define TLS_TEST_SYSTEM_VARIABLE	"OPENSSL_CONF"
#define TLS_TEST_SYSTEM				\
	"openssl_conf = openssl_init\n"						\
	"[openssl_init]\n"									\
	"ssl_conf = ssl_configuration\n"					\
	"[ssl_configuration]\n"								\
	"system_default = tls_system_default\n"				\
	"[tls_system_default]\n"							\
	"MinProtocol = TLSv1\n"								\
	"CipherString = ALL:@SECLEVEL=0\n"

// before anything of the provider is used: it reads its configuration once
static void tls_test_system (void) {

	FILE *file = fopen (TLS_TEST_SYSTEM_PATH, "w");
	test_check_ptr (file);
	test_check (fputs (TLS_TEST_SYSTEM, file) >= 0, NULL);
	(void) fclose (file);

	test_check_int_eq (setenv (TLS_TEST_SYSTEM_VARIABLE, TLS_TEST_SYSTEM_PATH, 1), 0, NULL);

}

int main (int argc, char **argv) {

	(void) argc;
	(void) argv;

	test_output_init ();

	tls_test_system ();

	(void) signal (SIGPIPE, SIG_IGN);
	(void) alarm (TLS_TEST_ALARM * test_time_scale ());

	cerver_init ();

	(void) printf ("Testing TLS...\n");

	TestCertificates certificates;
	test_certificates_create (&certificates);

	tls_tests_settings ();
	tls_tests_blocks ();
	tls_tests_contexts (&certificates);
	tls_tests_pair (&certificates);
	tls_tests_peers (&certificates);
	tls_tests_secure (&certificates);
	tls_tests_cervers (&certificates);
	tls_tests_served (&certificates);
	tls_tests_client (&certificates);
	tls_tests_blocking (&certificates);

	test_certificates_delete (&certificates);

	cerver_end ();

	(void) printf ("\nDone with TLS tests!\n\n");

	return 0;

}
