#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../../answer.h"
#include "../../test.h"

#include "gateway.h"

// what a gateway needs from a deferred response of HTTP/1.1, with raw sockets

#define ANSWERS_PORT_BASE					((1 << 14) + (1 << 10) + (1 << 9))

#define ANSWERS_ALARM						120

#define ANSWERS_CONNECT_RETRIES				(1 << 10)
#define ANSWERS_RECEIVE_TIMEOUT				30
#define ANSWERS_RECEIVE_BUFFER				(1 << 14)

#define ANSWERS_SIZE						(1 << 12)

// what a slow client waits before it reads
#define ANSWERS_SLOW_START					200000

static u16 answers_port = ANSWERS_PORT_BASE;

static const char *answers_get = { "GET /answer/one HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static const char *answers_get_old = { "GET /answer/one HTTP/1.0\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n" };
static const char *answers_head = { "HEAD /answer/one HTTP/1.1\r\nHost: localhost\r\n\r\n" };

// the bytes of a failure are printed: they are an array in the tests
static void answers_check (const bool expected, const char *bytes) {

	test_check (expected, bytes);

}

static AnswerServer *answers_start (const unsigned int request_timeout) {

	return answer_server_start (answers_port++, false, request_timeout);

}

static int answers_connect (const AnswerServer *server, const int receive_buffer) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (server->port);
	(void) inet_pton (AF_INET, TEST_DEFAULT_ADDRESS, &address.sin_addr);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	int fd = -1;
	for (unsigned int idx = 0; (idx < ANSWERS_CONNECT_RETRIES) && (fd < 0); idx++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check (fd > -1, "socket () failed");

		if (receive_buffer) (void) setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof (int));

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;

			(void) nanosleep (&interval, NULL);
		}
	}

	test_check (fd > -1, "failed to connect to the test cerver");

	const struct timeval timeout = { ANSWERS_RECEIVE_TIMEOUT, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (struct timeval));

	return fd;

}

static void answers_send (const int fd, const char *request) {

	test_check_int_eq ((int) send (fd, request, strlen (request), MSG_NOSIGNAL), (int) strlen (request), NULL);

}

// the head of a response, a byte at a time so what follows it stays in the socket
static void answers_read_head (const int fd, char *head) {

	size_t used = 0;
	bool ended = false;
	while (!ended) {
		test_check_true (used < (ANSWERS_SIZE - 1));
		test_check_int_eq ((int) recv (fd, head + used, 1, 0), 1, "the head is not complete");

		used += 1;
		head[used] = '\0';
		ended = strstr (head, "\r\n\r\n") != NULL;
	}

}

// the bytes until the connection ends, or until there are some of them
static size_t answers_read (const int fd, char *bytes, const size_t length) {

	size_t used = 0;
	ssize_t received = 1;
	while ((received > 0) && (used < length)) {
		received = recv (fd, bytes + used, length - used, 0);
		if (received > 0) used += (size_t) received;
		else test_check ((received == 0) || (errno == ECONNRESET), "the connection did not end");
	}

	return used;

}

static void answers_check_head (const char *head, const char *length) {

	char expected[64] = { 0 };
	(void) snprintf (expected, sizeof (expected), "Content-Length: %s\r\n", length);

	test_check (!strncmp (head, "HTTP/1.1 200", 12), head);
	test_check (strstr (head, expected) != NULL, head);
	test_check (strstr (head, "Transfer-Encoding") == NULL, head);

}

// a body with its length keeps the connection, also the one of a client of HTTP/1.0
static void answers_test_exact (void) {

	AnswerServer *server = answers_start (0);

	const char *requests[] = { answers_get, answers_get_old, answers_head };

	for (unsigned int idx = 0; idx < (sizeof (requests) / sizeof (requests[0])); idx++) {
		const bool is_head = (requests[idx] == answers_head);

		const int fd = answers_connect (server, 0);

		for (unsigned int count = 0; count < 3; count++) {
			const bool empty = (count == 1);
			answer_reset (empty ? ANSWER_MODE_EMPTY : ANSWER_MODE_EXACT);

			char head[ANSWERS_SIZE] = { 0 };
			answers_send (fd, requests[idx]);
			answers_read_head (fd, head);
			answers_check_head (head, empty ? "0" : "5");

			if (!is_head && !empty) {
				char body[ANSWER_LENGTH + 1] = { 0 };
				test_check_unsigned_eq (answers_read (fd, body, ANSWER_LENGTH), ANSWER_LENGTH, NULL);
				test_check_str_eq (body, ANSWER_TEXT, NULL);
			}

			answer_check_after (1);
		}

		(void) close (fd);
	}

	answer_server_stop (server);

}

