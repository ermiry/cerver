#include <stdio.h>
#include <stdlib.h>

#include "../http.h"

#include "gateway.h"

// they run alone to be repeated, at the same time as the other ones
#define TRANSFERS_ONLY_VARIABLE				"TRANSFERS_ONLY"
#define SKIP_TRANSFERS_VARIABLE				"SKIP_TRANSFERS"

void http_tests_gateway (void) {

	(void) printf ("Testing HTTP gateways...\n");

	if (getenv (TRANSFERS_ONLY_VARIABLE)) {
		http_tests_gateway_transfers ();
		return;
	}

	http_tests_gateway_path ();

	http_tests_gateway_headers ();

	http_tests_gateway_corpus ();

	http_tests_gateway_servers ();

	http_tests_gateway_answers ();

	http_tests_gateway_exchange ();

	if (!getenv (SKIP_TRANSFERS_VARIABLE)) http_tests_gateway_transfers ();

	(void) printf ("Done!\n");

}
