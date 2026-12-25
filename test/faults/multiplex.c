#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/events/events.h>
#include <cerver/http/clients/client.h>
#include "cerver/http/clients/internal.h"
#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/method.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "faults.h"
#include "multiplex.h"

// each allocation of the requests of a client of HTTP/2 fails in a run of its own, in any of its threads: every
// request that was sent ends, also without a time limit, and its client is deleted
// its server is in another process, so the allocations that fail are only the ones of the client

#define FAULTS_MULTIPLEX_PORT				7802
#define FAULTS_MULTIPLEX_URL				"http://127.0.0.1:7802/echo"
#define FAULTS_MULTIPLEX_NAME				"faults-multiplex"

// the bodies do not fit in the first window of a stream: they are sent in more than one step
#define FAULTS_MULTIPLEX_BODY_SIZE			((size_t) 100 * 1024)
#define FAULTS_MULTIPLEX_REQUESTS			4

// the most runs of a function, more than the allocations of the path
#define FAULTS_MULTIPLEX_MAX_RUNS			(1 << 10)
#define FAULTS_MULTIPLEX_WAIT				16
#define FAULTS_MULTIPLEX_LOOKS				8000

// a frame without memory ends its session, and the GOAWAY that says it has none either; and no memory at all
static const unsigned int faults_multiplex_times[] = { 1, 2, UINT_MAX };

// a request of the client of a cerver, whose server is a socket of the test: its body needs more memory after the
// first window, when the client is already being deleted
#define FAULTS_MULTIPLEX_CERVER_PORT		7803
#define FAULTS_MULTIPLEX_URL_SIZE			64
#define FAULTS_MULTIPLEX_LONG_SIZE			((size_t) 512 * 1024)
#define FAULTS_MULTIPLEX_WINDOW				(1 << 20)
#define FAULTS_MULTIPLEX_READ_SIZE			(1 << 14)
// the milliseconds without bytes that say that the client waits for a window
#define FAULTS_MULTIPLEX_QUIET				200

static char faults_multiplex_body[FAULTS_MULTIPLEX_BODY_SIZE];

typedef struct FaultsMultiplexResults {

	unsigned int done;
	unsigned int good;

} FaultsMultiplexResults;

static void faults_multiplex_echo (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, FAULTS_MULTIPLEX_NAME, strlen (FAULTS_MULTIPLEX_NAME));

}

static void faults_multiplex_server (void) {

	Cerver *cerver = cerver_create_web (
		FAULTS_MULTIPLEX_NAME, FAULTS_MULTIPLEX_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	test_check_ptr (cerver);
	cerver_set_reusable_address_flags (cerver, true);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "/");
	test_check_ptr (cerver_http_group_post (group, "echo", faults_multiplex_echo));

	(void) cerver_start (cerver);

	// its process is ended by the test
	_exit (EXIT_FAILURE);

}

static void faults_multiplex_handler (const CerverHttpClientResponse *response, void *results_ptr) {

	FaultsMultiplexResults *results = (FaultsMultiplexResults *) results_ptr;

	if (cerver_http_client_response_error (response) == CERVER_HTTP_CLIENT_ERROR_NONE) {
		test_counter_add (&results->good);
	}

	test_counter_add (&results->done);

}

static bool faults_multiplex_send (CerverHttpClient *client, FaultsMultiplexResults *results) {

	bool sent = false;

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, REQUEST_METHOD_POST, FAULTS_MULTIPLEX_URL
	);

	if (request) {
		(void) cerver_http_client_request_set_body (
			request, "text/plain", faults_multiplex_body, FAULTS_MULTIPLEX_BODY_SIZE
		);

		sent = !cerver_http_client_request_send (request, faults_multiplex_handler, results);
	}

	return sent;

}

// returns the requests that got their response
static unsigned int faults_multiplex_run (void) {

	FaultsMultiplexResults results = { 0, 0 };

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_EPOLL);
	if (client) {
		cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
		cerver_http_client_set_request_timeout (client, 0);

		unsigned int sent = 0;
		for (unsigned int idx = 0; idx < FAULTS_MULTIPLEX_REQUESTS; idx++) {
			if (faults_multiplex_send (client, &results)) sent += 1;
		}

		test_check_unsigned_eq (
			test_wait_counter (&results.done, sent, FAULTS_MULTIPLEX_WAIT * test_time_scale ()), sent,
			"a request did not end"
		);

		cerver_http_client_delete (client);
	}

	return __atomic_load_n (&results.good, __ATOMIC_SEQ_CST);

}