// a body with another length is cut: its client has less bytes than the ones that its head said, and the end
static void answers_test_mismatch (void) {

	static const AnswerMode modes[] = { ANSWER_MODE_SHORT, ANSWER_MODE_OPEN, ANSWER_MODE_LONGER };

	AnswerServer *server = answers_start (0);

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		answer_reset (modes[idx]);

		const int fd = answers_connect (server, 0);

		char head[ANSWERS_SIZE] = { 0 };
		answers_send (fd, answers_get);
		answers_read_head (fd, head);
		answers_check_head (head, "5");

		char body[ANSWERS_SIZE] = { 0 };
		answers_check (answers_read (fd, body, sizeof (body)) == 2, body);

		(void) close (fd);

		// the ones of a HEAD keep their connection
		answer_reset (modes[idx]);

		const int other = answers_connect (server, 0);
		for (unsigned int count = 0; count < 2; count++) {
			answers_send (other, answers_head);
			answers_read_head (other, head);
			answers_check_head (head, "5");
		}
		(void) close (other);

		answer_check_after (2);
	}

	answer_server_stop (server);

}

// a client that reads slowly never makes the output grow over the high mark
static void answers_test_low (void) {

	AnswerServer *server = answers_start (0);

	answer_reset (ANSWER_MODE_LOW);

	const int fd = answers_connect (server, ANSWERS_RECEIVE_BUFFER);

	char head[ANSWERS_SIZE] = { 0 };
	answers_send (fd, answers_get);
	answers_read_head (fd, head);

	(void) usleep (ANSWERS_SLOW_START);

	char *body = (char *) malloc (ANSWER_LONG);
	test_check_ptr (body);
	test_check_unsigned_eq (answers_read (fd, body, ANSWER_LONG), ANSWER_LONG, NULL);
	free (body);

	answer_check_after (1);

	(void) close (fd);

	answer_server_stop (server);

	(void) printf ("\t\tlow %u times, at most %zu bytes waiting\n", answer_low, answer_waiting);
	test_check_true (answer_low > 0);
	test_check_true (answer_waiting <= (ANSWER_HIGH + ANSWER_PIECE + ANSWERS_SIZE));
	test_check_unsigned_eq (answer_gone, 0, NULL);

}

// a client that leaves in the middle of a long response is told once
static void answers_test_gone (void) {

	AnswerServer *server = answers_start (0);

	answer_reset (ANSWER_MODE_LOW);

	const int fd = answers_connect (server, ANSWERS_RECEIVE_BUFFER);

	char head[ANSWERS_SIZE] = { 0 };
	answers_send (fd, answers_get);
	answers_read_head (fd, head);
	(void) close (fd);

	answer_check_gone ();

	answer_server_stop (server);

}

// nobody completes the request in its time: with a head its connection is cut, and without one it has a 503
static void answers_test_expired (void) {

	static const AnswerMode modes[] = { ANSWER_MODE_WAIT, ANSWER_MODE_SILENT };

	AnswerServer *server = answers_start (test_milliseconds (ANSWER_SHORT_TIMEOUT));

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		answer_reset (modes[idx]);

		const int fd = answers_connect (server, 0);

		char response[ANSWERS_SIZE] = { 0 };
		answers_send (fd, answers_get);
		(void) answers_read (fd, response, sizeof (response) - 1);

		answers_check (!strncmp (response, (modes[idx] == ANSWER_MODE_WAIT) ? "HTTP/1.1 200" : "HTTP/1.1 503", 12), response);
		answers_check (strstr (response, "\r\n0\r\n") == NULL, response);

		answer_check_gone ();

		(void) close (fd);
	}

	answer_server_stop (server);

}

// a response that moves is longer than the request timeout, and one that does not ask for it is cut
static void answers_test_progress (void) {

	AnswerServer *server = answers_start (test_milliseconds (ANSWER_SHORT_TIMEOUT));

	for (unsigned int idx = 0; idx < 2; idx++) {
		const bool moves = !idx;
		answer_reset (moves ? ANSWER_MODE_SLOW : ANSWER_MODE_SLOW_WHOLE);

		const int fd = answers_connect (server, 0);

		char response[ANSWERS_SIZE] = { 0 };
		answers_send (fd, answers_get);

		size_t used = 0;
		bool ended = false;
		ssize_t received = 1;
		while (!ended && (received > 0)) {
			received = recv (fd, response + used, sizeof (response) - used - 1, 0);
			if (received > 0) used += (size_t) received;
			ended = strstr (response, "\r\n0\r\n\r\n") != NULL;
		}

		answers_check (ended == moves, response);

		answer_check_after (1);

		(void) close (fd);
	}

	answer_server_stop (server);

}

// the cerver stops with a response that nobody completes
static void answers_test_stop (void) {

	AnswerServer *server = answers_start (0);

	answer_reset (ANSWER_MODE_WAIT);

	const int fd = answers_connect (server, 0);

	char head[ANSWERS_SIZE] = { 0 };
	answers_send (fd, answers_get);
	answers_read_head (fd, head);

	answer_server_stop (server);

	test_check_unsigned_eq (answer_gone, 1, NULL);
	test_check_unsigned_eq (answer_after, 1, NULL);

	(void) close (fd);

}

void http_tests_gateway_answers (void) {

	(void) printf ("\twhat a response needs...\n");

	(void) signal (SIGPIPE, SIG_IGN);
	(void) alarm (ANSWERS_ALARM * test_time_scale ());

	test_run (answers_test_exact);
	test_run (answers_test_mismatch);
	test_run (answers_test_low);
	test_run (answers_test_gone);
	test_run (answers_test_expired);
	test_run (answers_test_progress);
	test_run (answers_test_stop);

	(void) alarm (0);

}
