#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/multipart.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// the authentication of the requests of HTTP/2 whose body did not arrive yet

#define AUTH_TEST_PORT_BASE				((1 << 14) + (3 << 11) + (1 << 5))

// a connection only has half of them, and every request of the stop is authenticated at the same time
#define AUTH_TEST_THREADS				8
#define AUTH_TEST_STREAM				1
#define AUTH_TEST_NEXT_STREAM			3
#define AUTH_TEST_LAST_STREAM			5

#define AUTH_TEST_PIECE					(1 << 10)
#define AUTH_TEST_LIMIT					(1 << 12)
#define AUTH_TEST_LARGE					(1 << 18)
#define AUTH_TEST_WAITS					(1 << 12)

// 2^20 ns
#define AUTH_TEST_PAUSE					1048576L
#define AUTH_TEST_STOP_WAIT					500000000L
#define AUTH_TEST_DRAIN_SECONDS				32
#define AUTH_TEST_STOP_LIMIT				8
#define AUTH_TEST_STOP_REQUESTS				3

typedef enum AuthTestBody {

	// the end of the body arrives after its authentication
	AUTH_TEST_BODY_LATE			= 0,
	// it arrives complete while its request is authenticated
	AUTH_TEST_BODY_EARLY		= 1,
	// the same, and trailers are its end
	AUTH_TEST_BODY_TRAILERS		= 2

} AuthTestBody;

static u16 auth_test_port = AUTH_TEST_PORT_BASE;

static unsigned int auth_test_started = 0;
static unsigned int auth_test_handled = 0;

// the authentication waits until the test lets it go on
static bool auth_test_holds = false;

static const char *auth_test_none = { "none" };

static char auth_test_body[AUTH_TEST_LARGE] = { 0 };

static unsigned int auth_test_count (const unsigned int *counter) { return __atomic_load_n (counter, __ATOMIC_SEQ_CST); }

static void auth_test_wait (const unsigned int *counter, const unsigned int expected) {

	test_check_unsigned_eq (test_wait_counter (counter, expected, TEST_WAIT_SECONDS), expected, NULL);

}

static void auth_test_hold (const bool holds) { __atomic_store_n (&auth_test_holds, holds, __ATOMIC_SEQ_CST); }

// 0 authenticates the request
static unsigned int auth_test_authentication (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) http_receive;

	test_counter_add (&auth_test_started);

	const struct timespec pause = { 0, AUTH_TEST_PAUSE };
	for (unsigned int idx = 0; (idx < AUTH_TEST_WAITS) && __atomic_load_n (&auth_test_holds, __ATOMIC_SEQ_CST); idx++) {
		(void) nanosleep (&pause, NULL);
	}

	return http_request_get_custom_header (request, "x-key") ? 0 : 1;

}

// answers with the bytes of the body and the trailer of the request
static void auth_test_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	size_t trailer_length = 0;
	const char *trailer = http_request_get_trailer (request, "x-sum", &trailer_length);
	const size_t length = request->body ? request->body->len : 0;

	test_check_int_eq (length ? memcmp (request->body->str, auth_test_body, length) : 0, 0, NULL);

	test_counter_add (&auth_test_handled);

	char text[HTTP2_TEST_CLIENT_NAME_SIZE] = { 0 };
	const int size = snprintf (
		text, HTTP2_TEST_CLIENT_NAME_SIZE, "%zu %.*s",
		length, trailer ? (int) trailer_length : (int) strlen (auth_test_none), trailer ? trailer : auth_test_none
	);
	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, text, (size_t) size);

}

static void auth_test_parts_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	const char *value = http_request_multi_parts_get_value (request, "name");

	test_counter_add (&auth_test_handled);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, value ? value : "", value ? strlen (value) : 0);

}

static void *auth_test_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static HttpEndpoint *auth_test_endpoint (HttpGroup *group, const char *path, const HttpHandler handler) {

	HttpEndpoint *endpoint = http_group_post (group, path, handler);
	test_check_ptr (endpoint);

	http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (endpoint, auth_test_authentication);

	return endpoint;

}

static void auth_test_request (Http2TestClient *client, const u32 stream_id, const char *path, const bool has_key) {

	const Http2TestField fields[] = {
		{ "content-type", !strcmp (path, "/parts") ? "multipart/form-data; boundary=xx" : "text/plain" }, { "x-key", "one" }
	};

	http2_client_request (client, stream_id, "POST", path, fields, has_key ? 2 : 1, false);

}