// each call of the function fails in its own run, with the ones that follow it, until a run has no call left to fail
static unsigned int faults_multiplex_sweep (const FaultsFunction function, const unsigned int times) {

	unsigned int runs = 0;

	bool failed = true;
	while (failed && (runs < FAULTS_MULTIPLEX_MAX_RUNS)) {
		const unsigned int triggered = faults_triggered (function);

		faults_arm_times (function, false, FAULTS_ANY_SIZE, runs, times);
		(void) faults_multiplex_run ();
		faults_disarm (function);

		failed = (faults_triggered (function) != triggered);
		if (failed) runs += 1;
	}

	test_check (runs < FAULTS_MULTIPLEX_MAX_RUNS, "the sweep did not end");

	// the next client works
	test_check_unsigned_eq (faults_multiplex_run (), FAULTS_MULTIPLEX_REQUESTS, NULL);

	return runs;

}

static void *faults_multiplex_cerver_run (void *cerver_ptr) {

	test_check_start (cerver_start ((Cerver *) cerver_ptr));

	return NULL;

}

static void *faults_multiplex_delete_run (void *client_ptr) {

	cerver_http_client_delete ((CerverHttpClient *) client_ptr);

	return NULL;

}

static int faults_multiplex_listen (char *url) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	socklen_t length = sizeof (address);

	const int listener = socket (AF_INET, SOCK_STREAM, 0);
	test_check (!bind (listener, (struct sockaddr *) &address, length), "the server did not bind");
	test_check (!listen (listener, 1), "the server did not listen");
	test_check (!getsockname (listener, (struct sockaddr *) &address, &length), "the server has no port");

	(void) snprintf (
		url, FAULTS_MULTIPLEX_URL_SIZE, "http://127.0.0.1:%u/", (unsigned int) ntohs (address.sin_port)
	);

	return listener;

}

// reads until the client sends nothing more, or it closes
static size_t faults_multiplex_read (const int fd) {

	char bytes[FAULTS_MULTIPLEX_READ_SIZE];
	struct pollfd poll_fd = { .fd = fd, .events = POLLIN, .revents = 0 };

	size_t total = 0;

	bool reading = true;
	while (reading && (poll (&poll_fd, 1, (int) test_milliseconds (FAULTS_MULTIPLEX_QUIET)) > 0)) {
		const ssize_t length = recv (fd, bytes, sizeof (bytes), 0);

		reading = (length > 0);
		if (reading) total += (size_t) length;
	}

	return total;

}

static u8 *faults_multiplex_frame (
	u8 *output, const Http2FrameType type, const u8 flags, const u32 stream_id, const u32 length
) {

	const Http2Frame frame = { .length = length, .type = (u8) type, .flags = flags, .stream_id = stream_id };
	http2_frame_header_write (output, &frame);

	return output + HTTP2_FRAME_HEADER_SIZE;

}

// its SETTINGS, and the ACK of the ones of the client
static void faults_multiplex_settings (const int fd) {

	u8 bytes[HTTP2_FRAME_HEADER_SIZE * 2] = { 0 };

	u8 *output = faults_multiplex_frame (bytes, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, 0);
	(void) faults_multiplex_frame (output, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, 0);

	test_check (send (fd, bytes, sizeof (bytes), MSG_NOSIGNAL) == (ssize_t) sizeof (bytes), NULL);

}

// the windows of the connection and of its first stream, at once
static void faults_multiplex_windows (const int fd) {

	u8 bytes[(HTTP2_FRAME_HEADER_SIZE + HTTP2_FRAME_WORD_SIZE) * 2] = { 0 };

	u8 *output = bytes;
	for (u32 stream_id = 0; stream_id < 2; stream_id++) {
		output = faults_multiplex_frame (output, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, stream_id, HTTP2_FRAME_WORD_SIZE);
		http2_frame_word_write (output, FAULTS_MULTIPLEX_WINDOW);
		output += HTTP2_FRAME_WORD_SIZE;
	}

	test_check (send (fd, bytes, sizeof (bytes), MSG_NOSIGNAL) == (ssize_t) sizeof (bytes), NULL);

}

static void faults_multiplex_long_handler (const CerverHttpClientResponse *response, void *error_ptr) {

	__atomic_store_n (
		(unsigned int *) error_ptr, (unsigned int) cerver_http_client_response_error (response), __ATOMIC_SEQ_CST
	);

}

// sends the request once the loops of the cerver take it
static void faults_multiplex_long_send (CerverHttpClient *client, const char *url, unsigned int *error) {

	char *body = (char *) calloc (1, FAULTS_MULTIPLEX_LONG_SIZE);
	test_check_ptr (body);

	bool sent = false;
	for (unsigned int idx = 0; !sent && (idx < FAULTS_MULTIPLEX_LOOKS); idx++) {
		CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, url);
		test_check_ptr (request);
		test_check_unsigned_eq (
			cerver_http_client_request_set_body (request, "text/plain", body, FAULTS_MULTIPLEX_LONG_SIZE), 0, NULL
		);

		sent = !cerver_http_client_request_send (request, faults_multiplex_long_handler, error);
		if (!sent) (void) poll (NULL, 0, 1);
	}

	free (body);

	test_check (sent, "the request was not sent");

}

