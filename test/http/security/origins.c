#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>

#include <cerver/http/core/http.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/responses/response.h>

#include "../../test.h"
#include "../http.h"

static const char *domain_1 = { "https://ermiry.com" };
static const char *domain_2 = { "https://cerver.ermiry.com" };
static const char *domain_3 = { "https://pocket.ermiry.com" };

static const char *oki_doki_json = { "{\"oki\": \"doki\"}" };

static u8 test_create_response (
	HttpCerver *http_cerver, const char *domain
) {

	(void) http_cerver;

	u8 retval = 1;

	HttpResponse *response = http_response_create (
		HTTP_STATUS_OK, oki_doki_json, strlen (oki_doki_json)
	);

	if (response) {
		(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_JSON);
		(void) http_response_add_content_length_header (response, strlen (oki_doki_json));

		// the deprecated whitelist of the first HTTP cerver that is alive keeps its tests while it exists
		#pragma GCC diagnostic push
		#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
		retval = http_response_add_whitelist_cors_header (response, domain);
		#pragma GCC diagnostic pop

		(void) http_response_compile (response);
		
		http_response_delete (response);
	}

	return retval;

}

void http_tests_origins_whitelist (void) {

	(void) printf ("Testing HTTP origins integration...\n");

	srand ((unsigned int) time (NULL));

	Cerver *test_cerver = cerver_create (
		CERVER_TYPE_WEB,
		"test-cerver",
		8080,
		PROTOCOL_TCP,
		false,
		2
	);

	test_check_ptr (test_cerver);

	/*** web cerver configuration ***/
	test_check_ptr (test_cerver->cerver_data);
	HttpCerver *http_cerver = (HttpCerver *) test_cerver->cerver_data;

	test_check_unsigned_eq (http_cerver_add_origin_to_whitelist (http_cerver, domain_1), 0, NULL);
	test_check_unsigned_eq (http_cerver_add_origin_to_whitelist (http_cerver, domain_2), 0, NULL);

	http_cerver_print_origins_whitelist (http_cerver);

	http_cerver_init (http_cerver);

	/*** test ***/
	test_check_unsigned_eq (test_create_response (http_cerver, domain_1), 0, NULL);
	test_check_unsigned_eq (test_create_response (http_cerver, domain_2), 0, NULL);
	test_check_unsigned_eq (test_create_response (http_cerver, domain_3), 1, NULL);

	cerver_teardown (test_cerver);

	(void) printf ("Done!\n");

}

#define ORIGINS_TEST_READS			(1 << 12)

// reads the whitelist of the responses while the first HTTP cerver ends
static void *test_origins_reader (void *data) {

	(void) data;

	for (unsigned int idx = 0; idx < ORIGINS_TEST_READS; idx++) {
		(void) test_create_response (NULL, domain_1);
	}

	return NULL;

}

static Cerver *test_origins_cerver (const char *name, const char *domain) {

	Cerver *cerver = cerver_create (CERVER_TYPE_WEB, name, 8080, PROTOCOL_TCP, false, 2);
	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_add_origin_to_whitelist (http_cerver, domain), 0, NULL);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	return cerver;

}

// the whitelist of the responses is the one of the first HTTP cerver that is alive: a thread that reads it while
// that cerver ends must never read it released, the producer follows the second one (§48 #2, under TSan)
void http_tests_origins_two_cervers (void) {

	(void) printf ("Testing HTTP origins of two cervers...\n");

	Cerver *first = test_origins_cerver ("test-origins-first", domain_1);
	Cerver *second = test_origins_cerver ("test-origins-second", domain_1);

	pthread_t reader = 0;
	test_check_int_eq (pthread_create (&reader, NULL, test_origins_reader, NULL), 0, NULL);

	cerver_teardown (first);

	test_check_int_eq (pthread_join (reader, NULL), 0, NULL);

	test_check_unsigned_eq (test_create_response (NULL, domain_1), 0, "the producer did not follow the second cerver");

	cerver_teardown (second);

	(void) printf ("Done!\n");

}

// a response with the CORS header of the whitelist of that cerver
static u8 test_origins_cerver_response (const Cerver *cerver, const char *domain) {

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, oki_doki_json, strlen (oki_doki_json));
	test_check_ptr (response);

	const u8 retval = http_response_add_whitelist_cors_header_from_cerver (
		response, cerver ? (const HttpCerver *) cerver->cerver_data : NULL, domain
	);

	http_response_delete (response);

	return retval;

}

// the whitelist of a response was always the one of the first HTTP cerver that is alive,
// with the cerver it is the one of that cerver
void http_tests_origins_from_cerver (void) {

	(void) printf ("Testing HTTP origins from a cerver...\n");

	Cerver *first = test_origins_cerver ("test-origins-first", domain_1);
	Cerver *second = test_origins_cerver ("test-origins-second", domain_3);

	test_check_unsigned_eq (test_origins_cerver_response (second, domain_3), 0, "the whitelist of the second cerver");
	test_check_unsigned_eq (test_origins_cerver_response (second, domain_1), 1, "the whitelist of the first cerver");
	test_check_unsigned_eq (test_origins_cerver_response (first, domain_1), 0, "the whitelist of the first cerver");
	test_check_unsigned_eq (test_origins_cerver_response (NULL, domain_1), 1, "the whitelist of a NULL cerver");

	cerver_teardown (second);
	cerver_teardown (first);

	(void) printf ("Done!\n");

}
