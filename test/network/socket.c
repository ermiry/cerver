#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerver/network/network.h>
#include <cerver/network/socket.h>

#include "../test.h"
#include "network.h"

// more than any socket buffer of a socketpair
#define SOCKET_TEST_LARGE_SIZE				(1 << 23)

#define SOCKET_TEST_TIMEOUT					8
#define SOCKET_TEST_SHORT_TIMEOUT			1

// the milliseconds that a deadline can end earlier than its secs
#define SOCKET_TEST_TIMEOUT_TOLERANCE		16

// the milliseconds that a send can end after its deadline, also under valgrind
#define SOCKET_TEST_DEADLINE_TOLERANCE		512

// the SO_SNDTIMEO of a blocking socket, longer than the deadlines of its sends
#define SOCKET_TEST_BLOCKING_TIMEOUT		4

#define SOCKET_TEST_SHARED_DEADLINE			300

// the reader waits before reading, so the writer finds a full socket
#define SOCKET_TEST_READER_DELAY			(1L << 26)
#define SOCKET_TEST_READ_BUFFER_SIZE		(1 << 16)

#define SOCKET_TEST_PARTS					3

// the milliseconds of the limit of the sends of a thread
#define SOCKET_TEST_LIMIT					100
#define SOCKET_TEST_LONG_LIMIT				(1 << 20)
#define SOCKET_TEST_LIMIT_SENDS				64
// longer than the delay of a reader that is slow, and less than what the socket takes to have room again
#define SOCKET_TEST_FILE_LIMIT				500
// the wait for space, and the last sendfile () of a blocking socket, with room for a machine that is busy
#define SOCKET_TEST_FILE_LIMIT_WAITS		8
#define SOCKET_TEST_LIMIT_FILE_SIZE			(1 << 19)
#define SOCKET_TEST_SLOW_READ				(1 << 14)
#define SOCKET_TEST_LONG_TIMEOUT			64
// less than what a send lets the others go first
#define SOCKET_TEST_TURN_NANOSECONDS		100000000
// the milliseconds, less than the longest wait for a turn
#define SOCKET_TEST_TURN_STOPPED			500
#define SOCKET_TEST_STOP_TIMEOUT			2

#define SOCKET_TEST_FILE_TEMPLATE			"/tmp/cerver-socket-XXXXXX"
#define SOCKET_TEST_FILE_PATH_SIZE			64
#define SOCKET_TEST_FILE_SIZE				(1 << 20)
#define SOCKET_TEST_FILE_EXTRA				1

#define SOCKET_TEST_PATTERN_MODULE			251

// a TCP connection in the loopback whose reader never reads, with a small receive buffer,
// where sendfile () blocks longer than the SO_SNDTIMEO of the socket
#define SOCKET_TEST_TCP_ADDRESS				"127.0.0.1"
#define SOCKET_TEST_TCP_BACKLOG				1
#define SOCKET_TEST_TCP_RECEIVE_BUFFER		(1 << 12)
#define SOCKET_TEST_TCP_FILE_SIZE			(1 << 24)
#define SOCKET_TEST_TCP_DEADLINE			500

// the milliseconds that a file to a TCP socket can end after its deadline
#define SOCKET_TEST_TCP_TOLERANCE			256

// the seconds that the close of a socket with data to send waits, and when it is already in it
#define SOCKET_TEST_LINGER					2
#define SOCKET_TEST_LINGER_DELAY			(1L << 28)
#define SOCKET_TEST_LINGER_TOLERANCE		512

typedef struct SocketTestReader {

	int fd;

	char *data;
	size_t expected;
	size_t received;

} SocketTestReader;

static unsigned char socket_test_pattern (const size_t index) {

	return (unsigned char) (index % SOCKET_TEST_PATTERN_MODULE);

}

static char *socket_test_buffer_create (const size_t size) {

	char *buffer = (char *) malloc (size);
	test_check_ptr (buffer);

	for (size_t i = 0; i < size; i++) buffer[i] = (char) socket_test_pattern (i);

	return buffer;

}

static void socket_test_pair (int fds[2]) {

	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	// the writer is non blocking, like the connections of a cerver
	test_check_true (sock_set_blocking (fds[0], false));

}

static void socket_test_sleep (const long nanoseconds) {

	struct timespec interval = { 0, nanoseconds };
	(void) nanosleep (&interval, NULL);

}

