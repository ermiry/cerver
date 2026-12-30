#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/events.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "cerver/http/events/internal.h"

#include "../test.h"
#include "../websockets/raw.h"
#include "events.h"
#include "faults.h"

// the live events with each one of their allocations failing, one in each run, in a cerver that runs: the client gets
// what it asked for or its stream ends, so it connects again, and nothing of the stream is left

#define FAULTS_EVENTS_PORT				7481
#define FAULTS_EVENTS_CHANNEL			"faults"
#define FAULTS_EVENTS_REQUEST			"GET /listen HTTP/1.1\r\nHost: localhost\r\nLast-Event-ID: 5\r\n\r\n"

#define FAULTS_EVENTS_RESPONSE_SIZE		(1 << 12)
#define FAULTS_EVENTS_SECONDS			8
#define FAULTS_EVENTS_ATTEMPTS			(1 << 12)
#define FAULTS_EVENTS_INTERVAL			1000

// a run never reaches this many allocations
#define FAULTS_EVENTS_MAX				(1 << 8)

static const FaultsFunction faults_events_allocators[] = {
	FAULTS_FUNCTION_MALLOC, FAULTS_FUNCTION_CALLOC, FAULTS_FUNCTION_REALLOC
};

#define FAULTS_EVENTS_N_ALLOCATORS		(sizeof (faults_events_allocators) / sizeof (faults_events_allocators[0]))

// the handler ended, and what its calls said
static unsigned int faults_events_handled = 0;
static unsigned int faults_events_ready = 0;

static void faults_events_handler (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	const HttpEvent missed = { "missed", "6", "missed", 6 };

	HttpEventStream *stream = http_event_stream_open (receive);
	if (stream) {
		if (
			!http_event_stream_join (stream, FAULTS_EVENTS_CHANNEL)
			&& !http_event_stream_send (stream, &missed) && !http_event_stream_ready (stream)
		) {
			__atomic_store_n (&faults_events_ready, 1, __ATOMIC_SEQ_CST);
		}

		else http_event_stream_close (stream);
	}

	else (void) http_response_json_msg_send (receive, HTTP_STATUS_SERVICE_UNAVAILABLE, "busy");

	test_counter_add (&faults_events_handled);

}

static void *faults_events_server (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

// reads until the connection ends
static void faults_events_read (const int fd, char *response) {

	size_t size = 0;
	ssize_t received = 0;
	while ((size < (FAULTS_EVENTS_RESPONSE_SIZE - 1))
		&& ((received = recv (fd, response + size, FAULTS_EVENTS_RESPONSE_SIZE - 1 - size, 0)) > 0)) size += (size_t) received;

	response[size] = '\0';

	// a stream that was cut can end with a reset
	test_check (!received || (errno == ECONNRESET), "the stream of a failure did not end");

}

// returns true if the allocation after the passed ones was reached
static bool faults_events_failed (HttpCerver *http_cerver, const FaultsFunction function, const unsigned int passed) {

	const HttpEvent live = { "live", "7", "live", 4 };

	const int fd = raw_connect (FAULTS_EVENTS_PORT);
	const struct timeval timeout = { FAULTS_EVENTS_SECONDS, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout));

	const unsigned int handled = __atomic_load_n (&faults_events_handled, __ATOMIC_SEQ_CST);
	__atomic_store_n (&faults_events_ready, 0, __ATOMIC_SEQ_CST);

	const unsigned int before = faults_triggered (function);
	faults_arm_after (function, false, FAULTS_ANY_SIZE, passed);

	(void) send (fd, FAULTS_EVENTS_REQUEST, strlen (FAULTS_EVENTS_REQUEST), MSG_NOSIGNAL);

	// a request that failed before its handler has the response of cerver
	for (unsigned int attempt = 0; attempt < FAULTS_EVENTS_ATTEMPTS; attempt++) {
		if (__atomic_load_n (&faults_events_handled, __ATOMIC_SEQ_CST) != handled) break;
		if (faults_triggered (function) != before) break;
		(void) usleep (FAULTS_EVENTS_INTERVAL);
	}

	unsigned int streams = 0;
	const HttpEventPublish published = http_cerver_events_publish (http_cerver, FAULTS_EVENTS_CHANNEL, &live, &streams);

	faults_disarm (function);
	const bool failed = (faults_triggered (function) != before);

	// the end is not a part of what fails
	(void) usleep (FAULTS_EVENTS_INTERVAL);
	(void) http_cerver_events_close (http_cerver, FAULTS_EVENTS_CHANNEL);

	char response[FAULTS_EVENTS_RESPONSE_SIZE];
	(void) shutdown (fd, SHUT_WR);
	faults_events_read (fd, response);
	(void) close (fd);

	// an event that a stream took is in its response
	if (!failed) {
		test_check_unsigned_eq (published, HTTP_EVENT_PUBLISH_TAKEN, NULL);
		test_check_unsigned_eq (streams, 1, NULL);
		test_check_ptr (strstr (response, "event: missed\nid: 6\ndata: missed\n\n"));
		test_check_ptr (strstr (response, "event: live\nid: 7\ndata: live\n\n"));
	}

	// the live one never comes without the one that the client missed
	const char *first = strstr (response, "event: missed\n");
	const char *second = strstr (response, "event: live\n");
	test_check (!second || (first && (first < second)), "a failure left a hole in the events");

	for (unsigned int attempt = 0; attempt < FAULTS_EVENTS_ATTEMPTS; attempt++) {
		if (!__atomic_load_n (&http_cerver->n_deferred, __ATOMIC_SEQ_CST) && !http_cerver_events_count (http_cerver, FAULTS_EVENTS_CHANNEL)) break;
		(void) usleep (FAULTS_EVENTS_INTERVAL);
	}

	test_check_unsigned_eq (http_cerver_events_count (http_cerver, FAULTS_EVENTS_CHANNEL), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&http_cerver->events->count, __ATOMIC_SEQ_CST), 0, NULL);

	return failed;

}

void faults_tests_events (void) {

	(void) printf ("Testing FAULTS live events...\n");

	Cerver *cerver = cerver_create_web ("faults-events", FAULTS_EVENTS_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, 2);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "listen", faults_events_handler);

	pthread_t server;
	test_check_int_eq (pthread_create (&server, NULL, faults_events_server, cerver), 0, NULL);

	// the first one leaves what the cerver keeps for the next ones
	test_check_false (faults_events_failed (http_cerver, FAULTS_FUNCTION_MALLOC, FAULTS_EVENTS_MAX));

	for (size_t index = 0; index < FAULTS_EVENTS_N_ALLOCATORS; index++) {
		unsigned int passed = 0;
		while (faults_events_failed (http_cerver, faults_events_allocators[index], passed)) passed += 1;

		(void) printf ("\t%u allocations failed\n", passed);
	}

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (server, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	(void) printf ("Done!\n");

}
