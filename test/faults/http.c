#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/string.h>

#include <cerver/collections/dlist.h>

#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/cache/cache.h>
#include "cerver/http/cache/internal.h"
#include <cerver/http/core/admin.h>
#include <cerver/http/core/after.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pairs.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/headers/fields.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>

#include "cerver/http/core/internal.h"

#include "../test.h"
#include "../websockets/raw.h"
#include "faults.h"
#include "http.h"
#include "sweep.h"

// the allocations of HTTP that fail, with a fault injected in one of its calls

// the key of the query is the only calloc () of its size, with its characters and the null byte
#define FAULTS_HTTP_QUERY_KEY			"name"
#define FAULTS_HTTP_QUERY				FAULTS_HTTP_QUERY_KEY "=cerver"

#define FAULTS_HTTP_BODY				"{\"msg\": \"body\"}"

#define FAULTS_HTTP_WEB_CERVER			"faults-http-web"
#define FAULTS_HTTP_WEB_PORT			7481

// the characters of the path are the only calloc () of its size, and its String the only malloc () of its size
#define FAULTS_HTTP_STATIC_PATH			"/tmp/cerver-faults-static-path"

// the cerver without its routes, that never listens
#define FAULTS_HTTP_TREE_PORT			7096
#define FAULTS_HTTP_TREE_QUEUE			10

// the starts of a cerver with a stop delay, each one without one of its threads: more than the threads that it creates
#define FAULTS_HTTP_DELAY_PORT			7482
#define FAULTS_HTTP_DELAY_THREADS		2
#define FAULTS_HTTP_DELAY				(1 << 16)
#define FAULTS_HTTP_DELAY_STARTS		(1 << 4)
#define FAULTS_HTTP_DELAY_INTERVAL		(1 << 11)
#define FAULTS_HTTP_DELAY_LOOKS			(1 << 4)
#define FAULTS_HTTP_DELAY_STOP_LOOKS	(1 << 12)

// the microseconds that the threads stop the cerver again and again, once its teardown started
#define FAULTS_HTTP_STOP_PAUSE			(1 << 19)
// the seconds of a teardown that waits for nobody
#define FAULTS_HTTP_STOP_OTHER_SECONDS	(2 * test_time_scale ())
// more than the calls that are told apart (CERVER_SHUTDOWN_CALLS)
#define FAULTS_HTTP_STOP_THREADS		80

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

#define FAULTS_HTTP_LONG_VALUE_SIZE		700
#define FAULTS_HTTP_FORMAT_VALUE_SIZE	(HTTP_RESPONSE_HEADER_FORMAT_SIZE + 1)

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

	// the value that is formatted, longer than the buffer of the stack
	char format_value[FAULTS_HTTP_FORMAT_VALUE_SIZE] = { 0 };
	(void) memset (format_value, 'f', FAULTS_HTTP_FORMAT_VALUE_SIZE - 1);

	triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_HTTP_FORMAT_VALUE_SIZE);
	result = http_response_add_custom_header (response, HTTP_HEADER_LOCATION, "%s", format_value);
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

	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_CONTENT_LENGTH), 0, NULL);

	// a response that is reset is a new one
	http_response_reset (response);
	test_check_unsigned_eq (http_response_add_content_length_header (response, 0), 0, NULL);
	test_check_unsigned_eq (http_response_compile (response), 0, NULL);
	test_check_ptr (response->header);

	http_response_delete (response);

}

// a web cerver without memory for its HttpCerver is not created
static void faults_http_cerver_create (void) {

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (HttpCerver));
	Cerver *cerver = cerver_create_web (
		FAULTS_HTTP_WEB_CERVER, FAULTS_HTTP_WEB_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the HttpCerver did not fail");
	test_check_null_ptr (cerver);

}

static void faults_http_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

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