// a request ends without memory when its client is being deleted: it is told before its connection is closed
static void faults_multiplex_deleted (void) {

	char url[FAULTS_MULTIPLEX_URL_SIZE] = { 0 };
	const int listener = faults_multiplex_listen (url);

	Cerver *cerver = cerver_create_web (
		FAULTS_MULTIPLEX_NAME, FAULTS_MULTIPLEX_CERVER_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	test_check_ptr (cerver);
	cerver_set_reusable_address_flags (cerver, true);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	cerver_http_set_not_found_handler (http_cerver);

	CerverHttpClient *client = cerver_http_client_create (http_cerver);
	test_check_ptr (client);
	cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	cerver_http_client_set_request_timeout (client, 0);

	pthread_t cerver_thread;
	test_check_int_eq (pthread_create (&cerver_thread, NULL, faults_multiplex_cerver_run, cerver), 0, NULL);

	unsigned int error = CERVER_HTTP_CLIENT_ERROR_NONE;
	faults_multiplex_long_send (client, url, &error);

	const int fd = accept (listener, NULL, NULL);
	test_check (fd >= 0, "the client did not connect");

	faults_multiplex_settings (fd);
	test_check (faults_multiplex_read (fd) >= HTTP2_MAX_INITIAL_WINDOW_SIZE, "the first window was not used");

	pthread_t delete_thread;
	test_check_int_eq (pthread_create (&delete_thread, NULL, faults_multiplex_delete_run, client), 0, NULL);
	while (!__atomic_load_n (&client->deleting, __ATOMIC_SEQ_CST)) (void) poll (NULL, 0, 1);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm_times (FAULTS_FUNCTION_REALLOC, false, FAULTS_ANY_SIZE, 0, UINT_MAX);

	faults_multiplex_windows (fd);

	const double deadline = test_wait_now () + (double) (FAULTS_MULTIPLEX_WAIT * test_time_scale ());
	while (!__atomic_load_n (&error, __ATOMIC_SEQ_CST) && (test_wait_now () < deadline)) (void) poll (NULL, 0, 1);

	faults_disarm (FAULTS_FUNCTION_REALLOC);

	test_check (faults_triggered (FAULTS_FUNCTION_REALLOC) > triggered, "the body had its memory");
	test_check_unsigned_eq (
		__atomic_load_n (&error, __ATOMIC_SEQ_CST), CERVER_HTTP_CLIENT_ERROR_MEMORY, "the request did not end"
	);

	(void) faults_multiplex_read (fd);
	(void) close (fd);
	(void) close (listener);

	(void) pthread_join (delete_thread, NULL);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	(void) pthread_join (cerver_thread, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static void faults_multiplex_wait_server (void) {

	unsigned int good = 0;

	for (unsigned int idx = 0; (idx < FAULTS_MULTIPLEX_LOOKS) && (good < FAULTS_MULTIPLEX_REQUESTS); idx++) {
		good = faults_multiplex_run ();
		if (good < FAULTS_MULTIPLEX_REQUESTS) (void) poll (NULL, 0, 1);
	}

	test_check_unsigned_eq (good, FAULTS_MULTIPLEX_REQUESTS, "the server does not answer");

}

// it is the first test of its process: the one of the server is created without other threads
void faults_tests_multiplex (void) {

	(void) printf ("Testing FAULTS multiplex...\n");

	(void) memset (faults_multiplex_body, 'b', FAULTS_MULTIPLEX_BODY_SIZE);

	const pid_t server = fork ();
	test_check (server >= 0, "fork () failed");
	if (!server) faults_multiplex_server ();

	faults_multiplex_wait_server ();

	for (unsigned int idx = 0; idx < (sizeof (faults_multiplex_times) / sizeof (faults_multiplex_times[0])); idx++) {
		const unsigned int times = faults_multiplex_times[idx];

		const unsigned int mallocs = faults_multiplex_sweep (FAULTS_FUNCTION_MALLOC, times);
		const unsigned int callocs = faults_multiplex_sweep (FAULTS_FUNCTION_CALLOC, times);
		const unsigned int reallocs = faults_multiplex_sweep (FAULTS_FUNCTION_REALLOC, times);

		(void) printf (
			"\trequests, up to %u failures: %u malloc, %u calloc and %u realloc failed\n",
			times, mallocs, callocs, reallocs
		);

		test_check (reallocs > 0, "the path made no buffer");
	}

	faults_multiplex_deleted ();

	(void) kill (server, SIGKILL);
	(void) waitpid (server, NULL, 0);

	(void) printf ("Done!\n");

}