static void auth_test_response (
	Http2TestClient *client, const u32 stream_id, const unsigned int status, const char *body
) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);

	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "a response did not arrive");
	test_check_unsigned_eq (response.status, status, NULL);

	if (body) {
		test_check_unsigned_eq (response.body_size, strlen (body), NULL);
		test_check_int_eq (memcmp (response.body, body, response.body_size), 0, NULL);
	}

	http2_client_response_end (&response);

}

// the client did not send its body, and it gets its answer
static void auth_test_rejected (Http2TestClient *client, const unsigned int handled) {

	const unsigned int started = auth_test_count (&auth_test_started);

	auth_test_request (client, AUTH_TEST_STREAM, "/data", false);
	auth_test_response (client, AUTH_TEST_STREAM, 401, NULL);
	http2_client_expect_reset (client, AUTH_TEST_STREAM, HTTP2_ERROR_NO_ERROR);

	test_check_unsigned_eq (auth_test_count (&auth_test_started), started + 1, NULL);
	test_check_unsigned_eq (auth_test_count (&auth_test_handled), handled, NULL);

	// the connection goes on
	auth_test_request (client, AUTH_TEST_NEXT_STREAM, "/data", true);
	http2_client_send_data (client, AUTH_TEST_NEXT_STREAM, auth_test_body, AUTH_TEST_PIECE, true);
	auth_test_response (client, AUTH_TEST_NEXT_STREAM, 200, "1024 none");

}