// the request of the faults of a receive: its path and its query, a header that must be unique and one that can repeat
#define FAULTS_HTTP_REQUEST_CERVER		"faults-http-request"
#define FAULTS_HTTP_REQUEST_PORT		7480
#define FAULTS_HTTP_REQUEST_ROUTE		"faults"
#define FAULTS_HTTP_REQUEST_QUERY		"first=1"
#define FAULTS_HTTP_REQUEST				\
	"GET /" FAULTS_HTTP_REQUEST_ROUTE "?" FAULTS_HTTP_REQUEST_QUERY " HTTP/1.1\r\n"	\
	"Host: localhost\r\nAccept: text/plain\r\n\r\n"

#define FAULTS_HTTP_DEFERRED_ROUTE		"deferred"
#define FAULTS_HTTP_DEFERRED_REQUEST	"GET /" FAULTS_HTTP_DEFERRED_ROUTE " HTTP/1.1\r\nHost: localhost\r\n\r\n"

// the first request of a cerver also creates the threads of its works
#define FAULTS_HTTP_AFTER_ROUTE			"after"
#define FAULTS_HTTP_AFTER_REQUEST		"GET /" FAULTS_HTTP_AFTER_ROUTE " HTTP/1.1\r\nHost: localhost\r\n\r\n"
#define FAULTS_HTTP_AFTER_JOBS			3

static const FaultsFunction faults_http_allocators[] = {
	FAULTS_FUNCTION_MALLOC, FAULTS_FUNCTION_CALLOC, FAULTS_FUNCTION_REALLOC
};

#define FAULTS_HTTP_N_ALLOCATORS		(sizeof (faults_http_allocators) / sizeof (faults_http_allocators[0]))

// the requests that their handler got whole, and the ones that came to it without a part of them
static unsigned int faults_http_request_whole = 0;
static unsigned int faults_http_request_partial = 0;

static void faults_http_request_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const bool whole = request->url && request->query
		&& !strcmp (request->query->str, FAULTS_HTTP_REQUEST_QUERY)
		&& http_request_get_header (request, HTTP_HEADER_HOST)
		&& http_request_get_header (request, HTTP_HEADER_ACCEPT);

	if (whole) faults_http_request_whole += 1;
	else faults_http_request_partial += 1;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, FAULTS_HTTP_REQUEST_ROUTE);

}

// the requests that were deferred, and the ones whose data was released
static unsigned int faults_http_deferred = 0;
static unsigned int faults_http_deferred_released = 0;

static void faults_http_deferred_notice (const HttpDeferredAbandon reason, void *args) {

	(void) reason;
	(void) args;

}

static void faults_http_deferred_release (void *args) {

	*((unsigned int *) args) += 1;

}

static void faults_http_deferred_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer_with (
		http_receive, faults_http_deferred_notice, &faults_http_deferred_released, faults_http_deferred_release
	), 0, NULL);

	faults_http_deferred += 1;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, FAULTS_HTTP_DEFERRED_ROUTE);

	test_check_unsigned_eq (http_receive_complete (http_receive), 0, NULL);

}

// the works that were taken, and the ones whose data was released or was never taken
static unsigned int faults_http_after_taken = 0;
static unsigned int faults_http_after_refused = 0;
static unsigned int faults_http_after_ran = 0;
static unsigned int faults_http_after_released = 0;
// the works that were taken and that the pool refused
static unsigned int faults_http_after_dropped = 0;

static void faults_http_after_work (void *data) {

	(void) data;

	test_counter_add (&faults_http_after_ran);

}

static void faults_http_after_release (void *data) {

	test_counter_add ((unsigned int *) data);

}

static void faults_http_after_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	for (unsigned int idx = 0; idx < FAULTS_HTTP_AFTER_JOBS; idx++) {
		if (http_receive_after (
			http_receive, faults_http_after_work, faults_http_after_release, &faults_http_after_released
		)) {
			faults_http_after_refused += 1;
		}

		else faults_http_after_taken += 1;
	}

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, FAULTS_HTTP_AFTER_ROUTE);

}

