#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/string.h>

#include <cerver/collections/dlist.h>

#include <cerver/config.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/admin.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pairs.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/parser/http_parser.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "faults.h"
#include "http.h"
#include "sweep.h"

// the allocations of HTTP that fail, with a fault injected in one of its calls

// the key of the query is the only calloc () of its size, with its characters and the null byte
#define FAULTS_HTTP_QUERY_KEY			"name"
#define FAULTS_HTTP_QUERY				FAULTS_HTTP_QUERY_KEY "=cerver"

// two headers of this length do not fit in the buffer of the response,
// so its header is the only calloc () of its size
#define FAULTS_HTTP_HEADER_VALUE_SIZE	160

#define FAULTS_HTTP_BODY				"{\"msg\": \"body\"}"

// the characters of the path are the only calloc () of its size, and its String the only malloc () of its size
#define FAULTS_HTTP_STATIC_PATH			"/tmp/cerver-faults-static-path"

// the cerver without its routes, that never listens
#define FAULTS_HTTP_TREE_PORT			7096
#define FAULTS_HTTP_TREE_QUEUE			10

// a pair without memory for its key is not added (it copied the key into NULL)
static void faults_http_query_pairs (void) {

	const char *query = FAULTS_HTTP_QUERY;

	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (FAULTS_HTTP_QUERY_KEY));
	DoubleList *pairs = http_parse_query_into_pairs (query, query + strlen (query));
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_ptr (pairs);
	test_check_unsigned_eq ((unsigned int) dlist_size (pairs), 0, "a pair without its key was added");

	dlist_delete (pairs);

}

// a response with two headers that do not fit in its buffer and a body
static HttpResponse *faults_http_response_create (const char *value) {

	HttpResponse *response = (HttpResponse *) http_response_new ();
	test_check_ptr (response);

	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, value), 0, NULL);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_CONTENT_LOCATION, value), 0, NULL);
	test_check_unsigned_eq (
		http_response_set_data_ref (response, FAULTS_HTTP_BODY, strlen (FAULTS_HTTP_BODY)), 0, NULL
	);

	return response;

}

// the size of the calloc () of the header of the response, measured with a twin response
static size_t faults_http_response_header_size (const char *value) {

	HttpResponse *twin = faults_http_response_create (value);
	http_response_compile_header (twin);
	const size_t header_size = twin->header_len + 1;
	http_response_delete (twin);

	return header_size;

}

// a response whose header could not be allocated is not compiled with only its body
static void faults_http_response_compile (void) {

	HttpCerver *http_cerver = http_cerver_new ();
	test_check_ptr (http_cerver);
	test_check_unsigned_eq (http_responses_init (http_cerver), 0, NULL);

	char value[FAULTS_HTTP_HEADER_VALUE_SIZE] = { 0 };
	(void) memset (value, 'v', FAULTS_HTTP_HEADER_VALUE_SIZE - 1);

	const size_t header_size = faults_http_response_header_size (value);
	test_check (header_size > HTTP_RESPONSE_HEADER_BUFFER_SIZE, "the header fits in the buffer of the response");

	HttpResponse *response = faults_http_response_create (value);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);
	faults_arm (FAULTS_FUNCTION_CALLOC, true, header_size);
	const u8 result = http_response_compile (response);
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, "the header did not fail");
	test_check_unsigned_eq (result, 1, NULL);
	test_check_null_ptr (response->header);
	test_check_null_ptr (response->res);

	// with memory again, it is compiled with its header
	test_check_unsigned_eq (http_response_compile (response), 0, NULL);
	test_check_unsigned_eq (
		(unsigned int) response->res_len, (unsigned int) (header_size - 1 + strlen (FAULTS_HTTP_BODY)), NULL
	);

	http_response_compile_header (NULL);
	test_check_unsigned_eq (http_response_compile (NULL), 1, NULL);

	http_response_delete (response);

	http_responses_end ();
	http_cerver_delete (http_cerver);

}

#define FAULTS_HTTP_LONG_VALUE_SIZE		700