// reads every byte that the writer sends after a delay
static void *socket_test_reader (void *reader_ptr) {

	SocketTestReader *reader = (SocketTestReader *) reader_ptr;

	socket_test_sleep (SOCKET_TEST_READER_DELAY);

	char buffer[SOCKET_TEST_READ_BUFFER_SIZE];
	while (reader->received < reader->expected) {
		const ssize_t result = recv (reader->fd, buffer, sizeof (buffer), 0);
		if (result <= 0) break;

		(void) memcpy (reader->data + reader->received, buffer, (size_t) result);
		reader->received += (size_t) result;
	}

	return NULL;

}

static void socket_test_reader_start (
	pthread_t *thread, SocketTestReader *reader,
	const int fd, const size_t expected
) {

	reader->fd = fd;
	reader->data = (char *) malloc (expected);
	test_check_ptr (reader->data);
	reader->expected = expected;
	reader->received = 0;

	test_check_int_eq (pthread_create (thread, NULL, socket_test_reader, reader), 0, NULL);

}

static void socket_test_reader_check (
	pthread_t thread, SocketTestReader *reader, const char *expected
) {

	(void) pthread_join (thread, NULL);

	test_check_unsigned_eq ((unsigned int) reader->received, (unsigned int) reader->expected, NULL);
	test_check_int_eq (memcmp (reader->data, expected, reader->expected), 0, NULL);

	free (reader->data);

}

static int socket_test_file_create (char *path, const char *buffer, const size_t size);

static void test_socket_deadline (void) {

	struct timespec deadline = { 0, 0 };
	socket_deadline_create (&deadline, SOCKET_TEST_TIMEOUT);

	const int remaining = socket_deadline_remaining (&deadline);
	test_check (remaining > 0, NULL);
	test_check (remaining <= (SOCKET_TEST_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND), NULL);

	struct timespec expired = { 0, 0 };
	test_check_int_eq (socket_deadline_remaining (&expired), 0, NULL);

	// 0 uses the default send timeout
	socket_deadline_create (&deadline, 0);
	test_check (socket_deadline_remaining (&deadline) > (SOCKET_TEST_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND), NULL);

	socket_deadline_create_milliseconds (&deadline, SOCKET_TEST_SHARED_DEADLINE);
	const int milliseconds = socket_deadline_remaining (&deadline);
	test_check (milliseconds > 0, NULL);
	test_check (milliseconds <= SOCKET_TEST_SHARED_DEADLINE, NULL);
	test_check (deadline.tv_nsec < SOCKET_NANOSECONDS_PER_SECOND, NULL);

	socket_deadline_create_milliseconds (&deadline, 0);
	test_check (socket_deadline_remaining (&deadline) > (SOCKET_TEST_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND), NULL);

}

static long long socket_test_elapsed (const struct timespec *start) {

	struct timespec end = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &end);

	return ((long long) (end.tv_sec - start->tv_sec) * SOCKET_MILLISECONDS_PER_SECOND)
		+ ((end.tv_nsec - start->tv_nsec) / SOCKET_NANOSECONDS_PER_MILLISECOND);

}

// a blocking writer, like the accepted sockets of a cerver with a send timeout,
// with an SO_SNDTIMEO longer than the deadlines of the tests
static void socket_test_blocking_pair (int fds[2]) {

	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);
	test_check_int_eq (sock_set_send_timeout (fds[0], SOCKET_TEST_BLOCKING_TIMEOUT), 0, NULL);

}