// a request of HTTP/1.1 is parsed and handled with the allocation after the passed ones failing
// returns true if that allocation was reached, and failed
static bool faults_http_request_failed (
	Cerver *cerver, const char *request, const FaultsFunction function, const unsigned int passed
) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	connection->socket->sock_fd = fds[0];
	connection->active = true;

	CerverReceive cerver_receive;
	(void) memset (&cerver_receive, 0, sizeof (CerverReceive));
	cerver_receive.cerver = cerver;
	cerver_receive.socket = connection->socket;
	cerver_receive.connection = connection;

	HttpReceive *http_receive = http_receive_create (&cerver_receive);
	test_check_ptr (http_receive);

	char *bytes = strdup (request);
	test_check_ptr (bytes);

	const unsigned int before = faults_triggered (function);
	faults_arm_after (function, true, FAULTS_ANY_SIZE, passed);
	http_receive->handler (http_receive, (ssize_t) strlen (bytes), bytes);
	faults_disarm (function);

	const bool failed = (faults_triggered (function) != before);

	free (bytes);

	if (connection->socket->sock_fd != -1) connection_end (connection);

	http_receive_delete (http_receive);

	connection_delete (connection);

	(void) close (fds[1]);

	return failed;

}

// a cerver without threads for its works does not take them, and the ones that its pool refuses release their data
static void faults_http_after_threads (Cerver *cerver) {

	test_check_true (faults_http_request_failed (cerver, FAULTS_HTTP_AFTER_REQUEST, FAULTS_FUNCTION_THREAD, 0));
	test_check_unsigned_eq (faults_http_after_refused, 1, "the first work had no threads");
	test_check_unsigned_eq (faults_http_after_taken, FAULTS_HTTP_AFTER_JOBS - 1, "the next one starts them");

	test_check_unsigned_eq (
		test_wait_counter (&faults_http_after_released, faults_http_after_taken, TEST_WAIT_SECONDS),
		faults_http_after_taken, NULL
	);

	const unsigned int ran = faults_http_after_ran;

	faults_arm (FAULTS_FUNCTION_THPOOL, true, FAULTS_ANY_SIZE);
	(void) faults_http_request_failed (cerver, FAULTS_HTTP_AFTER_REQUEST, FAULTS_FUNCTION_THREAD, 0);
	faults_disarm (FAULTS_FUNCTION_THPOOL);

	test_check_unsigned_eq (faults_http_after_released, faults_http_after_taken, NULL);
	test_check_unsigned_eq (faults_http_after_ran, ran, "a pool that refused the works ran them");

	faults_http_after_dropped = FAULTS_HTTP_AFTER_JOBS;

}

