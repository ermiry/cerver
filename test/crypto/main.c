#include <stdio.h>
#include <stdlib.h>

#include "../test.h"
#include "crypto.h"

int main (void) {

	test_output_init ();

	(void) printf ("Testing CRYPTO...\n");

	crypto_tests_random ();

	crypto_tests_hash ();

	crypto_tests_siphash ();

	crypto_tests_memory ();

	crypto_tests_keys ();

	crypto_tests_jwk ();

	crypto_tests_signatures ();

	(void) printf ("\nDone with CRYPTO tests!\n\n");

	return 0;

}