// a header that needs memory and does not get it is not added, the one that the response had is kept
static void faults_http_response_header_grow (void) {

	char value[FAULTS_HTTP_LONG_VALUE_SIZE] = { 0 };
	(void) memset (value, 'v', FAULTS_HTTP_LONG_VALUE_SIZE - 1);

	HttpResponse *response = (HttpResponse *) http_response_new ();
	test_check_ptr (response);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, "/kept"), 0, NULL);

	const size_t length = response->headers.length;

	// the lines of the list
	unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm (FAULTS_FUNCTION_MALLOC, true, HTTP_HEADERS_BUFFER_SIZE << 1);
	u8 result = http_response_add_header (response, HTTP_HEADER_LOCATION, value);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the lines did not fail");
	test_check_unsigned_eq (result, 1, NULL);
	test_check_unsigned_eq (response->headers.length, length, NULL);
	test_check_unsigned_eq (http_headers_count (&response->headers, HTTP_HEADER_LOCATION), 1, NULL);

	// the value that is formatted
	triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_HTTP_LONG_VALUE_SIZE);
	result = http_response_add_custom_header (response, HTTP_HEADER_LOCATION, "%s", value);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the value did not fail");
	test_check_unsigned_eq (result, 1, NULL);
	test_check_unsigned_eq (response->headers.length, length, NULL);

	// the fields of the list
	for (unsigned int idx = response->headers.count; idx < HTTP_HEADERS_FIELDS_SIZE; idx++) {
		test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_VIA, "v"), 0, NULL);
	}

	triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm (FAULTS_FUNCTION_MALLOC, true, (HTTP_HEADERS_FIELDS_SIZE << 1) * sizeof (HttpHeaderField));
	result = http_response_header_add (response, HTTP_HEADER_VIA, "v");
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the fields did not fail");
	test_check_unsigned_eq (result, 1, NULL);
	test_check_unsigned_eq (response->headers.count, HTTP_HEADERS_FIELDS_SIZE, NULL);

	// with memory it is added
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_VIA, "v"), 0, NULL);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, value), 0, NULL);

	http_response_delete (response);

}

// a response without memory for its Content-Length is not compiled, so it is never sent without it
static void faults_http_response_incomplete (void) {

	// the line fills the list, only the one of the Content-Length does not fit
	char value[HTTP_HEADERS_BUFFER_SIZE] = { 0 };
	(void) memset (value, 'v', HTTP_HEADERS_BUFFER_SIZE - strlen ("Location: \r\n"));

	HttpResponse *response = (HttpResponse *) http_response_new ();
	test_check_ptr (response);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, value), 0, NULL);
	test_check_unsigned_eq (http_response_set_data_ref (response, (void *) FAULTS_HTTP_BODY, strlen (FAULTS_HTTP_BODY)), 0, NULL);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm (FAULTS_FUNCTION_MALLOC, true, HTTP_HEADERS_BUFFER_SIZE << 1);
	const u8 result = http_response_add_content_length_header (response, strlen (FAULTS_HTTP_BODY));
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the lines did not fail");
	test_check_unsigned_eq (result, 1, NULL);

	test_check_unsigned_eq (http_response_compile (response), 1, NULL);
	test_check_null_ptr (response->header);
	test_check_null_ptr (response->res);

	// a response that is reset is a new one
	http_response_reset (response);
	test_check_unsigned_eq (http_response_add_content_length_header (response, 0), 0, NULL);
	test_check_unsigned_eq (http_response_compile (response), 0, NULL);
	test_check_ptr (response->header);

	http_response_delete (response);

}

static void faults_http_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

}

// adds the static path with a fault armed in one of the allocations of its path
static void faults_http_static_path_add_failed (
	HttpCerver *http_cerver, const FaultsFunction function, const size_t size
) {

	const size_t paths = dlist_size (http_cerver->static_paths);

	const unsigned int triggered = faults_triggered (function);
	faults_arm (function, true, size);
	HttpStaticPath *static_path = http_cerver_static_path_add (http_cerver, FAULTS_HTTP_STATIC_PATH);
	faults_disarm (function);

	test_check_unsigned_eq (faults_triggered (function), triggered + 1, "the path did not fail");
	test_check_null_ptr (static_path);
	test_check_unsigned_eq ((unsigned int) dlist_size (http_cerver->static_paths), (unsigned int) paths, NULL);

}