// a cerver whose works were configured does not start without their threads
static void faults_http_after_start (void) {

	Cerver *cerver = cerver_create_web (
		FAULTS_HTTP_REQUEST_CERVER, FAULTS_HTTP_REQUEST_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_after_pool (http_cerver, 1, 0);

	faults_arm (FAULTS_FUNCTION_THREAD, true, FAULTS_ANY_SIZE);
	const unsigned int errors = http_cerver_init (http_cerver);
	faults_disarm (FAULTS_FUNCTION_THREAD);

	test_check_unsigned_ne (errors, 0);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// a cerver that has no memory for the pool of its works, that is one of the allocations of its creation, does not start
static void faults_http_after_pool (void) {

	Cerver *cerver = NULL;
	bool failed = true;
	bool found = false;

	for (unsigned int passed = 0; failed && !found; passed++) {
		const unsigned int before = faults_triggered (FAULTS_FUNCTION_CALLOC);
		faults_arm_after (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE, passed);
		cerver = cerver_create_web (
			FAULTS_HTTP_REQUEST_CERVER, FAULTS_HTTP_REQUEST_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
		);
		faults_disarm (FAULTS_FUNCTION_CALLOC);

		failed = (faults_triggered (FAULTS_FUNCTION_CALLOC) != before);
		found = failed && cerver && cerver->cerver_data && !((HttpCerver *) cerver->cerver_data)->after;

		if (!found && cerver) (void) cerver_teardown (cerver);
	}

	test_check_true (found);
	test_check_unsigned_ne (http_cerver_init ((HttpCerver *) cerver->cerver_data), 0);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

#define FAULTS_HTTP_CACHE_NAME			"faults"
#define FAULTS_HTTP_CACHE_BYTES			((size_t) 1 << 20)
#define FAULTS_HTTP_CACHE_SECONDS		60
#define FAULTS_HTTP_CACHE_ROUTE			"cached"
#define FAULTS_HTTP_CACHE_TAG			"faults"
#define FAULTS_HTTP_CACHE_REQUEST		"GET /" FAULTS_HTTP_CACHE_ROUTE " HTTP/1.1\r\nHost: localhost\r\n\r\n"

// an allocation that is never reached: the request has all its memory
#define FAULTS_HTTP_CACHE_NEVER			(1u << 30)

static unsigned int faults_http_cache_runs = 0;

static void faults_http_cache_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	faults_http_cache_runs += 1;

	http_receive_add_cache_tag (http_receive, FAULTS_HTTP_CACHE_TAG);

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, FAULTS_HTTP_CACHE_ROUTE);

}

// a cache that has no memory for one of its parts is not created, and its cerver has nothing of it
static void faults_http_cache_create (void) {

	Cerver *cerver = cerver_create_web (
		FAULTS_HTTP_REQUEST_CERVER, FAULTS_HTTP_REQUEST_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	for (size_t index = 0; index < FAULTS_HTTP_N_ALLOCATORS; index++) {
		const FaultsFunction function = faults_http_allocators[index];

		bool failed = true;
		for (unsigned int passed = 0; failed; passed++) {
			const unsigned int before = faults_triggered (function);
			faults_arm_after (function, true, FAULTS_ANY_SIZE, passed);
			HttpCache *cache = http_cerver_create_cache (http_cerver, FAULTS_HTTP_CACHE_NAME, FAULTS_HTTP_CACHE_BYTES);
			faults_disarm (function);

			failed = (faults_triggered (function) != before);

			if (failed) {
				test_check_ptr_eq (cache, NULL);
				test_check_ptr_eq (http_cerver->caches, NULL);
			}

			else {
				test_check_ptr (cache);
				http_cerver_caches_delete (http_cerver);
			}
		}
	}

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// every allocation of a request whose answer is kept fails once: its answer is kept whole or it is not kept, and
// the requests after it are answered
static void faults_http_cache_store (void) {

	Cerver *cerver = cerver_create_web (
		FAULTS_HTTP_REQUEST_CERVER, FAULTS_HTTP_REQUEST_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	// only a cerver with event loops keeps answers
	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_EVENTS);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	HttpCache *cache = http_cerver_create_cache (http_cerver, FAULTS_HTTP_CACHE_NAME, FAULTS_HTTP_CACHE_BYTES);
	test_check_ptr (cache);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	HttpEndpoint *endpoint = http_group_get (root, FAULTS_HTTP_CACHE_ROUTE, faults_http_cache_handler);
	test_check_ptr (endpoint);
	test_check_unsigned_eq (
		http_endpoint_set_cache (endpoint, cache, FAULTS_HTTP_CACHE_SECONDS, http_cache_scope_public), 0, NULL
	);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	faults_http_cache_runs = 0;

	HttpCacheStats stats;

	for (size_t index = 0; index < FAULTS_HTTP_N_ALLOCATORS; index++) {
		bool failed = true;
		for (unsigned int passed = 0; failed; passed++) {
			// each request computes its answer
			http_cache_invalidate_all (cache);

			failed = faults_http_request_failed (cerver, FAULTS_HTTP_CACHE_REQUEST, faults_http_allocators[index], passed);

			// what was kept is a whole answer: the next request gets it or computes its own
			const unsigned int runs = faults_http_cache_runs;
			http_cache_get_stats (cache, &stats);
			const size_t hits = stats.hits;

			(void) faults_http_request_failed (
				cerver, FAULTS_HTTP_CACHE_REQUEST, FAULTS_FUNCTION_MALLOC, FAULTS_HTTP_CACHE_NEVER
			);

			http_cache_get_stats (cache, &stats);
			test_check_unsigned_eq ((faults_http_cache_runs - runs) + (stats.hits - hits), 1, NULL);
		}
	}

	// with all its memory an answer is kept and given
	http_cache_invalidate_all (cache);
	const unsigned int runs = faults_http_cache_runs;

	(void) faults_http_request_failed (cerver, FAULTS_HTTP_CACHE_REQUEST, FAULTS_FUNCTION_MALLOC, FAULTS_HTTP_CACHE_NEVER);
	(void) faults_http_request_failed (cerver, FAULTS_HTTP_CACHE_REQUEST, FAULTS_FUNCTION_MALLOC, FAULTS_HTTP_CACHE_NEVER);

	test_check_unsigned_eq (faults_http_cache_runs, runs + 1, NULL);

	http_cache_get_stats (cache, &stats);
	test_check_unsigned_gt (stats.hits, 0);
	test_check_unsigned_eq (stats.entries, 1, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// every allocation of a request of HTTP/1.1 fails once: a request that lost its url, its query or one of its headers
// is never handled, it would be another one
static void faults_http_request (void) {

	Cerver *cerver = cerver_create_web (
		FAULTS_HTTP_REQUEST_CERVER, FAULTS_HTTP_REQUEST_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	test_check_ptr (http_group_get (root, FAULTS_HTTP_REQUEST_ROUTE, faults_http_request_handler));
	test_check_ptr (http_group_get (root, FAULTS_HTTP_DEFERRED_ROUTE, faults_http_deferred_handler));
	test_check_ptr (http_group_get (root, FAULTS_HTTP_AFTER_ROUTE, faults_http_after_handler));

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	faults_http_after_threads (cerver);

	faults_http_request_whole = 0;
	faults_http_request_partial = 0;

	for (size_t index = 0; index < FAULTS_HTTP_N_ALLOCATORS; index++) {
		unsigned int passed = 0;
		while (faults_http_request_failed (cerver, FAULTS_HTTP_REQUEST, faults_http_allocators[index], passed)) passed++;

		// one that is deferred ends once, with the memory that it has
		passed = 0;
		while (
			faults_http_request_failed (cerver, FAULTS_HTTP_DEFERRED_REQUEST, faults_http_allocators[index], passed)
		) passed++;

		// each work is taken whole, or its data is still of its handler
		passed = 0;
		while (
			faults_http_request_failed (cerver, FAULTS_HTTP_AFTER_REQUEST, faults_http_allocators[index], passed)
		) passed++;
	}

	test_check_unsigned_gt (faults_http_request_whole, 0);
	test_check_unsigned_eq (
		faults_http_request_partial, 0, "a request was handled without a part of it that could not be saved"
	);

	test_check_unsigned_gt (faults_http_deferred, 0);
	test_check_unsigned_eq (faults_http_deferred_released, faults_http_deferred, NULL);
	test_check_unsigned_eq (http_cerver->n_deferred, 0, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	test_check_unsigned_gt (faults_http_after_refused, 0);
	test_check_unsigned_gt (faults_http_after_taken, 0);
	test_check_unsigned_eq (faults_http_after_ran + faults_http_after_dropped, faults_http_after_taken, NULL);
	test_check_unsigned_eq (faults_http_after_released, faults_http_after_taken, NULL);

}

static bool faults_http_delay_ended = false;

typedef struct FaultsHttpDelay {

	Cerver *cerver;
	FaultsFunction function;
	size_t size;
	// the calls to the function of cerver_start () before the one that fails
	unsigned int passed;
	bool failed;
	u8 result;
	bool ended;

} FaultsHttpDelay;

static void *faults_http_delay_start (void *data) {

	FaultsHttpDelay *start = (FaultsHttpDelay *) data;

	const unsigned int before = faults_triggered (start->function);

	faults_arm_after (start->function, true, start->size, start->passed);
	start->result = cerver_start (start->cerver);
	faults_disarm (start->function);

	start->failed = (faults_triggered (start->function) != before);
	__atomic_store_n (&start->ended, true, __ATOMIC_RELEASE);

	return NULL;

}

static Cerver *faults_http_delay_cerver (const u32 delay) {

	Cerver *cerver = cerver_create_web ("faults-delay", FAULTS_HTTP_DELAY_PORT, FAULTS_HTTP_TREE_QUEUE);
	test_check_ptr (cerver);
	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, FAULTS_HTTP_DELAY_THREADS);
	cerver_set_stop_delay (cerver, delay);

	return cerver;

}

// a client that got no response: what it received, and the ports of its connection
static void faults_http_delay_print (const int fd, const int error, const char *response) {

	struct sockaddr_in local, remote;
	(void) memset (&local, 0, sizeof (struct sockaddr_in));
	(void) memset (&remote, 0, sizeof (struct sockaddr_in));
	socklen_t length = sizeof (struct sockaddr_in);
	(void) getsockname (fd, (struct sockaddr *) &local, &length);
	length = sizeof (struct sockaddr_in);
	(void) getpeername (fd, (struct sockaddr *) &remote, &length);

	(void) printf (
		"\tno response from port %d to port %d: errno %d and %zu bytes: %.32s\n",
		ntohs (remote.sin_port), ntohs (local.sin_port), error, strlen (response), response
	);

}

// starts the cerver, that is released, with a call that fails; one that listens gets the request, if there is one
// returns the status of its response, 0 without one
static int faults_http_delay_run (FaultsHttpDelay *start, const char *request) {

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, faults_http_delay_start, start), 0, NULL);

	// it is stopped when it listens: its last steps are after it, so one of them can still fail
	int status = 0;
	bool listens = false;
	while (!listens && !__atomic_load_n (&start->ended, __ATOMIC_ACQUIRE)) {
		const int fd = raw_connect_try (FAULTS_HTTP_DELAY_PORT);
		listens = (fd >= 0);
		if (listens) {
			char response[RAW_RESPONSE_SIZE];
			if (request) {
				errno = 0;
				status = raw_request (fd, request, strlen (request), response);
				if (!status) faults_http_delay_print (fd, errno, response);
			}
			(void) close (fd);
		}
		else (void) usleep (FAULTS_HTTP_DELAY_INTERVAL);
	}

	if (listens) {
		test_check_unsigned_eq (cerver_shutdown (start->cerver), 0, NULL);
		test_check_unsigned_eq (cerver_shutdown (start->cerver), 0, NULL);
	}

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check (start->failed || !start->result, "a cerver failed to start without a fault");
	test_check_unsigned_eq (cerver_teardown (start->cerver), 0, NULL);

	return status;

}

// returns true if cerver_start () failed because of the call to the function that follows the passed ones
static bool faults_http_delay_failed (const FaultsFunction function, const u32 delay, const unsigned int passed) {

	FaultsHttpDelay start = {
		faults_http_delay_cerver (delay), function, FAULTS_ANY_SIZE, passed, false, 0, false
	};

	(void) faults_http_delay_run (&start, NULL);

	return start.failed && start.result;

}

// a cerver without the thread or the pipe of its stop delay does not start, it would stop without its delay
static void faults_http_delay (void) {

	unsigned int failures[2] = { 0, 0 };

	for (unsigned int passed = 0; passed < FAULTS_HTTP_DELAY_STARTS; passed++) {
		if (faults_http_delay_failed (FAULTS_FUNCTION_THREAD, 0, passed)) failures[0] += 1;
		if (faults_http_delay_failed (FAULTS_FUNCTION_THREAD, FAULTS_HTTP_DELAY, passed)) failures[1] += 1;
	}

	test_check_unsigned_eq (failures[1], failures[0] + 1, "the thread of the stop delay is not needed to start");

	test_check_false (faults_http_delay_failed (FAULTS_FUNCTION_PIPE, 0, 0));
	test_check (
		faults_http_delay_failed (FAULTS_FUNCTION_PIPE, FAULTS_HTTP_DELAY, 0),
		"the pipe of the stop delay is not needed to start"
	);

}

// waits a moment for the poll () that fails, that is of the thread that was created last when it is the one of the delay
static void faults_http_delay_polled (void *before) {

	const unsigned int triggered = *((const unsigned int *) before);

	for (
		unsigned int look = 0;
		(look < FAULTS_HTTP_DELAY_LOOKS) && (faults_triggered (FAULTS_FUNCTION_POLL) == triggered); look++
	) {
		(void) usleep (FAULTS_HTTP_DELAY_INTERVAL);
	}

	// what it does after it
	if (faults_triggered (FAULTS_FUNCTION_POLL) != triggered) (void) usleep (FAULTS_HTTP_DELAY_INTERVAL * FAULTS_HTTP_DELAY_LOOKS);

}

static void *faults_http_delay_poll_start (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	__atomic_store_n (&faults_http_delay_ended, true, __ATOMIC_SEQ_CST);

	return NULL;

}

// the thread of the stop delay can not wait since its first poll (): the first request to stop the cerver stops it
static void faults_http_delay_poll (void) {

	Cerver *cerver = faults_http_delay_cerver (FAULTS_HTTP_DELAY);
	unsigned int before = faults_triggered (FAULTS_FUNCTION_POLL);

	__atomic_store_n (&faults_http_delay_ended, false, __ATOMIC_SEQ_CST);

	faults_set_thread_created (faults_http_delay_polled, &before);
	faults_arm (FAULTS_FUNCTION_POLL, false, FAULTS_ANY_SIZE);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, faults_http_delay_poll_start, cerver), 0, NULL);

	int fd = -1;
	while ((fd = raw_connect_try (FAULTS_HTTP_DELAY_PORT)) < 0) (void) usleep (FAULTS_HTTP_DELAY_INTERVAL);
	(void) close (fd);

	for (
		unsigned int look = 0;
		(look < FAULTS_HTTP_DELAY_STOP_LOOKS) && (faults_triggered (FAULTS_FUNCTION_POLL) == before); look++
	) {
		(void) usleep (FAULTS_HTTP_DELAY_INTERVAL);
	}

	// the thread that starts the cerver goes on after it
	(void) usleep (FAULTS_HTTP_DELAY_INTERVAL * FAULTS_HTTP_DELAY_LOOKS * 4);

	faults_disarm (FAULTS_FUNCTION_POLL);
	faults_set_thread_created (NULL, NULL);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_POLL), before + 1, "the poll () of the delay did not fail");

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);

	for (
		unsigned int look = 0;
		(look < FAULTS_HTTP_DELAY_STOP_LOOKS) && !__atomic_load_n (&faults_http_delay_ended, __ATOMIC_SEQ_CST); look++
	) {
		(void) usleep (FAULTS_HTTP_DELAY_INTERVAL);
	}

	test_check (__atomic_load_n (&faults_http_delay_ended, __ATOMIC_SEQ_CST), "the first request did not stop the cerver");

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static void *faults_http_stop_start (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static pthread_t faults_http_stoppers[FAULTS_HTTP_STOP_THREADS];
static bool faults_http_stop_repeats = false;
static bool faults_http_stop_handled = false;
static bool faults_http_stop_returns = false;

static void *faults_http_stop_repeat (void *cerver_ptr) {

	while (__atomic_load_n (&faults_http_stop_repeats, __ATOMIC_SEQ_CST)) (void) cerver_shutdown ((Cerver *) cerver_ptr);

	return NULL;

}

// keeps the cerver in its drain until the calls end
static void faults_http_stop_request (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	__atomic_store_n (&faults_http_stop_handled, true, __ATOMIC_SEQ_CST);

	while (!__atomic_load_n (&faults_http_stop_returns, __ATOMIC_SEQ_CST)) (void) usleep (FAULTS_HTTP_DELAY_INTERVAL);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "stopped");

}

