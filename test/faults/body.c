#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/http/core/body.h"

#include "../body.h"
#include "../test.h"
#include "body.h"
#include "faults.h"

// the bodies that a handler takes by pieces without memory for what waits of them: the request ends and says why

#define FAULTS_BODY_PORT					((1 << 14) + (1 << 9) + (1 << 7))

#define FAULTS_BODY_RETRIES					(1 << 10)
#define FAULTS_BODY_RESPONSE_SIZE			(1 << 10)
#define FAULTS_BODY_TIMEOUT					20

// what the loop needs to be waiting for the client again
#define FAULTS_BODY_PAUSE					50

static const char *faults_body_head = {
	"POST /body/take HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
};

static int faults_body_connect (const u16 port) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	int fd = -1;
	for (unsigned int idx = 0; (fd < 0) && (idx < FAULTS_BODY_RETRIES); idx++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check (fd >= 0, "socket () failed");

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;

			(void) poll (NULL, 0, 1);
		}
	}

	test_check (fd >= 0, "the cerver did not listen");

	const struct timeval timeout = { FAULTS_BODY_TIMEOUT, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (struct timeval));

	return fd;

}

static void faults_body_send (const int fd, const char *text) {

	test_check (send (fd, text, strlen (text), MSG_NOSIGNAL) == (ssize_t) strlen (text), NULL);

}

// reads until the connection ends, that is what follows a body that did not end
static void faults_body_expect (const int fd, const char *expected) {

	char response[FAULTS_BODY_RESPONSE_SIZE] = { 0 };
	size_t used = 0;
	ssize_t bytes = 1;

	(void) shutdown (fd, SHUT_WR);

	while ((bytes > 0) && (used < (FAULTS_BODY_RESPONSE_SIZE - 1))) {
		bytes = recv (fd, response + used, FAULTS_BODY_RESPONSE_SIZE - 1 - used, 0);
		if (bytes > 0) used += (size_t) bytes;
	}

	const char *text = response;
	test_check (strstr (text, expected) != NULL, text);

	(void) close (fd);

}

// the thread that waits for the body has no buffer for it
static void test_faults_body_reader (void) {

	BodyOptions options = body_options ();
	options.in_pool = true;
	BodyServer *server = body_server_create (FAULTS_BODY_PORT, &options);
	body_server_run (server);

	body_counters_reset (BODY_MODE_READ);

	const int fd = faults_body_connect (server->port);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm (FAULTS_FUNCTION_MALLOC, false, HTTP_BODY_READER_SIZE);

	faults_body_send (fd, faults_body_head);
	(void) test_wait_counter (&body_handled, 1, TEST_WAIT_SECONDS);
	faults_body_send (fd, "5\r\nhello\r\n");

	const unsigned int seconds = TEST_WAIT_SECONDS;
	test_check_unsigned_eq (test_wait_counter (&body_after, 1, seconds), 1, NULL);

	faults_disarm (FAULTS_FUNCTION_MALLOC);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, NULL);

	test_check_int_eq (__atomic_load_n (&body_read_error, __ATOMIC_SEQ_CST), ENOMEM, NULL);

	faults_body_expect (fd, "Error 0 ");

	body_server_stop (server);

}

// the bytes that follow a piece that paused the body can not be kept
static void test_faults_body_pending (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = body_server_create (FAULTS_BODY_PORT + 1, &options);
	body_server_run (server);

	body_counters_reset (BODY_MODE_HOLD_KEEP);

	const int fd = faults_body_connect (server->port);

	faults_body_send (fd, faults_body_head);
	(void) test_wait_counter (&body_handled, 1, TEST_WAIT_SECONDS);
	(void) poll (NULL, 0, FAULTS_BODY_PAUSE);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC) + faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_MALLOC, false, FAULTS_ANY_SIZE);
	faults_arm (FAULTS_FUNCTION_REALLOC, false, FAULTS_ANY_SIZE);

	faults_body_send (fd, "5\r\nhello\r\n5\r\nagain\r\n");

	test_check_unsigned_eq (test_wait_counter (&body_finals, 1, TEST_WAIT_SECONDS), 1, NULL);

	faults_disarm (FAULTS_FUNCTION_MALLOC);
	faults_disarm (FAULTS_FUNCTION_REALLOC);
	test_check_true (
		(faults_triggered (FAULTS_FUNCTION_MALLOC) + faults_triggered (FAULTS_FUNCTION_REALLOC)) > triggered
	);

	body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 1);

	// with memory again
	CerverHttpContext *context = body_wait_context ();
	body_answer (context, "Canceled", 0, 0);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

	faults_body_expect (fd, "Canceled 0 ");

	body_server_stop (server);

}

// the request that follows a body is lost without memory to keep it: its connection ends with the response
static void test_faults_body_next (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = body_server_create (FAULTS_BODY_PORT + 2, &options);
	body_server_run (server);

	body_counters_reset (BODY_MODE_KEEP);

	const int fd = faults_body_connect (server->port);

	faults_body_send (fd, faults_body_head);
	(void) test_wait_counter (&body_handled, 1, TEST_WAIT_SECONDS);
	(void) poll (NULL, 0, FAULTS_BODY_PAUSE);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC) + faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_MALLOC, false, FAULTS_ANY_SIZE);
	faults_arm (FAULTS_FUNCTION_REALLOC, false, FAULTS_ANY_SIZE);

	faults_body_send (fd, "5\r\nhello\r\n0\r\n\r\nGET /body/ping HTTP/1.1\r\nHost: localhost\r\n\r\n");

	test_check_unsigned_eq (test_wait_counter (&body_finals, 1, TEST_WAIT_SECONDS), 1, NULL);
	// the loop keeps what follows after the last event
	(void) poll (NULL, 0, FAULTS_BODY_PAUSE);

	faults_disarm (FAULTS_FUNCTION_MALLOC);
	faults_disarm (FAULTS_FUNCTION_REALLOC);
	test_check_true (
		(faults_triggered (FAULTS_FUNCTION_MALLOC) + faults_triggered (FAULTS_FUNCTION_REALLOC)) > triggered
	);

	body_check_finals (CERVER_HTTP_BODY_EVENT_END, 1);

	CerverHttpContext *context = body_wait_context ();
	body_answer (context, "End", 0, 0);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

	// its client does not close it
	char response[FAULTS_BODY_RESPONSE_SIZE] = { 0 };
	size_t used = 0;
	ssize_t bytes = 1;
	while (bytes > 0) {
		bytes = recv (fd, response + used, FAULTS_BODY_RESPONSE_SIZE - 1 - used, 0);
		if (bytes > 0) used += (size_t) bytes;
	}
	const char *text = response;
	test_check (strstr (text, "End 0 ") != NULL, text);
	test_check_int_eq ((int) bytes, 0, "the connection was kept without its next request");
	(void) close (fd);

	body_server_stop (server);

}

void faults_tests_body (void) {

	(void) printf ("\nTesting BODY faults...\n");

	test_run (test_faults_body_reader);
	test_run (test_faults_body_next);
	test_run (test_faults_body_pending);

	(void) printf ("Done!\n");

}