static void auth_test_authorized (Http2TestClient *client, const AuthTestBody type) {

	static const Http2TestField trailers[] = { { "x-sum", "two" } };

	const unsigned int started = auth_test_count (&auth_test_started);
	const unsigned int handled = auth_test_count (&auth_test_handled);

	auth_test_hold (true);

	auth_test_request (client, AUTH_TEST_STREAM, "/data", true);
	auth_test_wait (&auth_test_started, started + 1);

	http2_client_send_data (client, AUTH_TEST_STREAM, auth_test_body, AUTH_TEST_PIECE, type == AUTH_TEST_BODY_EARLY);
	if (type == AUTH_TEST_BODY_TRAILERS) http2_client_send_headers (client, AUTH_TEST_STREAM, trailers, 1, true);

	test_check_true (http2_client_quiet (client, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (auth_test_count (&auth_test_handled), handled, NULL);

	auth_test_hold (false);

	if (type == AUTH_TEST_BODY_LATE) {
		// it waits for the rest of its body without a thread
		test_check_true (http2_client_quiet (client, HTTP2_TEST_CLIENT_QUIET));
		test_check_unsigned_eq (auth_test_count (&auth_test_handled), handled, NULL);

		http2_client_send_data (
			client, AUTH_TEST_STREAM, auth_test_body + AUTH_TEST_PIECE, AUTH_TEST_LARGE - AUTH_TEST_PIECE, true
		);
	}

	auth_test_response (
		client, AUTH_TEST_STREAM, 200,
		(type == AUTH_TEST_BODY_LATE) ? "262144 none" : ((type == AUTH_TEST_BODY_EARLY) ? "1024 none" : "1024 two")
	);

	test_check_unsigned_eq (auth_test_count (&auth_test_started), started + 1, "a request was authenticated two times");
	test_check_unsigned_eq (auth_test_count (&auth_test_handled), handled + 1, NULL);

}

// a request that is not authenticated has its first window, and nothing more
static void auth_test_window (Http2TestClient *client) {

	const unsigned int started = auth_test_count (&auth_test_started);

	auth_test_hold (true);

	auth_test_request (client, AUTH_TEST_STREAM, "/data", true);
	auth_test_wait (&auth_test_started, started + 1);

	http2_client_send_data (client, AUTH_TEST_STREAM, auth_test_body, client->server_initial_window, false);
	test_check_true (http2_client_quiet (client, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (client->n_stream_updates, 0, "a request that is not authenticated has more window");

	auth_test_hold (false);

	http2_client_send_data (
		client, AUTH_TEST_STREAM, auth_test_body + client->server_initial_window,
		AUTH_TEST_LARGE - client->server_initial_window, true
	);
	auth_test_response (client, AUTH_TEST_STREAM, 200, "262144 none");

}

// the limit of the body is found when the request is authorized, with what arrived before
static void auth_test_large (Http2TestClient *client) {

	const unsigned int started = auth_test_count (&auth_test_started);
	const unsigned int handled = auth_test_count (&auth_test_handled);

	auth_test_hold (true);

	auth_test_request (client, AUTH_TEST_STREAM, "/small", true);
	auth_test_wait (&auth_test_started, started + 1);

	http2_client_send_data (client, AUTH_TEST_STREAM, auth_test_body, AUTH_TEST_LIMIT + 1, false);
	test_check_true (http2_client_quiet (client, HTTP2_TEST_CLIENT_QUIET));

	auth_test_hold (false);

	auth_test_response (client, AUTH_TEST_STREAM, 413, NULL);
	http2_client_expect_reset (client, AUTH_TEST_STREAM, HTTP2_ERROR_NO_ERROR);
	test_check_unsigned_eq (auth_test_count (&auth_test_handled), handled, NULL);

}

static void auth_test_parts (Http2TestClient *client) {

	static const char body[] = { "--xx\r\nContent-Disposition: form-data; name=\"name\"\r\n\r\nthree\r\n--xx--\r\n" };
	static const size_t first = 16;

	const unsigned int started = auth_test_count (&auth_test_started);

	auth_test_hold (true);

	auth_test_request (client, AUTH_TEST_STREAM, "/parts", true);
	auth_test_wait (&auth_test_started, started + 1);

	http2_client_send_data (client, AUTH_TEST_STREAM, body, first, false);
	test_check_true (http2_client_quiet (client, HTTP2_TEST_CLIENT_QUIET));

	auth_test_hold (false);

	http2_client_send_data (client, AUTH_TEST_STREAM, body + first, strlen (body) - first, true);
	auth_test_response (client, AUTH_TEST_STREAM, 200, "three");

}

// its client leaves the request while it is authenticated, or when it waits for the rest of its body
static void auth_test_cancelled (Http2TestClient *client, const bool authorized) {

	const unsigned int started = auth_test_count (&auth_test_started);
	const unsigned int handled = auth_test_count (&auth_test_handled);

	auth_test_hold (!authorized);

	auth_test_request (client, AUTH_TEST_STREAM, "/data", true);
	http2_client_send_data (client, AUTH_TEST_STREAM, auth_test_body, AUTH_TEST_PIECE, false);
	auth_test_wait (&auth_test_started, started + 1);
	if (authorized) test_check_true (http2_client_quiet (client, HTTP2_TEST_CLIENT_QUIET));

	http2_client_send_word (client, HTTP2_FRAME_TYPE_RST_STREAM, AUTH_TEST_STREAM, HTTP2_ERROR_CANCEL);
	test_check_true (http2_client_quiet (client, HTTP2_TEST_CLIENT_QUIET));

	auth_test_hold (false);

	auth_test_request (client, AUTH_TEST_NEXT_STREAM, "/data", true);
	http2_client_send_data (client, AUTH_TEST_NEXT_STREAM, auth_test_body, AUTH_TEST_PIECE, true);
	auth_test_response (client, AUTH_TEST_NEXT_STREAM, 200, "1024 none");

	test_check_unsigned_eq (auth_test_count (&auth_test_handled), handled + 1, NULL);

}

static void auth_test_requests (const u16 port) {

	#define AUTH_TEST_CONNECTION(call) \
		do { Http2TestClient client; http2_client_connect (&client, port); call; http2_client_close (&client); } while (0)

	AUTH_TEST_CONNECTION (auth_test_rejected (&client, auth_test_count (&auth_test_handled)));
	AUTH_TEST_CONNECTION (auth_test_authorized (&client, AUTH_TEST_BODY_LATE));
	AUTH_TEST_CONNECTION (auth_test_authorized (&client, AUTH_TEST_BODY_EARLY));
	AUTH_TEST_CONNECTION (auth_test_authorized (&client, AUTH_TEST_BODY_TRAILERS));
	AUTH_TEST_CONNECTION (auth_test_window (&client));
	AUTH_TEST_CONNECTION (auth_test_large (&client));
	AUTH_TEST_CONNECTION (auth_test_parts (&client));
	AUTH_TEST_CONNECTION (auth_test_cancelled (&client, false));
	AUTH_TEST_CONNECTION (auth_test_cancelled (&client, true));

	#undef AUTH_TEST_CONNECTION

}

static void *auth_test_teardown (void *cerver_ptr) {

	test_check_unsigned_eq (cerver_teardown ((Cerver *) cerver_ptr), 0, NULL);

	return NULL;

}

// the cerver stops while requests are authenticated: the body of an authorized one has the time of the drain to arrive,
// and the drain ends when they have their answers
static void auth_test_stop (Cerver *cerver, const u16 port, const pthread_t thread) {

	const unsigned int started = auth_test_count (&auth_test_started);

	Http2TestClient client;
	http2_client_connect (&client, port);
	client.keep_goaways = true;
	client.answer_pings = true;

	auth_test_hold (true);

	auth_test_request (&client, AUTH_TEST_STREAM, "/data", true);
	auth_test_request (&client, AUTH_TEST_NEXT_STREAM, "/data", true);
	http2_client_send_data (&client, AUTH_TEST_NEXT_STREAM, auth_test_body, AUTH_TEST_PIECE, true);
	auth_test_request (&client, AUTH_TEST_LAST_STREAM, "/data", false);
	auth_test_wait (&auth_test_started, started + AUTH_TEST_STOP_REQUESTS);

	const double stopped = test_wait_now ();

	pthread_t stopper;
	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_int_eq (pthread_create (&stopper, NULL, auth_test_teardown, cerver), 0, NULL);
	http2_client_wait_goaways (&client, 2);

	// the drain has this time to end without the requests
	const struct timespec pause = { 0, AUTH_TEST_STOP_WAIT };
	(void) nanosleep (&pause, NULL);
	auth_test_hold (false);
	(void) nanosleep (&pause, NULL);
	http2_client_send_data (&client, AUTH_TEST_STREAM, auth_test_body, AUTH_TEST_PIECE, true);

	static const u32 streams[AUTH_TEST_STOP_REQUESTS] = { AUTH_TEST_STREAM, AUTH_TEST_NEXT_STREAM, AUTH_TEST_LAST_STREAM };
	static const unsigned int statuses[AUTH_TEST_STOP_REQUESTS] = { 200, 200, 401 };

	Http2TestResponse responses[AUTH_TEST_STOP_REQUESTS];
	for (unsigned int idx = 0; idx < AUTH_TEST_STOP_REQUESTS; idx++) http2_client_response_init (&responses[idx], streams[idx]);

	test_check (
		http2_client_collect (&client, responses, AUTH_TEST_STOP_REQUESTS, HTTP2_TEST_CLIENT_TIMEOUT), "a response did not arrive"
	);

	for (unsigned int idx = 0; idx < AUTH_TEST_STOP_REQUESTS; idx++) {
		test_check_unsigned_eq (responses[idx].status, statuses[idx], NULL);
		http2_client_response_end (&responses[idx]);
	}

	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);
	test_check (
		(test_wait_now () - stopped) < (AUTH_TEST_STOP_LIMIT * test_time_scale ()), "the drain waited for more than its requests"
	);

	http2_client_close (&client);

}

static void test_auth_model (const CerverHandlerType handler_type) {

	const u16 port = auth_test_port++;

	Cerver *cerver = cerver_create_web ("http2-auth", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_handler_type (cerver, handler_type);
	cerver_set_thpool_n_threads (cerver, AUTH_TEST_THREADS);
	cerver_set_drain_timeout (cerver, AUTH_TEST_DRAIN_SECONDS);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);

	HttpGroup *group = http_cerver_group_create (http_cerver, "");
	(void) auth_test_endpoint (group, "data", auth_test_handler);
	http_endpoint_set_max_body_size (auth_test_endpoint (group, "small", auth_test_handler), AUTH_TEST_LIMIT);
	http_endpoint_set_modifier (
		auth_test_endpoint (group, "parts", auth_test_parts_handler), HTTP_ROUTE_MODIFIER_MULTI_PART
	);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, auth_test_thread, cerver), 0, NULL);

	auth_test_requests (port);
	auth_test_stop (cerver, port, thread);

}

void http2_tests_auth (void) {

	(void) printf ("Testing HTTP/2 authentication...\n");

	for (size_t idx = 0; idx < AUTH_TEST_LARGE; idx++) auth_test_body[idx] = (char) ('a' + (idx % 23));

	test_auth_model (CERVER_HANDLER_TYPE_THREADS);
	test_auth_model (CERVER_HANDLER_TYPE_EVENTS);

	(void) printf ("Done!\n");

}