// a static path without memory for its path is not added (it was resolved with a NULL path)
static void faults_http_static_path (void) {

	// the lists of the HttpCerver are created with it, without a cerver
	HttpCerver *http_cerver = http_cerver_create (NULL);
	test_check_ptr (http_cerver);

	faults_http_static_path_add_failed (http_cerver, FAULTS_FUNCTION_CALLOC, sizeof (FAULTS_HTTP_STATIC_PATH));
	faults_http_static_path_add_failed (http_cerver, FAULTS_FUNCTION_MALLOC, sizeof (String));

	test_check_ptr (http_cerver_static_path_add (http_cerver, FAULTS_HTTP_STATIC_PATH));
	test_check_unsigned_eq ((unsigned int) dlist_size (http_cerver->static_paths), 1, NULL);

	http_cerver_delete (http_cerver);

}

static HttpCerver *faults_http_listener_create (void) {

	HttpCerver *http_cerver = http_cerver_create (NULL);
	test_check_ptr (http_cerver);

	HttpGroup *group = http_cerver_group_create (http_cerver, "internal");
	http_group_set_listener (group, CERVER_LISTENER_MAIN);
	test_check_ptr (http_group_get (group, "metrics", faults_http_handler));

	return http_cerver;

}

// a cerver without memory for the routes of its listeners does not compile them
static void faults_http_route_listeners (void) {

	HttpCerver *http_cerver = faults_http_listener_create ();

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);
	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (HttpRouteListener));
	const u8 result = http_cerver_routes_compile (http_cerver);
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, "the listeners did not fail");
	test_check_unsigned_ne (result, 0);

	http_cerver_delete (http_cerver);

	http_cerver = faults_http_listener_create ();
	test_check_unsigned_eq (http_cerver_routes_compile (http_cerver), 0, NULL);
	http_cerver_delete (http_cerver);

}

typedef enum FaultsHttpTreePart {

	FAULTS_HTTP_TREE_PART_TREE,
	FAULTS_HTTP_TREE_PART_GROUPS,
	FAULTS_HTTP_TREE_PART_COMPATIBILITY,
	FAULTS_HTTP_TREE_PART_VALIDATORS,
	FAULTS_HTTP_TREE_PARTS

} FaultsHttpTreePart;

// the runs of the sweep that left the cerver without each part
static unsigned int faults_http_tree_missing[FAULTS_HTTP_TREE_PARTS] = { 0 };

static bool faults_http_tree_count_missing (const HttpTree *tree) {

	const bool missing[FAULTS_HTTP_TREE_PARTS] = {
		!tree, tree && !tree->groups, tree && !tree->compatibility_endpoints, tree && !tree->validators
	};

	bool retval = false;
	for (unsigned int part = 0; part < FAULTS_HTTP_TREE_PARTS; part++) {
		if (missing[part]) faults_http_tree_missing[part] += 1;
		retval = retval || missing[part];
	}

	return retval;

}

static bool faults_http_tree_validate (const char *value, const size_t length) {

	return value && length;

}

// what an application calls before the start
// returns true with all of its routes, one that is missing must be an error of the start
static bool faults_http_tree_settings (HttpCerver *http_cerver) {

	bool complete = false;

	http_cerver_set_method_not_allowed (http_cerver, true);
	http_cerver_set_method_not_allowed_handler (http_cerver, faults_http_handler);
	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_STRICT);
	http_cerver_set_max_route_params (http_cerver, HTTP_TREE_DEFAULT_MAX_PARAMS);

	(void) http_cerver_register_param_validator (http_cerver, "faults", faults_http_tree_validate);
	(void) http_cerver_add_before (http_cerver, NULL);
	(void) http_cerver_add_after (http_cerver, NULL);

	HttpGroup *group = http_cerver_group_create (http_cerver, "api");
	if (group) {
		test_check_ptr (http_cerver->tree->groups);

		HttpGroup *child = http_group_create (group, "items");
		complete = http_group_get (child, "/:id", faults_http_handler) && http_group_get (child, "/list", faults_http_handler)
			&& http_group_get (child, "/last", faults_http_handler);
	}

	if (!http_cerver->tree) {
		test_check_null_ptr (http_cerver_routes_error (http_cerver));
		test_check_unsigned_eq (http_cerver_routes_errors_count (http_cerver), 0, NULL);
	}

	return complete;

}

