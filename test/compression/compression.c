#include <stdio.h>
#include <stdlib.h>

#include "../test.h"
#include "compression.h"

int main (void) {

	test_output_init ();

	(void) printf ("Testing COMPRESSION...\n");

	compression_tests_inflate ();

	compression_tests_deflate ();

	compression_tests_gzip ();

	compression_tests_zstd ();

	(void) printf ("\nDone with COMPRESSION tests!\n\n");

	return 0;

}