// the threads stop the cerver again and again for a while, also in the middle of its teardown
static void *faults_http_stop_repeats_end (void *data) {

	(void) usleep (FAULTS_HTTP_STOP_PAUSE);

	__atomic_store_n (&faults_http_stop_repeats, false, __ATOMIC_SEQ_CST);
	for (unsigned int idx = 0; idx < FAULTS_HTTP_STOP_THREADS; idx++) {
		test_check_int_eq (pthread_join (faults_http_stoppers[idx], NULL), 0, NULL);
	}

	__atomic_store_n (&faults_http_stop_returns, true, __ATOMIC_SEQ_CST);

	return data;

}

// more threads than the calls that are told apart stop a cerver that is being torn down: no place is left taken
static void faults_http_stop_many (void) {

	Cerver *cerver = faults_http_delay_cerver (0);
	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_THREADS);
	cerver_set_stop_accept_timeout (cerver, 0);
	HttpGroup *group = http_cerver_group_create ((HttpCerver *) cerver->cerver_data, "stop");
	test_check_ptr (http_group_get (group, "wait", faults_http_stop_request));

	pthread_t starter;
	test_check_int_eq (pthread_create (&starter, NULL, faults_http_stop_start, cerver), 0, NULL);

	int fd = -1;
	while ((fd = raw_connect_try (FAULTS_HTTP_DELAY_PORT)) < 0) (void) usleep (FAULTS_HTTP_DELAY_INTERVAL);

	const char *request = "GET /stop/wait HTTP/1.1\r\nHost: faults\r\nConnection: close\r\n\r\n";
	test_check_true (send (fd, request, strlen (request), MSG_NOSIGNAL) == (ssize_t) strlen (request));
	while (!__atomic_load_n (&faults_http_stop_handled, __ATOMIC_SEQ_CST)) (void) usleep (FAULTS_HTTP_DELAY_INTERVAL);

	__atomic_store_n (&faults_http_stop_repeats, true, __ATOMIC_SEQ_CST);
	for (unsigned int idx = 0; idx < FAULTS_HTTP_STOP_THREADS; idx++) {
		test_check_int_eq (pthread_create (&faults_http_stoppers[idx], NULL, faults_http_stop_repeat, cerver), 0, NULL);
	}

	test_check_int_eq (pthread_join (starter, NULL), 0, NULL);

	pthread_t ender;
	test_check_int_eq (pthread_create (&ender, NULL, faults_http_stop_repeats_end, NULL), 0, NULL);

	const double start = test_wait_now ();
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);
	test_check (
		(test_wait_now () - start) < FAULTS_HTTP_STOP_OTHER_SECONDS, "a call that returned held the teardown"
	);

	test_check_int_eq (pthread_join (ender, NULL), 0, NULL);
	(void) close (fd);

}