// a cerver without a part of its routes does not compile them & has metrics, the sweep checks that nothing leaks
static void faults_http_tree_create (void *data) {

	(void) data;

	HttpCerver *http_cerver = http_cerver_create (NULL);
	if (http_cerver) {
		http_cerver_enable_admin_routes (http_cerver, true);

		const bool incomplete = faults_http_tree_count_missing (http_cerver->tree);

		const bool complete = faults_http_tree_settings (http_cerver);

		str_delete (http_cerver_metrics_generate (http_cerver));

		const u8 result = http_cerver_routes_compile (http_cerver);
		if (incomplete || !complete) test_check_unsigned_eq (result, 1, "a cerver without its routes was compiled");

		http_cerver_delete (http_cerver);
	}

}

static void faults_http_tree_remove (HttpCerver *http_cerver, const FaultsHttpTreePart part) {

	HttpTree *tree = http_cerver->tree;
	DoubleList **list = NULL;

	switch (part) {
		case FAULTS_HTTP_TREE_PART_GROUPS: list = &tree->groups; break;
		case FAULTS_HTTP_TREE_PART_COMPATIBILITY: list = &tree->compatibility_endpoints; break;
		case FAULTS_HTTP_TREE_PART_VALIDATORS: list = &tree->validators; break;

		default: break;
	}

	if (list) {
		dlist_delete (*list);
		*list = NULL;
	}

	else {
		http_tree_delete (tree);
		http_cerver->tree = NULL;
	}

}

// a cerver without a part of its routes returns an error when it starts
static void faults_http_tree_start (const FaultsHttpTreePart part) {

	Cerver *cerver = cerver_create_web ("faults-tree", FAULTS_HTTP_TREE_PORT, FAULTS_HTTP_TREE_QUEUE);
	test_check_ptr (cerver);

	faults_http_tree_remove ((HttpCerver *) cerver->cerver_data, part);

	test_check_unsigned_eq (cerver_start (cerver), 1, "a cerver without its routes was started");
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static void faults_http_tree (void) {

	faults_sweep_path ("routes tree", faults_http_tree_create, NULL);

	for (unsigned int part = 0; part < FAULTS_HTTP_TREE_PARTS; part++) {
		test_check_unsigned_ne (faults_http_tree_missing[part], 0);

		faults_http_tree_start ((FaultsHttpTreePart) part);
	}

}

static unsigned int faults_http_triggered (void) {

	return faults_triggered (FAULTS_FUNCTION_MALLOC) + faults_triggered (FAULTS_FUNCTION_CALLOC);

}

// a receive of the size of the part is created with the allocation of that part failing
static void faults_http_receive_create_failed (CerverReceive *cerver_receive, const size_t size) {

	const unsigned int triggered = faults_http_triggered ();

	// the compiler can merge a malloc () and its memset () in a calloc ()
	faults_arm (FAULTS_FUNCTION_MALLOC, true, size);
	faults_arm (FAULTS_FUNCTION_CALLOC, true, size);
	HttpReceive *http_receive = http_receive_create (cerver_receive);
	faults_disarm (FAULTS_FUNCTION_CALLOC);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_http_triggered (), triggered + 1, "the part of the receive did not fail");
	test_check_null_ptr (http_receive);

}

// a receive without memory for its parser or its request is not returned
// (the parser was initialized in NULL, and the request was used without a check)
static void faults_http_receive_create (void) {

	HttpCerver *http_cerver = http_cerver_create (NULL);
	test_check_ptr (http_cerver);

	Cerver cerver = CERVER_ZERO_INITIALIZER;
	cerver.cerver_data = http_cerver;

	CerverReceive cerver_receive = CERVER_ZERO_INITIALIZER;
	cerver_receive.cerver = &cerver;

	faults_http_receive_create_failed (&cerver_receive, sizeof (http_parser));
	faults_http_receive_create_failed (&cerver_receive, sizeof (HttpRequest));

	HttpReceive *http_receive = http_receive_create (&cerver_receive);
	test_check_ptr (http_receive);
	http_receive_delete (http_receive);

	http_cerver_delete (http_cerver);

}

void faults_tests_http (void) {

	(void) printf ("Testing FAULTS http...\n");

	faults_http_query_pairs ();

	faults_http_response_compile ();

	faults_http_response_header_grow ();

	faults_http_response_incomplete ();

	faults_http_static_path ();

	faults_http_route_listeners ();

	faults_http_tree ();

	faults_http_receive_create ();

	(void) printf ("Done!\n");

}
