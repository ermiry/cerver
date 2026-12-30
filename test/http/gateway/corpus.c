#include <dirent.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cerver/http/gateway/internal.h"
#include "cerver/http/parser/body.h"
#include "cerver/http/parser/head.h"
#include "cerver/http/parser/parser.h"

#include "../../test.h"

#include "gateway.h"

// messages with their exact bytes: the name of each file says whether the gateway refuses or passes it

#define TEST_CORPUS_REQUESTS			"test/http/gateway/corpus/requests"
#define TEST_CORPUS_RESPONSES			"test/http/gateway/corpus/responses"

#define TEST_CORPUS_REFUSED				"refused-"
#define TEST_CORPUS_PASSED				"passed-"

#define TEST_CORPUS_NAME				"cerver-corpus"

#define TEST_CORPUS_SIZE				4096
#define TEST_CORPUS_PATH_SIZE			512
#define TEST_CORPUS_FIELDS				32

// the first response that is not informational
#define TEST_CORPUS_FINAL_STATUS		200
#define TEST_CORPUS_SWITCHING_STATUS	101

// the bytes of a failure are printed: they are an array in the tests
static void corpus_check (const bool expected, const char *bytes) {

	test_check (expected, bytes);

}

static size_t test_corpus_read (const char *path, char *message) {

	FILE *file = fopen (path, "rb");
	test_check_ptr (file);

	const size_t length = fread (message, 1, TEST_CORPUS_SIZE, file);
	test_check (length && (length < TEST_CORPUS_SIZE), path);

	(void) fclose (file);

	return length;

}

static bool test_corpus_head_passes (const CerverHttpHead *head, const bool is_request) {

	HttpGatewayHeaders headers;
	bool passes = false;

	if (is_request) {
		const HttpGatewayPeer peer = { TEST_CORPUS_NAME, "10.0.0.9", "10.0.0.9", false, false };

		const char *target = cerver_http_head_at (head, head->target);
		const char *query = (const char *) memchr (target, '?', head->target.length);
		const size_t path_length = query ? (size_t) (query - target) : head->target.length;

		passes = http_gateway_headers_host (head).data
			&& http_gateway_path_is_plain (target, path_length)
			&& http_gateway_query_is_plain (target + path_length, head->target.length - path_length)
			&& (http_gateway_headers_request (head, &peer, &headers) == HTTP_GATEWAY_HEADERS_RESULT_DONE);
	}

	else {
		passes = (head->status != TEST_CORPUS_SWITCHING_STATUS)
			&& (http_gateway_headers_response (head, TEST_CORPUS_NAME, &headers) == HTTP_GATEWAY_HEADERS_RESULT_DONE);
	}

	if (passes) http_gateway_headers_end (&headers);

	return passes;

}

// every message of the bytes: one that is refused ends its connection, and what follows it is never read
static bool test_corpus_passes (const char *message, const size_t length, const bool is_request) {

	CerverHttpField fields[TEST_CORPUS_FIELDS];
	CerverHttpParser parser;
	cerver_http_parser_init (
		&parser, is_request ? CERVER_HTTP_PARSER_TYPE_REQUEST : CERVER_HTTP_PARSER_TYPE_RESPONSE, 0, NULL,
		fields, TEST_CORPUS_FIELDS
	);

	size_t used = 0;
	bool passes = true;
	while (passes && (used < length)) {
		size_t consumed = 0;
		passes = cerver_http_parser_head (&parser, message + used, length - used, &consumed) == CERVER_HTTP_PARSER_RESULT_HEAD;
		used += consumed;

		if (passes) passes = test_corpus_head_passes (&parser.head, is_request);

		CerverHttpParserResult result = CERVER_HTTP_PARSER_RESULT_BODY;
		while (passes && (result == CERVER_HTTP_PARSER_RESULT_BODY)) {
			const char *data = NULL;
			size_t data_length = 0;
			result = cerver_http_parser_body (&parser, message + used, length - used, &consumed, &data, &data_length);
			used += consumed;
		}

		if (passes) {
			if (result == CERVER_HTTP_PARSER_RESULT_MORE) result = cerver_http_parser_finish (&parser);

			passes = (result == CERVER_HTTP_PARSER_RESULT_COMPLETE);
		}
	}

	return passes;

}

static void test_corpus_directory (const char *directory, const bool is_request) {

	DIR *files = opendir (directory);
	test_check (files != NULL, directory);

	unsigned int n_refused = 0;
	unsigned int n_passed = 0;

	const struct dirent *entry = NULL;
	while ((entry = readdir (files)) != NULL) {
		const char *name = entry->d_name;
		const bool refused = !strncmp (name, TEST_CORPUS_REFUSED, sizeof (TEST_CORPUS_REFUSED) - 1);
		const bool passed = !strncmp (name, TEST_CORPUS_PASSED, sizeof (TEST_CORPUS_PASSED) - 1);

		if (refused || passed) {
			char path[TEST_CORPUS_PATH_SIZE] = { 0 };
			(void) snprintf (path, sizeof (path), "%s/%s", directory, name);

			char message[TEST_CORPUS_SIZE] = { 0 };
			const size_t length = test_corpus_read (path, message);

			corpus_check (test_corpus_passes (message, length, is_request) == passed, path);

			if (refused) n_refused += 1;
			else n_passed += 1;
		}
	}

	(void) closedir (files);

	(void) printf ("\t\t%s: %u refused, %u passed\n", directory, n_refused, n_passed);

	test_check_true (n_refused && n_passed);

}

void http_tests_gateway_corpus (void) {

	(void) printf ("\tthe corpus...\n");

	test_corpus_directory (TEST_CORPUS_REQUESTS, true);
	test_corpus_directory (TEST_CORPUS_RESPONSES, false);

}