// the deadline is the limit of the send, not the SO_SNDTIMEO of the blocking socket
static void test_socket_send_blocking_timeout (void) {

	int fds[2];
	socket_test_blocking_pair (fds);

	Socket *socket = socket_create (fds[0]);
	char *buffer = socket_test_buffer_create (SOCKET_TEST_LARGE_SIZE);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	size_t sent = 0;
	int error = 0;
	test_check_unsigned_eq (
		socket_send_buffer (socket, buffer, SOCKET_TEST_LARGE_SIZE, 0, SOCKET_TEST_SHORT_TIMEOUT, &sent, &error),
		1, NULL
	);

	const long long elapsed = socket_test_elapsed (&start);

	test_check_int_eq (error, EAGAIN, NULL);
	test_check (sent < SOCKET_TEST_LARGE_SIZE, NULL);
	test_check (
		elapsed <= ((SOCKET_TEST_SHORT_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND) + SOCKET_TEST_DEADLINE_TOLERANCE),
		NULL
	);

	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

// a file to a blocking socket ends with its deadline, and the SO_SNDTIMEO of the socket is restored
static void test_socket_send_file_blocking_timeout (void) {

	int fds[2];
	socket_test_blocking_pair (fds);

	Socket *socket = socket_create (fds[0]);
	char *buffer = socket_test_buffer_create (SOCKET_TEST_FILE_SIZE);

	char path[SOCKET_TEST_FILE_PATH_SIZE] = { 0 };
	const int file_fd = socket_test_file_create (path, buffer, SOCKET_TEST_FILE_SIZE);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	size_t sent = 0;
	int error = 0;
	test_check_unsigned_eq (
		socket_send_file (socket, file_fd, SOCKET_TEST_FILE_SIZE, SOCKET_TEST_SHORT_TIMEOUT, &sent, &error),
		1, NULL
	);

	const long long elapsed = socket_test_elapsed (&start);

	test_check_int_eq (error, EAGAIN, NULL);
	test_check (sent < SOCKET_TEST_FILE_SIZE, NULL);
	test_check (
		elapsed <= ((SOCKET_TEST_SHORT_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND) + SOCKET_TEST_DEADLINE_TOLERANCE),
		NULL
	);

	struct timeval timeout = { 0, 0 };
	socklen_t timeout_size = sizeof (struct timeval);
	test_check_int_eq (getsockopt (fds[0], SOL_SOCKET, SO_SNDTIMEO, &timeout, &timeout_size), 0, NULL);
	test_check_int_eq ((int) timeout.tv_sec, SOCKET_TEST_BLOCKING_TIMEOUT, NULL);

	(void) close (file_fd);
	(void) unlink (path);

	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

static void *socket_test_limit_thread (void *socket_ptr) {

	test_check_unsigned_eq (socket_send_get_limit ((const Socket *) socket_ptr), 0, NULL);

	return NULL;

}

// only the thread that sets the limit has it, and only for the sockets that a cerver accepted
static void test_socket_send_limit (void) {

	Socket *socket = (Socket *) socket_create_empty ();
	test_check_ptr (socket);
	test_check_unsigned_eq (socket_send_get_limit (socket), 0, NULL);

	struct timespec deadline = { 0, 0 };
	socket_send_set_limit (SOCKET_TEST_LIMIT);
	test_check_unsigned_eq (socket_send_get_limit (socket), 0, NULL);
	socket_send_deadline (socket, &deadline, SOCKET_TEST_TIMEOUT);
	test_check (socket_deadline_remaining (&deadline) > SOCKET_TEST_LIMIT, NULL);

	socket->accepted = true;
	test_check_unsigned_eq (socket_send_get_limit (socket), SOCKET_TEST_LIMIT, NULL);
	socket_send_deadline (socket, &deadline, SOCKET_TEST_TIMEOUT);
	test_check (socket_deadline_remaining (&deadline) <= SOCKET_TEST_LIMIT, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, socket_test_limit_thread, socket), 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	// a send timeout that is less still applies
	socket_send_set_limit (SOCKET_TEST_LONG_LIMIT);
	socket_send_deadline (socket, &deadline, SOCKET_TEST_SHORT_TIMEOUT);
	test_check (
		socket_deadline_remaining (&deadline) <= (SOCKET_TEST_SHORT_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND), NULL
	);

	socket_send_set_limit (0);
	socket_delete (socket);

	// the memory of a socket that is used again has no limit
	socket = (Socket *) socket_create_empty ();
	test_check_ptr (socket);
	test_check_false (socket->accepted);
	test_check_false (socket->send_skipped);
	socket_delete (socket);

}

// a send waits once for the thread that has the mutex, the next ones only try until one gets it
static void test_socket_send_lock (void) {

	Socket *socket = (Socket *) socket_create_empty ();
	test_check_ptr (socket);
	socket->accepted = true;

	(void) pthread_mutex_lock (socket->write_mutex);
	socket_send_set_limit (SOCKET_TEST_LIMIT);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);
	test_check_false (socket_send_lock (socket, SOCKET_TEST_TIMEOUT));
	test_check (socket_test_elapsed (&start) >= (SOCKET_TEST_LIMIT - 1), "the send did not wait");
	test_check_true (socket->send_skipped);
	test_check_unsigned_eq (socket->send_waiting, 0, "a send that gave up still asks for its turn");

	(void) clock_gettime (CLOCK_MONOTONIC, &start);
	for (unsigned int i = 0; i < SOCKET_TEST_LIMIT_SENDS; i++) {
		test_check_false (socket_send_lock (socket, SOCKET_TEST_TIMEOUT));
	}
	test_check (
		socket_test_elapsed (&start) < (SOCKET_TEST_LIMIT_SENDS * SOCKET_TEST_LIMIT), "each send waited"
	);

	(void) pthread_mutex_unlock (socket->write_mutex);
	test_check_true (socket_send_lock (socket, SOCKET_TEST_TIMEOUT));
	test_check_false (socket->send_skipped);
	(void) pthread_mutex_unlock (socket->write_mutex);

	socket_send_set_limit (0);
	socket_delete (socket);

}

typedef struct SocketTestTurn {

	Socket *socket;
	unsigned int locked;

} SocketTestTurn;

static void *socket_test_turn_thread (void *turn_ptr) {

	SocketTestTurn *turn = (SocketTestTurn *) turn_ptr;

	test_check_true (socket_send_lock (turn->socket, SOCKET_TEST_TIMEOUT));
	test_counter_add (&turn->locked);
	(void) pthread_mutex_unlock (turn->socket->write_mutex);

	return NULL;

}

// a send without a limit does not take a free mutex while one with a limit waits for it, and never waits forever
static void test_socket_send_turn (void) {

	SocketTestTurn turn = { (Socket *) socket_create_empty (), 0 };
	test_check_ptr (turn.socket);
	turn.socket->accepted = true;

	for (unsigned int gone = 0; gone < 2; gone++) {
		__atomic_store_n (&turn.locked, 0, __ATOMIC_SEQ_CST);
		__atomic_store_n (&turn.socket->send_waiting, 1, __ATOMIC_SEQ_CST);

		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, socket_test_turn_thread, &turn), 0, NULL);

		const struct timespec interval = { 0, SOCKET_TEST_TURN_NANOSECONDS };
		(void) nanosleep (&interval, NULL);
		test_check_unsigned_eq (__atomic_load_n (&turn.locked, __ATOMIC_SEQ_CST), 0, "it did not let the other one go first");

		if (gone) __atomic_store_n (&turn.socket->send_waiting, 0, __ATOMIC_SEQ_CST);
		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
		test_check_unsigned_eq (turn.locked, 1, NULL);
	}

	// a thread whose stop ended its sends does not wait for the others
	const bool stopped = true;
	socket_send_set_stop (&stopped, SOCKET_TEST_STOP_TIMEOUT);
	const struct timespec interval = { 0, SOCKET_TEST_TURN_NANOSECONDS };
	while (!socket_send_stop_expired ()) (void) nanosleep (&interval, NULL);

	__atomic_store_n (&turn.socket->send_waiting, 1, __ATOMIC_SEQ_CST);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);
	socket_send_give_turn (turn.socket);
	test_check (socket_test_elapsed (&start) < SOCKET_TEST_TURN_STOPPED, "the stop did not end the wait");

	socket_send_set_stop (NULL, 0);
	socket_delete (turn.socket);

}