// a cerver without memory for the pool of its admin routes starts, and its default pool answers them
static void faults_http_admin_pool (void) {

	// what the cerver logs tells why it gave no response
	cerver_log_init ();

	for (unsigned int fails = 0; fails < 2; fails++) {
		Cerver *cerver = faults_http_delay_cerver (0);
		HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
		http_cerver_enable_admin_routes (http_cerver, true);

		// the default pool was created with the cerver, the one of the admin routes is the first of cerver_start ()
		FaultsHttpDelay start = {
			cerver, FAULTS_FUNCTION_CALLOC, sizeof (HttpPool), fails ? 0U : (unsigned int) HTTP_CERVER_POOLS_SIZE,
			false, 0, false
		};

		const int status = faults_http_delay_run (
			&start, "GET /cerver/metrics HTTP/1.1\r\nHost: faults\r\nConnection: close\r\n\r\n"
		);

		const char *start_name = fails ? "without its pool" : "with its pool";
		test_check_unsigned_eq (start.result, 0, start_name);
		test_check_int_eq (status, HTTP_STATUS_OK, start_name);
		test_check_bool_eq (start.failed, fails != 0, NULL);
	}

	cerver_log_end ();

}

void faults_tests_http (void) {

	(void) printf ("Testing FAULTS http...\n");

	faults_http_query_pairs ();

	faults_http_response_header_grow ();

	faults_http_response_incomplete ();

	faults_http_cerver_create ();

	faults_http_static_path ();

	faults_http_route_listeners ();

	faults_http_tree ();

	faults_http_delay ();

	faults_http_delay_poll ();

	faults_http_stop_many ();

	faults_http_admin_pool ();

	faults_http_after_start ();

	faults_http_after_pool ();

	faults_http_cache_create ();

	faults_http_cache_store ();

	faults_http_request ();

	(void) printf ("Done!\n");

}
