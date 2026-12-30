#include <stdio.h>

#include "../http.h"

#include "gateway.h"

void http_tests_gateway (void) {

	(void) printf ("Testing HTTP gateways...\n");

	http_tests_gateway_path ();

	http_tests_gateway_headers ();

	http_tests_gateway_corpus ();

	http_tests_gateway_servers ();

	http_tests_gateway_answers ();

	http_tests_gateway_exchange ();

	(void) printf ("Done!\n");

}