// the waits of a send end when the time of a stop does, and go on until their deadline without one
static void test_socket_send_stop (void) {

	int fds[2];
	socket_test_pair (fds);

	Socket *socket = socket_create (fds[0]);
	socket->accepted = true;
	char *buffer = socket_test_buffer_create (SOCKET_TEST_LARGE_SIZE);

	bool stopped = false;
	socket_send_set_stop (&stopped, SOCKET_TEST_SHORT_TIMEOUT);
	test_check_false (socket_send_stop_expired ());

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	int error = 0;
	test_check_unsigned_eq (socket_send_buffer (
		socket, buffer, SOCKET_TEST_LARGE_SIZE, 0, SOCKET_TEST_STOP_TIMEOUT, NULL, &error
	), 1, NULL);
	test_check_int_eq (error, EAGAIN, NULL);
	test_check (
		socket_test_elapsed (&start) >= ((SOCKET_TEST_STOP_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND) - 1),
		"the send did not wait until its deadline"
	);

	// the buffer of the socket is full, and another thread has the mutex
	(void) pthread_mutex_lock (socket->write_mutex);
	__atomic_store_n (&stopped, true, __ATOMIC_SEQ_CST);
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	test_check_false (socket_send_lock (socket, SOCKET_TEST_LONG_TIMEOUT));
	test_check_unsigned_eq (socket_send_buffer (
		socket, buffer, SOCKET_TEST_LARGE_SIZE, 0, SOCKET_TEST_LONG_TIMEOUT, NULL, &error
	), 1, NULL);
	test_check_int_eq (error, EAGAIN, NULL);
	test_check_true (socket_send_stop_expired ());
	test_check (
		socket_test_elapsed (&start) < (SOCKET_TEST_LONG_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND),
		"the sends waited until their deadline"
	);

	(void) pthread_mutex_unlock (socket->write_mutex);
	test_check_true (socket_send_lock (socket, SOCKET_TEST_LONG_TIMEOUT));
	(void) pthread_mutex_unlock (socket->write_mutex);

	// without seconds only the deadlines of the sends end them
	socket_send_set_stop (&stopped, 0);
	test_check_false (socket_send_stop_expired ());

	socket_send_set_stop (NULL, 0);
	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

// reads a piece at a time, always before the limit
static void *socket_test_slow_reader (void *reader_ptr) {

	SocketTestReader *reader = (SocketTestReader *) reader_ptr;

	while (reader->received < reader->expected) {
		socket_test_sleep (SOCKET_TEST_READER_DELAY);

		const size_t left = reader->expected - reader->received;
		const ssize_t result = recv (
			reader->fd, reader->data + reader->received,
			(left < SOCKET_TEST_SLOW_READ) ? left : SOCKET_TEST_SLOW_READ, 0
		);
		if (result <= 0) break;

		reader->received += (size_t) result;
	}

	return NULL;

}

// with a limit a file ends when its peer takes nothing in that time, and a peer that is slow gets the whole file
static void socket_send_file_limit_check (const bool blocking, const bool reads) {

	int fds[2];
	if (blocking) socket_test_blocking_pair (fds);
	else socket_test_pair (fds);

	Socket *socket = socket_create (fds[0]);
	socket->accepted = true;
	char *buffer = socket_test_buffer_create (SOCKET_TEST_LIMIT_FILE_SIZE);

	char path[SOCKET_TEST_FILE_PATH_SIZE] = { 0 };
	const int file_fd = socket_test_file_create (path, buffer, SOCKET_TEST_LIMIT_FILE_SIZE);

	pthread_t thread = 0;
	SocketTestReader reader = { fds[1], NULL, SOCKET_TEST_LIMIT_FILE_SIZE, 0 };
	if (reads) {
		reader.data = (char *) malloc (SOCKET_TEST_LIMIT_FILE_SIZE);
		test_check_ptr (reader.data);
		test_check_int_eq (pthread_create (&thread, NULL, socket_test_slow_reader, &reader), 0, NULL);
	}

	socket_send_set_limit (SOCKET_TEST_FILE_LIMIT);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	size_t sent = 0;
	int error = 0;
	const u8 result = socket_send_file (
		socket, file_fd, SOCKET_TEST_LIMIT_FILE_SIZE, SOCKET_TEST_LONG_TIMEOUT, &sent, &error
	);
	const long long elapsed = socket_test_elapsed (&start);

	socket_send_set_limit (0);

	if (reads) {
		test_check_unsigned_eq (result, 0, "a peer that reads lost its file");
		test_check (elapsed > SOCKET_TEST_FILE_LIMIT, "the peer was not slow");
		socket_test_reader_check (thread, &reader, buffer);
	}

	else {
		test_check_unsigned_eq (result, 1, NULL);
		test_check_int_eq (error, EAGAIN, NULL);
		test_check (
			elapsed < (long long) test_milliseconds (SOCKET_TEST_FILE_LIMIT * SOCKET_TEST_FILE_LIMIT_WAITS),
			"a peer that does not read kept the send"
		);
	}

	(void) close (file_fd);
	(void) unlink (path);

	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

static void test_socket_send_file_limit (void) {

	socket_send_file_limit_check (false, false);
	socket_send_file_limit_check (false, true);
	socket_send_file_limit_check (true, false);
	socket_send_file_limit_check (true, true);

}

// the sends that share a deadline end with it in total, not each one with its own timeout
static void test_socket_send_until_shared (void) {

	int fds[2];
	socket_test_blocking_pair (fds);

	Socket *socket = socket_create (fds[0]);
	char *buffer = socket_test_buffer_create (SOCKET_TEST_LARGE_SIZE);

	char path[SOCKET_TEST_FILE_PATH_SIZE] = { 0 };
	const int file_fd = socket_test_file_create (path, buffer, SOCKET_TEST_FILE_SIZE);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	struct timespec deadline = { 0, 0 };
	socket_deadline_create_milliseconds (&deadline, SOCKET_TEST_SHARED_DEADLINE);

	int error = 0;
	test_check_unsigned_eq (
		socket_send_buffer_until (socket, buffer, SOCKET_TEST_LARGE_SIZE, 0, &deadline, NULL, &error),
		1, NULL
	);

	test_check_int_eq (error, EAGAIN, NULL);

	struct iovec parts[SOCKET_TEST_PARTS];
	for (unsigned int i = 0; i < SOCKET_TEST_PARTS; i++) {
		parts[i].iov_base = buffer;
		parts[i].iov_len = SOCKET_TEST_READ_BUFFER_SIZE;
	}

	error = 0;
	test_check_unsigned_eq (
		socket_send_vector_until (socket, parts, SOCKET_TEST_PARTS, 0, &deadline, NULL, &error),
		1, NULL
	);

	test_check_int_eq (error, EAGAIN, NULL);

	error = 0;
	test_check_unsigned_eq (
		socket_send_file_until (socket, file_fd, NULL, SOCKET_TEST_FILE_SIZE, &deadline, NULL, &error),
		1, NULL
	);

	test_check_int_eq (error, EAGAIN, NULL);

	const long long elapsed = socket_test_elapsed (&start);

	test_check (elapsed >= (SOCKET_TEST_SHARED_DEADLINE - SOCKET_TEST_TIMEOUT_TOLERANCE), NULL);
	test_check (elapsed <= (SOCKET_TEST_SHARED_DEADLINE + SOCKET_TEST_DEADLINE_TOLERANCE), NULL);

	(void) close (file_fd);
	(void) unlink (path);

	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

// a full socket waits until the other side reads
static void test_socket_send_full (void) {

	int fds[2];
	socket_test_pair (fds);

	Socket *socket = socket_create (fds[0]);
	test_check_ptr (socket);

	char *buffer = socket_test_buffer_create (SOCKET_TEST_LARGE_SIZE);

	pthread_t thread;
	SocketTestReader reader;
	socket_test_reader_start (&thread, &reader, fds[1], SOCKET_TEST_LARGE_SIZE);

	size_t sent = 0;
	int error = 0;
	test_check_unsigned_eq (
		socket_send_buffer (socket, buffer, SOCKET_TEST_LARGE_SIZE, 0, SOCKET_TEST_TIMEOUT, &sent, &error),
		0, NULL
	);

	test_check_unsigned_eq ((unsigned int) sent, SOCKET_TEST_LARGE_SIZE, NULL);
	test_check_int_eq (error, 0, NULL);

	socket_test_reader_check (thread, &reader, buffer);

	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

// without a reader the send fails when the deadline expires
static void test_socket_send_timeout (void) {

	int fds[2];
	socket_test_pair (fds);

	Socket *socket = socket_create (fds[0]);
	char *buffer = socket_test_buffer_create (SOCKET_TEST_LARGE_SIZE);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	size_t sent = 0;
	int error = 0;
	test_check_unsigned_eq (
		socket_send_buffer (socket, buffer, SOCKET_TEST_LARGE_SIZE, 0, SOCKET_TEST_SHORT_TIMEOUT, &sent, &error),
		1, NULL
	);

	struct timespec end = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &end);

	const long long elapsed =
		((long long) (end.tv_sec - start.tv_sec) * SOCKET_MILLISECONDS_PER_SECOND)
		+ ((end.tv_nsec - start.tv_nsec) / SOCKET_NANOSECONDS_PER_MILLISECOND);

	test_check_int_eq (error, EAGAIN, NULL);
	test_check (sent < SOCKET_TEST_LARGE_SIZE, NULL);
	test_check (
		elapsed >= ((SOCKET_TEST_SHORT_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND) - SOCKET_TEST_TIMEOUT_TOLERANCE),
		NULL
	);

	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

// a closed peer returns EPIPE instead of raising SIGPIPE
static void test_socket_send_closed (void) {

	int fds[2];
	socket_test_pair (fds);
	(void) close (fds[1]);

	Socket *socket = socket_create (fds[0]);
	char *buffer = socket_test_buffer_create (SOCKET_TEST_READ_BUFFER_SIZE);

	int error = 0;
	test_check_unsigned_eq (
		socket_send_buffer (socket, buffer, SOCKET_TEST_READ_BUFFER_SIZE, 0, SOCKET_TEST_SHORT_TIMEOUT, NULL, &error),
		1, NULL
	);

	test_check_int_eq (error, EPIPE, NULL);

	free (buffer);
	(void) close (fds[0]);
	socket_delete (socket);

}

// the parts arrive in order, even when a part is split between sends
static void test_socket_send_vector (void) {

	int fds[2];
	socket_test_pair (fds);

	Socket *socket = socket_create (fds[0]);
	char *buffer = socket_test_buffer_create (SOCKET_TEST_LARGE_SIZE);

	const size_t part_size = SOCKET_TEST_LARGE_SIZE / SOCKET_TEST_PARTS;
	struct iovec parts[SOCKET_TEST_PARTS];
	for (unsigned int i = 0; i < SOCKET_TEST_PARTS; i++) {
		parts[i].iov_base = buffer + (i * part_size);
		parts[i].iov_len = part_size;
	}

	const size_t total = part_size * SOCKET_TEST_PARTS;

	pthread_t thread;
	SocketTestReader reader;
	socket_test_reader_start (&thread, &reader, fds[1], total);

	size_t sent = 0;
	test_check_unsigned_eq (
		socket_send_vector (socket, parts, SOCKET_TEST_PARTS, 0, SOCKET_TEST_TIMEOUT, &sent, NULL),
		0, NULL
	);

	test_check_unsigned_eq ((unsigned int) sent, (unsigned int) total, NULL);

	socket_test_reader_check (thread, &reader, buffer);

	// nothing to send is a success
	test_check_unsigned_eq (socket_send_buffer (socket, buffer, 0, 0, SOCKET_TEST_TIMEOUT, &sent, NULL), 0, NULL);
	test_check_unsigned_eq ((unsigned int) sent, 0, NULL);

	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

static int socket_test_file_create (char *path, const char *buffer, const size_t size) {

	(void) strncpy (path, SOCKET_TEST_FILE_TEMPLATE, SOCKET_TEST_FILE_PATH_SIZE - 1);

	const int fd = mkstemp (path);
	test_check (fd > -1, NULL);

	test_check (write (fd, buffer, size) == (ssize_t) size, NULL);
	test_check (lseek (fd, 0, SEEK_SET) == 0, NULL);

	return fd;

}

// every byte of the file is sent, and a file shorter than the size fails
static void test_socket_send_file (void) {

	int fds[2];
	socket_test_pair (fds);

	Socket *socket = socket_create (fds[0]);
	char *buffer = socket_test_buffer_create (SOCKET_TEST_FILE_SIZE);

	char path[SOCKET_TEST_FILE_PATH_SIZE] = { 0 };
	const int file_fd = socket_test_file_create (path, buffer, SOCKET_TEST_FILE_SIZE);

	pthread_t thread;
	SocketTestReader reader;
	socket_test_reader_start (&thread, &reader, fds[1], SOCKET_TEST_FILE_SIZE);

	size_t sent = 0;
	test_check_unsigned_eq (
		socket_send_file (socket, file_fd, SOCKET_TEST_FILE_SIZE, SOCKET_TEST_TIMEOUT, &sent, NULL),
		0, NULL
	);

	test_check_unsigned_eq ((unsigned int) sent, SOCKET_TEST_FILE_SIZE, NULL);

	socket_test_reader_check (thread, &reader, buffer);

	// the file has ended
	test_check_unsigned_eq (
		socket_send_file (socket, file_fd, SOCKET_TEST_FILE_EXTRA, SOCKET_TEST_TIMEOUT, &sent, NULL),
		1, NULL
	);

	test_check_unsigned_eq ((unsigned int) sent, 0, NULL);

	(void) close (file_fd);
	(void) unlink (path);

	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

// a blocking writer accepted in the loopback, and a reader with a small receive buffer that never reads
static void socket_test_tcp_pair (int fds[2]) {

	const int listener = socket (AF_INET, SOCK_STREAM, 0);
	test_check (listener > -1, NULL);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = 0;
	test_check_int_eq (inet_pton (AF_INET, SOCKET_TEST_TCP_ADDRESS, &address.sin_addr), 1, NULL);

	socklen_t address_size = sizeof (struct sockaddr_in);
	test_check_int_eq (bind (listener, (struct sockaddr *) &address, address_size), 0, NULL);
	test_check_int_eq (listen (listener, SOCKET_TEST_TCP_BACKLOG), 0, NULL);
	test_check_int_eq (getsockname (listener, (struct sockaddr *) &address, &address_size), 0, NULL);

	fds[1] = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fds[1] > -1, NULL);

	const int receive_buffer = SOCKET_TEST_TCP_RECEIVE_BUFFER;
	test_check_int_eq (setsockopt (fds[1], SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof (int)), 0, NULL);
	test_check_int_eq (connect (fds[1], (struct sockaddr *) &address, address_size), 0, NULL);

	fds[0] = accept (listener, NULL, NULL);
	test_check (fds[0] > -1, NULL);
	test_check_int_eq (sock_set_send_timeout (fds[0], SOCKET_TEST_BLOCKING_TIMEOUT), 0, NULL);

	(void) close (listener);

}

// a file to a blocking TCP socket ends with its deadline,
// sendfile () can block longer than the SO_SNDTIMEO that limits it
static void test_socket_send_file_tcp_deadline (void) {

	int fds[2];
	socket_test_tcp_pair (fds);

	Socket *socket = socket_create (fds[0]);
	char *buffer = socket_test_buffer_create (SOCKET_TEST_TCP_FILE_SIZE);

	char path[SOCKET_TEST_FILE_PATH_SIZE] = { 0 };
	const int file_fd = socket_test_file_create (path, buffer, SOCKET_TEST_TCP_FILE_SIZE);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	struct timespec deadline = { 0, 0 };
	socket_deadline_create_milliseconds (&deadline, SOCKET_TEST_TCP_DEADLINE);

	size_t sent = 0;
	int error = 0;
	test_check_unsigned_eq (
		socket_send_file_until (socket, file_fd, NULL, SOCKET_TEST_TCP_FILE_SIZE, &deadline, &sent, &error),
		1, NULL
	);

	const long long elapsed = socket_test_elapsed (&start);

	test_check_int_eq (error, EAGAIN, NULL);
	test_check (sent < SOCKET_TEST_TCP_FILE_SIZE, NULL);
	test_check (elapsed >= (SOCKET_TEST_TCP_DEADLINE - SOCKET_TEST_TIMEOUT_TOLERANCE), NULL);
	test_check (elapsed <= (SOCKET_TEST_TCP_DEADLINE + SOCKET_TEST_TCP_TOLERANCE), "the file waited longer than its deadline");

	(void) close (file_fd);
	(void) unlink (path);

	free (buffer);
	(void) close (fds[0]);
	(void) close (fds[1]);
	socket_delete (socket);

}

static void *socket_test_close_thread (void *socket_ptr) {

	test_check_int_eq (socket_close ((Socket *) socket_ptr), 0, NULL);

	return NULL;

}

// the close of a socket that waits for its SO_LINGER does not block the ones that end the same connection
static void test_socket_close_linger (void) {

	int fds[2];
	socket_test_tcp_pair (fds);

	// the other side does not read, so there is always data to send
	test_check_int_eq (fcntl (fds[0], F_SETFL, O_NONBLOCK), 0, NULL);
	char *buffer = socket_test_buffer_create (SOCKET_TEST_LARGE_SIZE);
	while (send (fds[0], buffer, SOCKET_TEST_LARGE_SIZE, MSG_NOSIGNAL) > 0);
	test_check_int_eq (fcntl (fds[0], F_SETFL, 0), 0, NULL);

	const struct linger linger = { 1, SOCKET_TEST_LINGER };
	test_check_int_eq (setsockopt (fds[0], SOL_SOCKET, SO_LINGER, &linger, sizeof (struct linger)), 0, NULL);

	Socket *socket = socket_create (fds[0]);

	struct timespec closing = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &closing);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, socket_test_close_thread, socket), 0, NULL);
	socket_test_sleep (SOCKET_TEST_LINGER_DELAY);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);
	test_check_unsigned_eq (socket_shutdown (socket), 1, "the socket was already closed");
	test_check (
		socket_test_elapsed (&start) <= SOCKET_TEST_LINGER_TOLERANCE,
		"the end of a connection waited for its close"
	);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check (socket_test_elapsed (&closing) > SOCKET_TEST_LINGER_TOLERANCE, "the close did not wait");

	free (buffer);
	(void) close (fds[1]);
	socket_delete (socket);

}

void socket_tests (void) {

	(void) printf ("Testing SOCKET...\n");

	test_socket_deadline ();

	test_socket_send_full ();

	test_socket_send_timeout ();

	test_socket_send_closed ();

	test_socket_send_vector ();

	test_socket_send_file ();

	test_socket_send_blocking_timeout ();

	test_socket_send_file_blocking_timeout ();

	test_socket_send_until_shared ();

	test_socket_send_limit ();

	test_socket_send_lock ();
	test_socket_send_turn ();

	test_socket_send_stop ();

	test_socket_send_file_limit ();

	test_socket_send_file_tcp_deadline ();

	test_socket_close_linger ();

	(void) printf ("\nDone with SOCKET tests!\n\n");

}
