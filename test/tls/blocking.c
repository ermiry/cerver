#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>

#include <cerver/types/types.h>

#include <cerver/network/socket.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

#define BLOCKING_TEST_SERVER_NAME			"localhost"
#define BLOCKING_TEST_DESTINATION			"localhost:443"

// the deadline of what must end
#define BLOCKING_TEST_DEADLINE				8192
// the deadline of what must expire, and the most that it can take to do it
#define BLOCKING_TEST_SHORT					128
#define BLOCKING_TEST_SHORT_MOST			2048
// a deadline of more than two pieces of a wait
#define BLOCKING_TEST_PIECES				(TLS_BLOCKING_WAIT_MILLISECONDS * 5 / 2)
// what a thread of a test waits before it acts, so the other one is already waiting
#define BLOCKING_TEST_PAUSE					64
// the pause between the bytes of a client that drips them
#define BLOCKING_TEST_DRIP					16
// how many times a handshake is asked before it is cancelled
#define BLOCKING_TEST_ASKED					3

#define BLOCKING_TEST_MILLISECONDS			1000
#define BLOCKING_TEST_MICROSECONDS			1000
#define BLOCKING_TEST_NANOSECONDS			1000000

// the bytes of a large send: more than the buffers of the sockets and than the output of a connection
#define BLOCKING_TEST_LARGE_SIZE			((1 << 21) + 1)
#define BLOCKING_TEST_FILE_SIZE				((1 << 17) + 1)
#define BLOCKING_TEST_PATTERN_SIZE			251
#define BLOCKING_TEST_SMALL_SIZE			7
#define BLOCKING_TEST_BUFFER_SIZE			4096

#define BLOCKING_TEST_ROUNDS_MAX			(1 << 12)

// the parts of a send of the pattern, and the threads of the test of the reader and the writer
#define BLOCKING_TEST_PARTS					3
#define BLOCKING_TEST_ENDS					4

// what a peer can be without taking a byte of a file: more than the pause of one that is slow, and less than what the
// socket takes to have room again
#define BLOCKING_TEST_IDLE					500
#define BLOCKING_TEST_IDLE_FILE_SIZE		(1 << 19)
#define BLOCKING_TEST_IDLE_BLOCK			1000

#define BLOCKING_TEST_FILE_TEMPLATE			"/tmp/cerver-tls-blocking-XXXXXX"

// a deadline that ends before the bytes of a record can be read one by one
#define BLOCKING_TEST_TINY					1
// the key updates that a peer sends in a row, more than the reads of a call that give no plaintext
#define BLOCKING_TEST_UPDATES				(TLS_BLOCKING_EMPTY_TURNS + (TLS_BLOCKING_EMPTY_TURNS / 2))
// the most rounds of a peer that asks for key updates and never reads their answers
#define BLOCKING_TEST_UPDATES_MAX			(1 << 16)
// the buffer of the socket of the cerver in that test, so its output fills soon
#define BLOCKING_TEST_SOCKET_BUFFER			4096
// a receive is asked twice: without waiting and waiting, or again once it ended
#define BLOCKING_TEST_TWICE					2

static const char blocking_test_hello[] = "hello after the handshake";

// a record of a type that does not exist
static const char blocking_test_garbage[] = { 0x7f, 0x03, 0x03, 0x00, 0x04, 'a', 'b', 'c', 'd' };

static const TestCertificates *blocking_certificates = NULL;

// a cerver and a client of cerver over a pair of sockets
typedef struct BlockingPair {

	int fds[2];

	CryptoTlsContext *server_context;
	CryptoTlsContext *client_context;

	TlsCounters server_counters;
	TlsCounters client_counters;

	TlsBlocking *server;
	TlsBlocking *client;

} BlockingPair;

#pragma region pair

static CryptoTlsContext *blocking_context (const bool server) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	if (server) {
		test_check_unsigned_eq (
			tls_settings_add_certificate (
				settings, blocking_certificates->server_chain, blocking_certificates->server_key
			), 0, NULL
		);
	}

	else {
		test_check_unsigned_eq (tls_settings_set_ca (settings, blocking_certificates->authority, NULL), 0, NULL);
	}

	char error[TLS_ERROR_SIZE] = { 0 };
	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (
		settings, server, server, error, sizeof (error)
	);

	if (!context) (void) fprintf (stderr, "%s\n", error);
	test_check_ptr (context);

	tls_settings_delete (settings);

	return context;

}

// the cerver of a pair, and its client when the test does not bring its own; with SOCK_SEQPACKET each write of
// the peer is one read of the cerver, so a test decides how many bytes each of its reads finds
static void blocking_pair_create_typed (BlockingPair *pair, const bool with_client, const int type) {

	(void) memset (pair, 0, sizeof (BlockingPair));

	test_check_int_eq (socketpair (AF_UNIX, type, 0, pair->fds), 0, NULL);

	pair->server_context = blocking_context (true);
	pair->server = tls_blocking_create (
		tls_connection_create (pair->server_context, true, NULL, NULL, &pair->server_counters), pair->fds[0]
	);

	test_check_ptr (pair->server);

	if (with_client) {
		pair->client_context = blocking_context (false);
		pair->client = tls_blocking_create (
			tls_connection_create (
				pair->client_context, false, BLOCKING_TEST_SERVER_NAME, BLOCKING_TEST_DESTINATION,
				&pair->client_counters
			), pair->fds[1]
		);

		test_check_ptr (pair->client);
	}

}

static void blocking_pair_create (BlockingPair *pair, const bool with_client) {

	blocking_pair_create_typed (pair, with_client, SOCK_STREAM);

}

static void blocking_pair_delete (BlockingPair *pair) {

	tls_blocking_delete (pair->server);
	tls_blocking_delete (pair->client);

	TlsStats stats;
	tls_counters_copy (&pair->server_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.held_bytes, 0, "the cerver still counts held bytes");

	cerver_crypto_provider_tls_context_release (pair->server_context);
	if (pair->client_context) cerver_crypto_provider_tls_context_release (pair->client_context);

	if (pair->fds[0] >= 0) (void) close (pair->fds[0]);
	if (pair->fds[1] >= 0) (void) close (pair->fds[1]);

}

static void blocking_deadline (struct timespec *deadline, const unsigned int milliseconds) {

	socket_deadline_create_milliseconds (deadline, test_milliseconds (milliseconds));

}

static unsigned int blocking_elapsed (const struct timespec *start) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (unsigned int) (
		((now.tv_sec - start->tv_sec) * BLOCKING_TEST_MILLISECONDS)
		+ ((now.tv_nsec - start->tv_nsec) / BLOCKING_TEST_NANOSECONDS)
	);

}

static void blocking_pause (const unsigned int milliseconds) {

	(void) usleep (test_milliseconds (milliseconds) * BLOCKING_TEST_MICROSECONDS);

}

static void *blocking_client_handshake_thread (void *pair_ptr) {

	BlockingPair *pair = (BlockingPair *) pair_ptr;

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	const TlsFailure failure = tls_blocking_handshake (pair->client, &deadline, NULL, NULL);

	return (failure == TLS_FAILURE_NONE) ? pair : NULL;

}

// the handshake of the two ends, each one in its thread
static void blocking_pair_handshake (BlockingPair *pair) {

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, blocking_client_handshake_thread, pair), 0, NULL);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);
	test_check_int_eq (tls_blocking_handshake (pair->server, &deadline, NULL, NULL), TLS_FAILURE_NONE, NULL);

	void *result = NULL;
	test_check_int_eq (pthread_join (thread, &result), 0, NULL);
	test_check_ptr (result);

}

static char *blocking_pattern (const size_t size) {

	char *data = (char *) malloc (size);
	test_check_ptr (data);

	for (size_t index = 0; index < size; index++) data[index] = (char) (index % BLOCKING_TEST_PATTERN_SIZE);

	return data;

}

// receives until the bytes of the pattern arrived, and checks each one
static bool blocking_receive_pattern (TlsBlocking *blocking, const size_t size) {

	bool matches = true;

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];
	size_t total = 0;
	while (matches && (total < size)) {
		const ssize_t received = tls_blocking_receive_until (blocking, NULL, buffer, sizeof (buffer), &deadline);
		if (received <= 0) {
			matches = false;
		}

		for (ssize_t index = 0; matches && (index < received); index++, total++) {
			matches = (buffer[index] == (char) (total % BLOCKING_TEST_PATTERN_SIZE));
		}
	}

	return matches && (total == size);

}

// sends the pattern in three parts: a small one, a large one and what is left
static bool blocking_send_pattern (TlsBlocking *blocking, const size_t size) {

	char *data = blocking_pattern (size);

	const size_t small = (size > BLOCKING_TEST_SMALL_SIZE) ? BLOCKING_TEST_SMALL_SIZE : 0;
	const size_t large = (size - small) / 2;

	struct iovec parts[BLOCKING_TEST_PARTS];
	parts[0].iov_base = data;
	parts[0].iov_len = small;
	parts[1].iov_base = data + small;
	parts[1].iov_len = large;
	parts[2].iov_base = data + small + large;
	parts[2].iov_len = size - small - large;

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	size_t sent = 0;
	int error = 0;
	const u8 result = tls_blocking_send_vector_until (blocking, parts, BLOCKING_TEST_PARTS, &deadline, &sent, &error);

	free (data);

	return !result && (sent == size) && !error;

}

#pragma endregion

#pragma region raw

// a client of OpenSSL with its end of the pair of sockets
static RawTls *blocking_raw_create (void) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));
	options.server_name = BLOCKING_TEST_SERVER_NAME;
	options.authority = blocking_certificates->authority;

	RawTls *raw = raw_tls_create (&options);
	test_check_ptr (raw);

	return raw;

}

// what the client wrote goes to its socket, in a single write
static size_t blocking_raw_flush (RawTls *raw, const int fd) {

	char bytes[TLS_INPUT_READ_SIZE];
	const size_t size = raw_tls_take (raw, bytes, sizeof (bytes));
	if (size) test_check_long_int_eq ((long) write (fd, bytes, size), (long) size, NULL);

	return size;

}

// what its socket has is given to the client
static void blocking_raw_fill (RawTls *raw, const int fd) {

	char bytes[TLS_INPUT_READ_SIZE];
	const ssize_t received = recv (fd, bytes, sizeof (bytes), MSG_DONTWAIT);
	if (received > 0) test_check_true (raw_tls_give (raw, bytes, (size_t) received));

}

// the handshake of a raw client with the cerver of the pair, in this thread; with data, the client sends it in the
// same write as the last flight of its handshake
static void blocking_raw_handshake (BlockingPair *pair, RawTls *raw, const char *data) {

	RawTlsStep client = RAW_TLS_STEP_READ;
	TlsStep server = TLS_STEP_READ;

	for (unsigned int round = 0; (round < BLOCKING_TEST_ROUNDS_MAX) && (server != TLS_STEP_DONE); round++) {
		if (client != RAW_TLS_STEP_DONE) {
			client = raw_tls_handshake (raw);
			test_check (client != RAW_TLS_STEP_FAILED, "the handshake of the raw client failed");

			if ((client == RAW_TLS_STEP_DONE) && data) {
				test_check_int_eq (raw_tls_write (raw, data, strlen (data)), RAW_TLS_STEP_DONE, NULL);
			}

			(void) blocking_raw_flush (raw, pair->fds[1]);
		}

		server = tls_blocking_handshake_step (pair->server, NULL);
		test_check (server != TLS_STEP_FAILED, "the handshake of the cerver failed");

		blocking_raw_fill (raw, pair->fds[1]);
	}

	test_check_int_eq (client, RAW_TLS_STEP_DONE, NULL);
	test_check_int_eq (server, TLS_STEP_DONE, NULL);

}

#pragma endregion

#pragma region handshake

// the two ends of cerver, and data of every size in the two ways
static void test_blocking_handshake (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	test_check_false (tls_blocking_pending (pair.server));

	static const size_t sizes[] = { 1, BLOCKING_TEST_SMALL_SIZE, TLS_RECORD_PLAINTEXT_SIZE, TLS_RECORD_PLAINTEXT_SIZE + 1 };
	for (size_t index = 0; index < (sizeof (sizes) / sizeof (sizes[0])); index++) {
		test_check_true (blocking_send_pattern (pair.client, sizes[index]));
		test_check_true (blocking_receive_pattern (pair.server, sizes[index]));

		test_check_true (blocking_send_pattern (pair.server, sizes[index]));
		test_check_true (blocking_receive_pattern (pair.client, sizes[index]));
	}

	TlsStats stats;
	tls_counters_copy (&pair.server_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 1, NULL);

	blocking_pair_delete (&pair);

}

// a peer that never talks: the handshake gives up at its deadline and counts it
static void test_blocking_handshake_deadline (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_SHORT);
	test_check_int_eq (tls_blocking_handshake (pair.server, &deadline, NULL, NULL), TLS_FAILURE_TIMEOUT, NULL);

	const unsigned int elapsed = blocking_elapsed (&start);
	test_check (elapsed >= (BLOCKING_TEST_SHORT / 2), "the handshake gave up before its deadline");
	test_check (elapsed < test_milliseconds (BLOCKING_TEST_SHORT_MOST), "the handshake did not give up at its deadline");

	test_check_int_eq (tls_blocking_failure (pair.server), TLS_FAILURE_TIMEOUT, NULL);

	TlsStats stats;
	tls_counters_copy (&pair.server_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_TIMEOUT], 1, NULL);

	blocking_pair_delete (&pair);

}

static bool blocking_cancelled (void *asked_ptr) {

	unsigned int *asked = (unsigned int *) asked_ptr;
	*asked += 1;

	return true;

}

static bool blocking_never_cancelled (void *asked_ptr) {

	unsigned int *asked = (unsigned int *) asked_ptr;
	*asked += 1;

	return false;

}

// a handshake that waits asks whether it was cancelled, long before its deadline
static void test_blocking_handshake_cancelled (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	unsigned int asked = 0;
	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);
	test_check_int_eq (
		tls_blocking_handshake (pair.server, &deadline, blocking_cancelled, &asked), TLS_FAILURE_CLOSED, NULL
	);

	test_check_unsigned_eq (asked, 1, NULL);
	test_check (blocking_elapsed (&start) < test_milliseconds (BLOCKING_TEST_SHORT_MOST), "the cancel waited for the deadline");

	blocking_pair_delete (&pair);

}

// a handshake that nobody cancels still ends at its deadline, whatever the pieces of its wait are
static void test_blocking_handshake_uncancelled (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	unsigned int asked = 0;
	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_PIECES);
	test_check_int_eq (
		tls_blocking_handshake (pair.server, &deadline, blocking_never_cancelled, &asked), TLS_FAILURE_TIMEOUT, NULL
	);

	test_check (asked >= 2, "the cancel was not asked in each piece of the wait");

	const unsigned int elapsed = blocking_elapsed (&start);
	test_check (elapsed >= TLS_BLOCKING_WAIT_MILLISECONDS, "the handshake gave up before its deadline");
	test_check (
		elapsed < test_milliseconds (BLOCKING_TEST_PIECES + BLOCKING_TEST_SHORT_MOST),
		"the handshake did not give up at its deadline"
	);

	blocking_pair_delete (&pair);

}

// a client that sends its hello a byte at a time
typedef struct BlockingDrip {

	int fd;
	char bytes[BLOCKING_TEST_BUFFER_SIZE];
	size_t size;
	bool stop;

} BlockingDrip;

static void *blocking_drip_thread (void *drip_ptr) {

	BlockingDrip *drip = (BlockingDrip *) drip_ptr;

	for (size_t index = 0; (index < drip->size) && !__atomic_load_n (&drip->stop, __ATOMIC_ACQUIRE); index++) {
		if (write (drip->fd, drip->bytes + index, 1) != 1) break;

		blocking_pause (BLOCKING_TEST_DRIP);
	}

	return NULL;

}

static bool blocking_cancelled_later (void *asked_ptr) {

	unsigned int *asked = (unsigned int *) asked_ptr;
	*asked += 1;

	return (*asked >= BLOCKING_TEST_ASKED);

}

// a client that keeps the socket ready with a byte now and then does not hide the cancel of the handshake
static void test_blocking_handshake_dripped (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	RawTls *raw = blocking_raw_create ();
	test_check_int_eq (raw_tls_handshake (raw), RAW_TLS_STEP_READ, NULL);

	BlockingDrip drip;
	(void) memset (&drip, 0, sizeof (drip));
	drip.fd = pair.fds[1];
	drip.size = raw_tls_take (raw, drip.bytes, sizeof (drip.bytes));
	test_check (drip.size > BLOCKING_TEST_SMALL_SIZE, "the raw client wrote no hello");

	// its last byte never leaves: the handshake of the cerver never has a whole hello
	drip.size -= 1;

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, blocking_drip_thread, &drip), 0, NULL);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	unsigned int asked = 0;
	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);
	test_check_int_eq (
		tls_blocking_handshake (pair.server, &deadline, blocking_cancelled_later, &asked), TLS_FAILURE_CLOSED, NULL
	);

	test_check_unsigned_eq (asked, BLOCKING_TEST_ASKED, NULL);
	test_check (
		blocking_elapsed (&start) < test_milliseconds (BLOCKING_TEST_SHORT_MOST), "the bytes of the client hid the cancel"
	);

	__atomic_store_n (&drip.stop, true, __ATOMIC_RELEASE);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	raw_tls_delete (raw);
	blocking_pair_delete (&pair);

}

// what is not a hello fails the handshake: it is counted, and its alert leaves with the step that failed
static void test_blocking_handshake_garbage (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	test_check_long_int_eq (
		(long) write (pair.fds[1], blocking_test_garbage, sizeof (blocking_test_garbage)),
		(long) sizeof (blocking_test_garbage), NULL
	);

	test_check_int_eq (tls_blocking_handshake_step (pair.server, NULL), TLS_STEP_FAILED, NULL);

	const TlsFailure failure = tls_blocking_failure (pair.server);
	test_check_int_ne (failure, TLS_FAILURE_NONE);

	TlsStats stats;
	tls_counters_copy (&pair.server_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.failures[failure], 1, NULL);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 0, NULL);

	char byte = 0;
	test_check_long_int_eq ((long) recv (pair.fds[1], &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT), 1, NULL);

	// the reason of its owner does not replace it
	tls_blocking_handshake_fail (pair.server, TLS_FAILURE_TIMEOUT);
	test_check_int_eq (tls_blocking_failure (pair.server), failure, NULL);

	blocking_pair_delete (&pair);

}

static void *blocking_shutdown_thread (void *fd_ptr) {

	blocking_pause (BLOCKING_TEST_PAUSE);

	(void) shutdown (*(int *) fd_ptr, SHUT_WR);

	return NULL;

}

// a client that leaves in the handshake, while the cerver waits for it: closed, not a deadline
static void test_blocking_handshake_left (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, blocking_shutdown_thread, &pair.fds[1]), 0, NULL);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);
	test_check_int_eq (tls_blocking_handshake (pair.server, &deadline, NULL, NULL), TLS_FAILURE_CLOSED, NULL);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	TlsStats stats;
	tls_counters_copy (&pair.server_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_CLOSED], 1, NULL);

	blocking_pair_delete (&pair);

}

// once the handshake ended, a step of it leaves what the client sends next in the socket: it is of whoever reads
// the connection, that its poll () tells about
static void test_blocking_handshake_established (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	RawTls *raw = blocking_raw_create ();
	blocking_raw_handshake (&pair, raw, NULL);

	test_check_int_eq (raw_tls_write (raw, blocking_test_hello, strlen (blocking_test_hello)), RAW_TLS_STEP_DONE, NULL);
	(void) blocking_raw_flush (raw, pair.fds[1]);

	bool received = true;
	test_check_int_eq (tls_blocking_handshake_step (pair.server, &received), TLS_STEP_DONE, NULL);
	test_check_false (received);
	test_check_false (tls_blocking_pending (pair.server));

	char byte = 0;
	test_check_long_int_eq ((long) recv (pair.fds[0], &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT), 1, NULL);

	raw_tls_delete (raw);
	blocking_pair_delete (&pair);

}

// the client sends its first bytes in the same segment as the end of its handshake: the socket never reports
// them again, so the connection tells that they wait and gives them without the socket
static void test_blocking_handshake_data (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	RawTls *raw = blocking_raw_create ();
	blocking_raw_handshake (&pair, raw, blocking_test_hello);

	// nothing is left in the socket: the handshake took it all
	char byte = 0;
	test_check_long_int_eq ((long) recv (pair.fds[0], &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT), -1, NULL);

	test_check_true (tls_blocking_pending (pair.server));

	char buffer[BLOCKING_TEST_BUFFER_SIZE] = { 0 };
	const ssize_t received = tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer));
	test_check_long_int_eq ((long) received, (long) strlen (blocking_test_hello), NULL);
	test_check_int_eq (memcmp (buffer, blocking_test_hello, strlen (blocking_test_hello)), 0, NULL);

	test_check_false (tls_blocking_pending (pair.server));

	errno = 0;
	test_check_long_int_eq ((long) tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer)), -1, NULL);
	test_check_int_eq (errno, EAGAIN, NULL);

	raw_tls_delete (raw);
	blocking_pair_delete (&pair);

}

#pragma endregion

#pragma region data

// what an end of the test of the reader and the writer does
typedef struct BlockingEnd {

	TlsBlocking *blocking;
	size_t size;
	bool succeeded;

} BlockingEnd;

static void *blocking_reader_thread (void *end_ptr) {

	BlockingEnd *end = (BlockingEnd *) end_ptr;
	end->succeeded = blocking_receive_pattern (end->blocking, end->size);

	return NULL;

}

static void *blocking_writer_thread (void *end_ptr) {

	BlockingEnd *end = (BlockingEnd *) end_ptr;
	end->succeeded = blocking_send_pattern (end->blocking, end->size);

	return NULL;

}

// a reader and a writer at once in each end: every byte arrives once and in its place, so two threads never sent
// the same block nor gave the connection bytes out of order
static void test_blocking_reader_writer (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	BlockingEnd ends[BLOCKING_TEST_ENDS] = {
		{ pair.server, BLOCKING_TEST_LARGE_SIZE, false },
		{ pair.client, BLOCKING_TEST_LARGE_SIZE, false },
		{ pair.server, BLOCKING_TEST_LARGE_SIZE, false },
		{ pair.client, BLOCKING_TEST_LARGE_SIZE, false }
	};

	pthread_t threads[BLOCKING_TEST_ENDS];
	test_check_int_eq (pthread_create (&threads[0], NULL, blocking_reader_thread, &ends[0]), 0, NULL);
	test_check_int_eq (pthread_create (&threads[1], NULL, blocking_reader_thread, &ends[1]), 0, NULL);
	test_check_int_eq (pthread_create (&threads[2], NULL, blocking_writer_thread, &ends[2]), 0, NULL);
	test_check_int_eq (pthread_create (&threads[3], NULL, blocking_writer_thread, &ends[3]), 0, NULL);

	for (unsigned int index = 0; index < BLOCKING_TEST_ENDS; index++) {
		test_check_int_eq (pthread_join (threads[index], NULL), 0, NULL);
		test_check_true (ends[index].succeeded);
	}

	blocking_pair_delete (&pair);

}

// a receive that waits ends at its deadline, also when the peer sends records without plaintext meanwhile; the
// one that never waits tells at once that there is nothing
static void test_blocking_receive_deadline (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	RawTls *raw = blocking_raw_create ();
	blocking_raw_handshake (&pair, raw, NULL);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];

	errno = 0;
	test_check_long_int_eq ((long) tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer)), -1, NULL);
	test_check_int_eq (errno, EAGAIN, NULL);

	// a key update has no plaintext: the receive takes it and keeps its deadline
	test_check_true (raw_tls_key_update (raw, false));
	test_check_int_eq (raw_tls_handshake (raw), RAW_TLS_STEP_DONE, NULL);
	test_check (blocking_raw_flush (raw, pair.fds[1]) > 0, "the key update of the raw client wrote nothing");

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_SHORT);

	errno = 0;
	test_check_long_int_eq (
		(long) tls_blocking_receive_until (pair.server, NULL, buffer, sizeof (buffer), &deadline), -1, NULL
	);
	test_check_int_eq (errno, EAGAIN, NULL);

	const unsigned int elapsed = blocking_elapsed (&start);
	test_check (elapsed >= (BLOCKING_TEST_SHORT / 2), "the receive gave up before its deadline");
	test_check (elapsed < test_milliseconds (BLOCKING_TEST_SHORT_MOST), "the receive did not give up at its deadline");

	// the key update was taken: the data that follows is read with the new keys
	test_check_int_eq (raw_tls_write (raw, blocking_test_hello, strlen (blocking_test_hello)), RAW_TLS_STEP_DONE, NULL);
	(void) blocking_raw_flush (raw, pair.fds[1]);

	test_check_long_int_eq (
		(long) tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer)), (long) strlen (blocking_test_hello), NULL
	);

	// a record that is not one fails the session, and the receive is what sends its alert: nobody else would
	test_check_long_int_eq (
		(long) write (pair.fds[1], blocking_test_garbage, sizeof (blocking_test_garbage)),
		(long) sizeof (blocking_test_garbage), NULL
	);

	errno = 0;
	test_check_long_int_eq ((long) tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer)), -1, NULL);
	test_check_int_eq (errno, ECONNRESET, NULL);

	char byte = 0;
	test_check_long_int_eq ((long) recv (pair.fds[1], &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT), 1, NULL);

	raw_tls_delete (raw);
	blocking_pair_delete (&pair);

}

// records without plaintext, more than the empty turns of a call, and what comes behind them in the same write
static void blocking_raw_updates (RawTls *raw) {

	for (unsigned int index = 0; index < BLOCKING_TEST_UPDATES; index++) {
		test_check_true (raw_tls_key_update (raw, false));
		test_check_int_eq (raw_tls_handshake (raw), RAW_TLS_STEP_DONE, NULL);
	}

}

// the socket gives everything in one read, so nothing but the connection tells that there is more: a receive that
// never waits says so after its empty turns, and one that waits goes on until the data without its deadline
static void test_blocking_receive_updates (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	RawTls *raw = blocking_raw_create ();
	blocking_raw_handshake (&pair, raw, NULL);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];
	const long length = (long) strlen (blocking_test_hello);

	blocking_raw_updates (raw);
	test_check_int_eq (raw_tls_write (raw, blocking_test_hello, (size_t) length), RAW_TLS_STEP_DONE, NULL);
	(void) blocking_raw_flush (raw, pair.fds[1]);

	errno = 0;
	test_check_long_int_eq ((long) tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer)), -1, NULL);
	test_check_int_eq (errno, EAGAIN, NULL);
	test_check (tls_blocking_pending (pair.server), "the records that are left are not told");

	test_check_long_int_eq ((long) tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer)), length, NULL);
	test_check (!tls_blocking_pending (pair.server), NULL);

	blocking_raw_updates (raw);
	test_check_int_eq (raw_tls_write (raw, blocking_test_hello, (size_t) length), RAW_TLS_STEP_DONE, NULL);
	(void) blocking_raw_flush (raw, pair.fds[1]);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);
	test_check_long_int_eq (
		(long) tls_blocking_receive_until (pair.server, NULL, buffer, sizeof (buffer), &deadline), length, NULL
	);

	// the same with the end of the peer behind them, in a socket that already ended
	blocking_raw_updates (raw);
	raw_tls_close (raw);
	(void) blocking_raw_flush (raw, pair.fds[1]);
	(void) shutdown (pair.fds[1], SHUT_WR);

	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);
	test_check_long_int_eq (
		(long) tls_blocking_receive_until (pair.server, NULL, buffer, sizeof (buffer), &deadline), 0, NULL
	);

	raw_tls_delete (raw);
	blocking_pair_delete (&pair);

}

// the record of some data of the raw client, taken instead of written to its socket
static size_t blocking_raw_record (RawTls *raw, const char *data, const size_t size, char *record, const size_t room) {

	test_check_int_eq (raw_tls_write (raw, data, size), RAW_TLS_STEP_DONE, NULL);

	const size_t taken = raw_tls_take (raw, record, room);
	test_check (taken > size, "the raw client wrote no record");
	test_check (taken < room, "the record of the raw client does not fit");

	return taken;

}

// a peer that gives its record one byte in each read: a receive that never waits gives up after its empty
// turns, with bytes still in the socket, and the calls that follow go on from there
static void test_blocking_receive_dripped_turns (void) {

	BlockingPair pair;
	blocking_pair_create_typed (&pair, false, SOCK_SEQPACKET);

	RawTls *raw = blocking_raw_create ();
	blocking_raw_handshake (&pair, raw, NULL);

	char record[BLOCKING_TEST_BUFFER_SIZE];
	const size_t size = blocking_raw_record (
		raw, blocking_test_hello, strlen (blocking_test_hello), record, sizeof (record)
	);

	test_check (size > (TLS_BLOCKING_EMPTY_TURNS * 2), "the record is too short to need more than a call");

	for (size_t index = 0; index < size; index++) {
		test_check_long_int_eq ((long) write (pair.fds[1], record + index, 1), 1, NULL);
	}

	char buffer[BLOCKING_TEST_BUFFER_SIZE];
	ssize_t received = -1;
	unsigned int calls = 0;
	while ((received < 0) && (calls < size)) {
		errno = 0;
		received = tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer));
		if (received < 0) test_check_int_eq (errno, EAGAIN, NULL);

		calls += 1;
	}

	test_check_long_int_eq ((long) received, (long) strlen (blocking_test_hello), NULL);
	test_check_int_eq (memcmp (buffer, blocking_test_hello, strlen (blocking_test_hello)), 0, NULL);

	// each call took the bytes of its turns and no more
	test_check_unsigned_eq (
		calls, (unsigned int) (((size - 1) / TLS_BLOCKING_EMPTY_TURNS) + 1), "a receive read more than its turns"
	);

	raw_tls_delete (raw);
	blocking_pair_delete (&pair);

}

// the bytes of a record that a thread writes one by one, as fast as its socket takes them
typedef struct BlockingFlood {

	int fd;
	const char *bytes;
	size_t size;
	size_t written;

} BlockingFlood;

static void *blocking_flood_thread (void *flood_ptr) {

	BlockingFlood *flood = (BlockingFlood *) flood_ptr;

	while (
		(flood->written < flood->size)
		&& (send (flood->fd, flood->bytes + flood->written, 1, MSG_NOSIGNAL) == 1)
	) {
		flood->written += 1;
	}

	return NULL;

}

// a peer that never stops sending bytes that give no plaintext: the receive that waits ends at its deadline,
// with the socket still ready
static void test_blocking_receive_dripped_deadline (void) {

	BlockingPair pair;
	blocking_pair_create_typed (&pair, false, SOCK_SEQPACKET);

	RawTls *raw = blocking_raw_create ();
	blocking_raw_handshake (&pair, raw, NULL);

	char *data = blocking_pattern (TLS_RECORD_PLAINTEXT_SIZE);
	char *record = (char *) malloc (TLS_INPUT_READ_SIZE);
	test_check_ptr (record);

	BlockingFlood flood = { pair.fds[1], record, 0, 0 };
	flood.size = blocking_raw_record (raw, data, TLS_RECORD_PLAINTEXT_SIZE, record, TLS_INPUT_READ_SIZE);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, blocking_flood_thread, &flood), 0, NULL);

	// the socket is full by now: every read of the receive finds a byte
	blocking_pause (BLOCKING_TEST_PAUSE);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_TINY);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];

	errno = 0;
	test_check_long_int_eq (
		(long) tls_blocking_receive_until (pair.server, NULL, buffer, sizeof (buffer), &deadline), -1,
		"the receive went on after its deadline, until the record was whole"
	);

	test_check_int_eq (errno, EAGAIN, NULL);
	test_check (
		blocking_elapsed (&start) < test_milliseconds (BLOCKING_TEST_SHORT_MOST),
		"the receive did not give up at its deadline"
	);

	test_check_int_eq (shutdown (pair.fds[1], SHUT_WR), 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	free (record);
	free (data);

	raw_tls_delete (raw);
	blocking_pair_delete (&pair);

}

// a peer that leaves in the middle of a record: a receive ends with 0, at once and every time, waiting or not
static void test_blocking_receive_ended (void) {

	for (unsigned int wait = 0; wait < BLOCKING_TEST_TWICE; wait++) {
		BlockingPair pair;
		blocking_pair_create (&pair, false);

		RawTls *raw = blocking_raw_create ();
		blocking_raw_handshake (&pair, raw, NULL);

		char record[BLOCKING_TEST_BUFFER_SIZE];
		const size_t size = blocking_raw_record (
			raw, blocking_test_hello, strlen (blocking_test_hello), record, sizeof (record)
		);

		test_check_long_int_eq ((long) write (pair.fds[1], record, size / 2), (long) (size / 2), NULL);
		test_check_int_eq (shutdown (pair.fds[1], SHUT_WR), 0, NULL);

		struct timespec start = { 0, 0 };
		(void) clock_gettime (CLOCK_MONOTONIC, &start);

		struct timespec deadline;
		blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

		char buffer[BLOCKING_TEST_BUFFER_SIZE];
		for (unsigned int call = 0; call < BLOCKING_TEST_TWICE; call++) {
			errno = 0;
			const ssize_t received = wait ?
				tls_blocking_receive_until (pair.server, NULL, buffer, sizeof (buffer), &deadline) :
				tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer));

			test_check_long_int_eq ((long) received, 0, "a peer that left in a record is not an end");
		}

		test_check (
			blocking_elapsed (&start) < test_milliseconds (BLOCKING_TEST_SHORT_MOST),
			"the receive waited for a peer that left"
		);

		raw_tls_delete (raw);
		blocking_pair_delete (&pair);
	}

}

// a peer that asks for key updates and never reads their answers: what the cerver could not send waits up to
// the most that its output holds, and then the session fails; it never grows past it
static void test_blocking_receive_output_capped (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	const int room = BLOCKING_TEST_SOCKET_BUFFER;
	test_check_int_eq (setsockopt (pair.fds[0], SOL_SOCKET, SO_SNDBUF, &room, sizeof (room)), 0, NULL);

	RawTls *raw = blocking_raw_create ();
	blocking_raw_handshake (&pair, raw, NULL);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];
	size_t most = 0;
	ssize_t received = 1;
	unsigned int rounds = 0;
	while ((received == 1) && (rounds < BLOCKING_TEST_UPDATES_MAX)) {
		test_check_true (raw_tls_key_update (raw, true));
		test_check_int_eq (raw_tls_write (raw, blocking_test_hello, 1), RAW_TLS_STEP_DONE, NULL);
		(void) blocking_raw_flush (raw, pair.fds[1]);

		errno = 0;
		received = tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer));

		const size_t waiting = tls_connection_output_waiting (pair.server->connection);
		test_check (waiting <= TLS_OUTPUT_MAX_SIZE, "the output grew past the most that it holds");
		if (waiting > most) most = waiting;

		rounds += 1;
	}

	test_check_long_int_eq ((long) received, -1, "the session never failed");
	test_check_int_eq (errno, ECONNRESET, NULL);
	test_check (most > TLS_OUTPUT_MARK, "the session failed before its output filled");

	raw_tls_delete (raw);
	blocking_pair_delete (&pair);

}

// a socket that has another reader is not read: its bytes stay for the one that it has now
static void test_blocking_receive_reader (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	test_check_true (blocking_send_pattern (pair.client, BLOCKING_TEST_SMALL_SIZE));

	int reader = 0;
	tls_blocking_reader_set (pair.server, &reader);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];

	errno = 0;
	test_check_long_int_eq ((long) tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer)), -1, NULL);
	test_check_int_eq (errno, EAGAIN, NULL);
	test_check_false (tls_blocking_pending (pair.server));

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);
	test_check_long_int_eq (
		(long) tls_blocking_receive_until (pair.server, &reader, buffer, sizeof (buffer), &deadline),
		BLOCKING_TEST_SMALL_SIZE, NULL
	);

	blocking_pair_delete (&pair);

}

// a peer that never reads: the send gives up at its deadline and tells how much it saw leave
static void test_blocking_send_deadline (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	char *data = blocking_pattern (BLOCKING_TEST_LARGE_SIZE);
	struct iovec part = { data, BLOCKING_TEST_LARGE_SIZE };

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_SHORT);

	size_t sent = 0;
	int error = 0;
	test_check_unsigned_eq (tls_blocking_send_vector_until (pair.server, &part, 1, &deadline, &sent, &error), 1, NULL);
	test_check_int_eq (error, EAGAIN, NULL);
	test_check (sent < BLOCKING_TEST_LARGE_SIZE, "a send that failed told that every byte left");
	test_check (sent > 0, "a send that filled the socket told that nothing left");

	const unsigned int elapsed = blocking_elapsed (&start);
	test_check (elapsed >= (BLOCKING_TEST_SHORT / 2), "the send gave up before its deadline");
	test_check (elapsed < test_milliseconds (BLOCKING_TEST_SHORT_MOST), "the send did not give up at its deadline");

	free (data);

	blocking_pair_delete (&pair);

}

// a file is read, encrypted and sent from an offset; one that ends before fails without an errno
static void test_blocking_send_file (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	char *data = blocking_pattern (BLOCKING_TEST_FILE_SIZE);
	char path[] = BLOCKING_TEST_FILE_TEMPLATE;
	const int file_fd = mkstemp (path);
	test_check (file_fd >= 0, "the file of the test was not created");

	FILE *file = fdopen (file_fd, "w+");
	test_check_ptr (file);
	test_check_unsigned_eq ((unsigned int) fwrite (data, 1, BLOCKING_TEST_FILE_SIZE, file), BLOCKING_TEST_FILE_SIZE, NULL);
	test_check_int_eq (fflush (file), 0, NULL);
	free (data);

	BlockingEnd end = { pair.client, BLOCKING_TEST_FILE_SIZE, false };
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, blocking_reader_thread, &end), 0, NULL);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	off_t offset = 0;
	size_t sent = 0;
	int error = 0;
	test_check_unsigned_eq (
		tls_blocking_send_file_until (
			pair.server, fileno (file), &offset, BLOCKING_TEST_FILE_SIZE, 0, &deadline, &sent, &error
		), 0, NULL
	);

	test_check_unsigned_eq ((unsigned int) sent, BLOCKING_TEST_FILE_SIZE, NULL);
	test_check_long_int_eq ((long) offset, BLOCKING_TEST_FILE_SIZE, NULL);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_true (end.succeeded);

	// nothing is left of the file
	error = -1;
	test_check_unsigned_eq (
		tls_blocking_send_file_until (
			pair.server, fileno (file), &offset, BLOCKING_TEST_SMALL_SIZE, 0, &deadline, &sent, &error
		), 1, NULL
	);

	test_check_int_eq (error, 0, NULL);
	test_check_unsigned_eq ((unsigned int) sent, 0, NULL);

	// without an offset the file is read from where it is
	test_check_long_int_eq ((long) lseek (fileno (file), 0, SEEK_SET), 0, NULL);

	BlockingEnd small = { pair.client, BLOCKING_TEST_SMALL_SIZE, false };
	test_check_int_eq (pthread_create (&thread, NULL, blocking_reader_thread, &small), 0, NULL);

	test_check_unsigned_eq (
		tls_blocking_send_file_until (
			pair.server, fileno (file), NULL, BLOCKING_TEST_SMALL_SIZE, 0, &deadline, &sent, &error
		), 0, NULL
	);

	test_check_unsigned_eq ((unsigned int) sent, BLOCKING_TEST_SMALL_SIZE, NULL);
	test_check_long_int_eq ((long) lseek (fileno (file), 0, SEEK_CUR), BLOCKING_TEST_SMALL_SIZE, NULL);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_true (small.succeeded);

	(void) fclose (file);
	(void) unlink (path);

	blocking_pair_delete (&pair);

}

// a piece of the file that is lost or sent twice changes what comes after it: each block is different
static char blocking_idle_byte (const size_t index) {

	return (char) ((index + (index / BLOCKING_TEST_IDLE_BLOCK)) & UINT8_MAX);

}

static int blocking_idle_file_create (char *path) {

	const int file_fd = mkstemp (path);
	test_check (file_fd > -1, NULL);

	char *bytes = (char *) malloc (BLOCKING_TEST_IDLE_FILE_SIZE);
	test_check_ptr (bytes);
	for (size_t index = 0; index < BLOCKING_TEST_IDLE_FILE_SIZE; index++) bytes[index] = blocking_idle_byte (index);

	test_check (write (file_fd, bytes, BLOCKING_TEST_IDLE_FILE_SIZE) == (ssize_t) BLOCKING_TEST_IDLE_FILE_SIZE, NULL);
	test_check (!lseek (file_fd, 0, SEEK_SET), NULL);
	free (bytes);

	return file_fd;

}

static bool blocking_idle_bytes_check (const char *bytes, const size_t size, const size_t start) {

	bool valid = true;
	for (size_t index = 0; valid && (index < size); index++) valid = (bytes[index] == blocking_idle_byte (start + index));

	return valid;

}

static void *blocking_slow_reader_thread (void *end_ptr) {

	BlockingEnd *end = (BlockingEnd *) end_ptr;

	size_t total = 0;
	end->succeeded = true;
	while (end->succeeded && (total < end->size)) {
		blocking_pause (BLOCKING_TEST_DRIP);

		struct timespec deadline;
		blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

		char buffer[BLOCKING_TEST_BUFFER_SIZE];
		const ssize_t received = tls_blocking_receive_until (
			end->blocking, NULL, buffer, sizeof (buffer), &deadline
		);

		end->succeeded = (received > 0) && blocking_idle_bytes_check (buffer, (size_t) received, total);
		if (end->succeeded) total += (size_t) received;
	}

	return NULL;

}

// a file with a limit ends when its peer takes nothing in that time, long before its deadline, and a peer that is slow
// gets all of it
static void blocking_send_file_idle (const bool reads) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	char path[] = BLOCKING_TEST_FILE_TEMPLATE;
	const int file_fd = blocking_idle_file_create (path);

	BlockingEnd end = { pair.client, BLOCKING_TEST_IDLE_FILE_SIZE, false };
	pthread_t thread = 0;
	if (reads) test_check_int_eq (pthread_create (&thread, NULL, blocking_slow_reader_thread, &end), 0, NULL);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	size_t sent = 0;
	int error = 0;
	const u8 result = tls_blocking_send_file_until (
		pair.server, file_fd, NULL, BLOCKING_TEST_IDLE_FILE_SIZE,
		test_milliseconds (BLOCKING_TEST_IDLE), &deadline, &sent, &error
	);
	const unsigned int elapsed = blocking_elapsed (&start);

	if (reads) {
		test_check_unsigned_eq (result, 0, "a peer that reads lost its file");
		test_check (elapsed > test_milliseconds (BLOCKING_TEST_IDLE), "the peer was not slow");
		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
		test_check_true (end.succeeded);
	}

	else {
		test_check_unsigned_eq (result, 1, NULL);
		test_check_int_eq (error, EAGAIN, NULL);
		test_check (elapsed < test_milliseconds (BLOCKING_TEST_DEADLINE), "the send waited until its deadline");
	}

	(void) close (file_fd);
	(void) unlink (path);

	blocking_pair_delete (&pair);

}

static void test_blocking_send_file_idle (void) {

	blocking_send_file_idle (false);
	blocking_send_file_idle (true);

}

#pragma endregion

#pragma region end

// the close_notify of an end is what the other one reads as its end, and a second close writes nothing
static void test_blocking_end_closed (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, false);

	RawTls *raw = blocking_raw_create ();
	blocking_raw_handshake (&pair, raw, NULL);

	tls_blocking_close (pair.server);

	blocking_raw_fill (raw, pair.fds[1]);

	char buffer[BLOCKING_TEST_BUFFER_SIZE] = { 0 };
	size_t read = 0;
	test_check_int_eq (raw_tls_read (raw, buffer, sizeof (buffer), &read), RAW_TLS_STEP_CLOSED, NULL);

	// a second close writes nothing
	tls_blocking_close (pair.server);

	char byte = 0;
	test_check_long_int_eq ((long) recv (pair.fds[1], &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT), -1, NULL);

	// the one of the client ends the receive of the cerver
	raw_tls_close (raw);
	(void) blocking_raw_flush (raw, pair.fds[1]);

	test_check_long_int_eq ((long) tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer)), 0, NULL);

	// nothing more is sent
	struct iovec part = { buffer, sizeof (buffer) };
	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	int error = 0;
	test_check_unsigned_eq (tls_blocking_send_vector_until (pair.server, &part, 1, &deadline, NULL, &error), 1, NULL);
	test_check_int_eq (error, EPIPE, NULL);

	raw_tls_delete (raw);
	blocking_pair_delete (&pair);

}

// a peer that leaves without its close_notify also ends the receive, the one that waits included
static void test_blocking_end_truncated (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	// only its writes end: a close with the tickets of the cerver still in its socket would be a reset
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, blocking_shutdown_thread, &pair.fds[1]), 0, NULL);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];
	test_check_long_int_eq (
		(long) tls_blocking_receive_until (pair.server, NULL, buffer, sizeof (buffer), &deadline), 0, NULL
	);

	test_check (blocking_elapsed (&start) >= (BLOCKING_TEST_PAUSE / 2), "the receive did not wait for its peer");
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_long_int_eq ((long) tls_blocking_receive (pair.server, NULL, buffer, sizeof (buffer)), 0, NULL);

	blocking_pair_delete (&pair);

}

// once the socket was taken out nothing reaches it: the fd can be of another connection by then
static void test_blocking_end_detached (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	char buffer[BLOCKING_TEST_BUFFER_SIZE] = { 0 };

	// what the cerver wrote after its handshake (its tickets) is taken out of the socket of the client
	while (recv (pair.fds[1], buffer, sizeof (buffer), MSG_DONTWAIT) > 0);

	test_check_true (blocking_send_pattern (pair.client, BLOCKING_TEST_SMALL_SIZE));

	tls_blocking_detach (pair.server);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	errno = 0;
	test_check_long_int_eq (
		(long) tls_blocking_receive_until (pair.server, NULL, buffer, sizeof (buffer), &deadline), -1, NULL
	);
	test_check_int_eq (errno, EBADF, NULL);

	struct iovec part = { buffer, sizeof (buffer) };
	int error = 0;
	test_check_unsigned_eq (tls_blocking_send_vector_until (pair.server, &part, 1, &deadline, NULL, &error), 1, NULL);
	test_check_int_eq (error, EBADF, NULL);

	tls_blocking_close (pair.server);

	// the bytes of the client are still in the socket, and nothing was written to it
	test_check (recv (pair.fds[0], buffer, sizeof (buffer), MSG_DONTWAIT) > 0, "a detached connection read its socket");
	test_check_long_int_eq ((long) recv (pair.fds[1], buffer, sizeof (buffer), MSG_DONTWAIT), -1, NULL);

	blocking_pair_delete (&pair);

}

#pragma endregion

// what a thread that waits for a socket got
typedef struct BlockingWaiter {

	TlsBlocking *blocking;
	ssize_t received;
	int error;

} BlockingWaiter;

static void *blocking_waiter_thread (void *waiter_ptr) {

	BlockingWaiter *waiter = (BlockingWaiter *) waiter_ptr;

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];

	errno = 0;
	waiter->received = tls_blocking_receive_until (waiter->blocking, NULL, buffer, sizeof (buffer), &deadline);
	waiter->error = errno;

	return NULL;

}

// a thread that sleeps in its wait when the socket is taken out, without a shutdown that wakes it: it ends in
// a piece of its wait, long before its deadline, and tells that it was not a deadline
static void test_blocking_end_detached_waiting (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	BlockingWaiter waiter = { pair.server, 0, 0 };
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, blocking_waiter_thread, &waiter), 0, NULL);

	blocking_pause (BLOCKING_TEST_PAUSE);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	tls_blocking_detach (pair.server);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_long_int_eq ((long) waiter.received, -1, NULL);
	test_check_int_eq (waiter.error, EBADF, NULL);
	test_check (
		blocking_elapsed (&start) < test_milliseconds (BLOCKING_TEST_SHORT_MOST), "the wait went on without its socket"
	);

	blocking_pair_delete (&pair);

}

// a socket that takes nothing more, with less than the mark of the output to send: the send waits in its last
// flush, and gives up at its deadline
static void test_blocking_send_flush_deadline (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	// the socket is filled with what its peer never reads
	char filler[BLOCKING_TEST_BUFFER_SIZE] = { 0 };
	while (send (pair.fds[0], filler, sizeof (filler), MSG_DONTWAIT) > 0);

	char data[BLOCKING_TEST_SMALL_SIZE] = { 0 };
	struct iovec part = { data, sizeof (data) };

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_SHORT);

	size_t sent = sizeof (data);
	int error = 0;
	test_check_unsigned_eq (tls_blocking_send_vector_until (pair.server, &part, 1, &deadline, &sent, &error), 1, NULL);
	test_check_int_eq (error, EAGAIN, NULL);
	test_check_unsigned_eq ((unsigned int) sent, 0, NULL);

	const unsigned int elapsed = blocking_elapsed (&start);
	test_check (elapsed >= (BLOCKING_TEST_SHORT / 2), "the send gave up before its deadline");
	test_check (elapsed < test_milliseconds (BLOCKING_TEST_SHORT_MOST), "the send did not give up at its deadline");

	blocking_pair_delete (&pair);

}

#pragma region socket

// the socket of the cerver of a pair, with its TLS: the socket owns both from now on
static Socket *blocking_socket_create (BlockingPair *pair) {

	Socket *socket = socket_create (pair->fds[0]);
	test_check_ptr (socket);

	socket_tls_set (socket, pair->server);
	test_check_ptr_eq (socket->tls, pair->server);

	pair->server = NULL;
	pair->fds[0] = -1;

	return socket;

}

static void blocking_socket_timeout (const Socket *socket, const unsigned int milliseconds) {

	const unsigned int scaled = test_milliseconds (milliseconds);

	struct timeval limit;
	limit.tv_sec = (time_t) (scaled / BLOCKING_TEST_MILLISECONDS);
	limit.tv_usec = (suseconds_t) ((scaled % BLOCKING_TEST_MILLISECONDS) * BLOCKING_TEST_MICROSECONDS);

	test_check_int_eq (setsockopt (socket->sock_fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit)), 0, NULL);

}

// a socket with TLS gives the plaintext of its peer, tells what its fd will not report, and a read that waits
// ends at the timeout of its fd
static void test_socket_receive (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	Socket *socket = blocking_socket_create (&pair);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];

	test_check_false (socket_pending (socket));

	errno = 0;
	test_check_long_int_eq ((long) socket_receive (socket, buffer, sizeof (buffer), MSG_DONTWAIT), -1, NULL);
	test_check_int_eq (errno, EAGAIN, NULL);

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	blocking_socket_timeout (socket, BLOCKING_TEST_SHORT);

	errno = 0;
	test_check_long_int_eq ((long) socket_receive (socket, buffer, sizeof (buffer), 0), -1, NULL);
	test_check_int_eq (errno, EAGAIN, NULL);

	const unsigned int elapsed = blocking_elapsed (&start);
	test_check (elapsed >= (BLOCKING_TEST_SHORT / 2), "the read gave up before the timeout of its fd");
	test_check (elapsed < test_milliseconds (BLOCKING_TEST_SHORT_MOST), "the read did not end at the timeout of its fd");

	// a record that is read in pieces: what is left of it is pending, and the fd has nothing
	test_check_true (blocking_send_pattern (pair.client, BLOCKING_TEST_BUFFER_SIZE));

	size_t total = 0;
	while (total < BLOCKING_TEST_BUFFER_SIZE) {
		const ssize_t received = socket_receive (socket, buffer, BLOCKING_TEST_SMALL_SIZE, 0);
		test_check (received > 0, "the socket did not give the plaintext of its peer");

		for (ssize_t index = 0; index < received; index++, total++) {
			test_check_int_eq (buffer[index], (char) (total % BLOCKING_TEST_PATTERN_SIZE), NULL);
		}

		if (total == (BLOCKING_TEST_SMALL_SIZE * 2)) {
			test_check_true (socket_pending (socket));

			char byte = 0;
			errno = 0;
			test_check_long_int_eq ((long) recv (socket->sock_fd, &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT), -1, NULL);
			test_check_int_eq (errno, EAGAIN, NULL);
		}
	}

	test_check_false (socket_pending (socket));

	socket_delete (socket);
	blocking_pair_delete (&pair);

}

// a peer that never stops sending bytes without plaintext: the read of the socket still ends at the timeout of
// its fd, that is counted once
static void test_socket_receive_dripped (void) {

	BlockingPair pair;
	blocking_pair_create_typed (&pair, false, SOCK_SEQPACKET);

	RawTls *raw = blocking_raw_create ();
	blocking_raw_handshake (&pair, raw, NULL);

	const int peer = pair.fds[1];
	Socket *socket = blocking_socket_create (&pair);

	char *data = blocking_pattern (TLS_RECORD_PLAINTEXT_SIZE);
	char *record = (char *) malloc (TLS_INPUT_READ_SIZE);
	test_check_ptr (record);

	BlockingFlood flood = { peer, record, 0, 0 };
	flood.size = blocking_raw_record (raw, data, TLS_RECORD_PLAINTEXT_SIZE, record, TLS_INPUT_READ_SIZE);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, blocking_flood_thread, &flood), 0, NULL);

	blocking_pause (BLOCKING_TEST_PAUSE);

	blocking_socket_timeout (socket, BLOCKING_TEST_TINY);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];

	errno = 0;
	test_check_long_int_eq (
		(long) socket_receive (socket, buffer, sizeof (buffer), 0), -1,
		"the read went on after the timeout of its fd, until the record was whole"
	);

	test_check_int_eq (errno, EAGAIN, NULL);

	test_check_int_eq (shutdown (peer, SHUT_WR), 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	free (record);
	free (data);

	raw_tls_delete (raw);
	socket_delete (socket);
	blocking_pair_delete (&pair);

}

// the sends of a socket with TLS leave encrypted: its peer reads their plaintext
static void test_socket_send (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	Socket *socket = blocking_socket_create (&pair);

	char *data = blocking_pattern (BLOCKING_TEST_FILE_SIZE);

	size_t sent = 0;
	int error = 0;

	(void) pthread_mutex_lock (socket->write_mutex);
	test_check_unsigned_eq (
		socket_send_buffer (socket, data, BLOCKING_TEST_BUFFER_SIZE, 0, 0, &sent, &error), 0, NULL
	);
	(void) pthread_mutex_unlock (socket->write_mutex);

	test_check_unsigned_eq ((unsigned int) sent, BLOCKING_TEST_BUFFER_SIZE, NULL);
	test_check_int_eq (error, 0, NULL);
	test_check_true (blocking_receive_pattern (pair.client, BLOCKING_TEST_BUFFER_SIZE));

	char path[] = BLOCKING_TEST_FILE_TEMPLATE;
	const int file_fd = mkstemp (path);
	test_check (file_fd >= 0, "the file of the test was not made");
	test_check_long_int_eq (
		(long) write (file_fd, data, BLOCKING_TEST_BUFFER_SIZE), (long) BLOCKING_TEST_BUFFER_SIZE, NULL
	);

	off_t offset = 0;
	sent = 0;

	(void) pthread_mutex_lock (socket->write_mutex);
	test_check_unsigned_eq (
		socket_send_file_until (socket, file_fd, &offset, BLOCKING_TEST_BUFFER_SIZE, NULL, &sent, &error), 0, NULL
	);
	(void) pthread_mutex_unlock (socket->write_mutex);

	test_check_unsigned_eq ((unsigned int) sent, BLOCKING_TEST_BUFFER_SIZE, NULL);
	test_check_long_int_eq ((long) offset, (long) BLOCKING_TEST_BUFFER_SIZE, NULL);
	test_check_true (blocking_receive_pattern (pair.client, BLOCKING_TEST_BUFFER_SIZE));

	(void) close (file_fd);
	(void) unlink (path);

	free (data);

	socket_delete (socket);
	blocking_pair_delete (&pair);

}

// a send of a socket with TLS that a thread does as the library does it, with the write mutex
typedef struct BlockingSocketSend {

	Socket *socket;
	const char *data;
	size_t sent;
	int error;
	u8 result;
	bool ended;

} BlockingSocketSend;

static void *blocking_socket_send_thread (void *send_ptr) {

	BlockingSocketSend *send = (BlockingSocketSend *) send_ptr;

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);

	(void) pthread_mutex_lock (send->socket->write_mutex);
	send->result = socket_send_buffer_until (
		send->socket, send->data, BLOCKING_TEST_LARGE_SIZE, MSG_NOSIGNAL, &deadline, &send->sent, &send->error
	);
	(void) pthread_mutex_unlock (send->socket->write_mutex);

	__atomic_store_n (&send->ended, true, __ATOMIC_RELEASE);

	return NULL;

}

// a close while another thread is blocked in a send whose peer reads nothing: the close wakes it up instead of
// waiting for its deadline, the send fails, and nothing of it reaches the connection that takes the fd
static void test_socket_close_sending (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	Socket *socket = blocking_socket_create (&pair);
	const int fd = socket->sock_fd;

	char *data = blocking_pattern (BLOCKING_TEST_LARGE_SIZE);
	BlockingSocketSend send = { socket, data, 0, 0, 0, false };

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, blocking_socket_send_thread, &send), 0, NULL);

	// until the socket has no room: the send waits for it
	struct pollfd poll_fd = { .fd = fd, .events = POLLOUT, .revents = 0 };
	const double limit = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while ((poll (&poll_fd, 1, 0) > 0) && (test_wait_now () < limit)) (void) sched_yield ();

	blocking_pause (BLOCKING_TEST_PAUSE);
	test_check_false (__atomic_load_n (&send.ended, __ATOMIC_ACQUIRE));

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	test_check_int_eq (socket_close (socket), 0, NULL);
	test_check (
		blocking_elapsed (&start) < test_milliseconds (BLOCKING_TEST_SHORT_MOST),
		"the close waited for the deadline of the send"
	);

	test_check_int_eq (socket->sock_fd, -1, NULL);

	int others[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, others), 0, NULL);
	test_check ((others[0] == fd) || (others[1] == fd), "the fd of the socket was not taken again");

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (send.result, 1, "a send that was cut told that it ended");
	test_check (send.sent < BLOCKING_TEST_LARGE_SIZE, "a send that was cut told that every byte left");

	char byte = 0;
	const int other_peer = (others[0] == fd) ? others[1] : others[0];
	test_check_long_int_eq (
		(long) recv (other_peer, &byte, sizeof (byte), MSG_DONTWAIT), -1,
		"the send wrote to the connection that took the fd"
	);

	(void) close (others[0]);
	(void) close (others[1]);

	socket_delete (socket);

	free (data);

	blocking_pair_delete (&pair);

}

// the close of a socket with TLS tells its peer with a close_notify, and its TLS lets go of the fd before it is
// closed: a thread that still has the socket never reads the connection that took the fd
static void test_socket_close (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	Socket *socket = blocking_socket_create (&pair);
	const int fd = socket->sock_fd;

	test_check_int_eq (socket_close (socket), 0, NULL);
	test_check_int_eq (socket->sock_fd, -1, NULL);

	char buffer[BLOCKING_TEST_BUFFER_SIZE];

	struct timespec deadline;
	blocking_deadline (&deadline, BLOCKING_TEST_DEADLINE);
	test_check_long_int_eq (
		(long) tls_blocking_receive_until (pair.client, NULL, buffer, sizeof (buffer), &deadline), 0, NULL
	);

	// the end that its peer read is a close_notify, not a connection that was cut
	size_t read = 0;
	test_check_int_eq (
		tls_connection_read (pair.client->connection, buffer, sizeof (buffer), &read), TLS_STEP_CLOSED,
		"the socket closed without its close_notify"
	);

	// another connection takes the fd, with bytes to read
	int others[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, others), 0, NULL);
	test_check ((others[0] == fd) || (others[1] == fd), "the fd of the socket was not taken again");

	const int other_peer = (others[0] == fd) ? others[1] : others[0];
	test_check_long_int_eq (
		(long) write (other_peer, blocking_test_hello, strlen (blocking_test_hello)),
		(long) strlen (blocking_test_hello), NULL
	);

	errno = 0;
	test_check_long_int_eq ((long) socket_receive (socket, buffer, sizeof (buffer), MSG_DONTWAIT), -1, NULL);
	test_check_int_eq (errno, EBADF, NULL);

	test_check_long_int_eq (
		(long) recv (fd, buffer, sizeof (buffer), MSG_DONTWAIT), (long) strlen (blocking_test_hello),
		"the socket that was closed read the bytes of another connection"
	);

	// a second close does nothing
	test_check_int_eq (socket_close (socket), 0, NULL);

	(void) close (others[0]);
	(void) close (others[1]);

	socket_delete (socket);
	blocking_pair_delete (&pair);

}

// a socket that takes another fd starts in the clear: its TLS was the one of the fd that left, and it is
// deleted with what it held
static void test_socket_replace (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	Socket *socket = blocking_socket_create (&pair);

	// more than a record: the TLS holds the bytes of the ones that it has not read when it is deleted
	test_check_true (blocking_send_pattern (pair.client, BLOCKING_TEST_FILE_SIZE));

	char buffer[BLOCKING_TEST_BUFFER_SIZE];
	test_check (socket_receive (socket, buffer, BLOCKING_TEST_SMALL_SIZE, 0) > 0, NULL);

	int others[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, others), 0, NULL);

	socket_replace (socket, others[0]);

	test_check_null_ptr (socket->tls);
	test_check_int_eq (socket->sock_fd, others[0], NULL);

	TlsStats stats;
	tls_counters_copy (&pair.server_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.held_bytes, 0, "the TLS of the fd that left was not deleted");

	test_check_long_int_eq (
		(long) write (others[1], blocking_test_hello, strlen (blocking_test_hello)),
		(long) strlen (blocking_test_hello), NULL
	);

	test_check_long_int_eq (
		(long) socket_receive (socket, buffer, sizeof (buffer), 0), (long) strlen (blocking_test_hello), NULL
	);

	test_check_int_eq (memcmp (buffer, blocking_test_hello, strlen (blocking_test_hello)), 0, NULL);

	(void) close (others[1]);

	(void) socket_close (socket);
	socket_delete (socket);
	blocking_pair_delete (&pair);

}

// the TLS of a socket is deleted with its last reference, with what it held
static void test_socket_delete (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	Socket *socket = blocking_socket_create (&pair);
	const int fd = socket->sock_fd;

	test_check_true (blocking_send_pattern (pair.client, BLOCKING_TEST_FILE_SIZE));

	char buffer[BLOCKING_TEST_BUFFER_SIZE];
	test_check (socket_receive (socket, buffer, BLOCKING_TEST_SMALL_SIZE, 0) > 0, NULL);

	TlsStats stats;
	tls_counters_copy (&pair.server_counters, &stats);
	test_check (stats.held_bytes > 0, "the TLS of the socket holds nothing");

	(void) socket_reference (socket);
	socket_delete (socket);

	tls_counters_copy (&pair.server_counters, &stats);
	test_check (stats.held_bytes > 0, "the TLS was deleted with a reference left");

	socket_delete (socket);

	// blocking_pair_delete () checks that nothing is held anymore
	(void) close (fd);
	blocking_pair_delete (&pair);

}

// how many sockets each thread of the test of the queue pushes, and how many times each one
#define BLOCKING_TEST_QUEUE_SOCKETS			64
#define BLOCKING_TEST_QUEUE_PUSHES			16

typedef struct BlockingPusher {

	SocketReader *reader;
	Socket **sockets;
	// the threads that ended, with __atomic
	unsigned int ended;

} BlockingPusher;

static void *blocking_pusher_thread (void *pusher_ptr) {

	BlockingPusher *pusher = (BlockingPusher *) pusher_ptr;

	for (unsigned int push = 0; push < BLOCKING_TEST_QUEUE_PUSHES; push++) {
		for (unsigned int index = 0; index < BLOCKING_TEST_QUEUE_SOCKETS; index++) {
			socket_reader_push (pusher->reader, pusher->sockets[index]);
		}
	}

	(void) __atomic_add_fetch (&pusher->ended, 1, __ATOMIC_RELEASE);

	return NULL;

}

static bool blocking_reader_awake (const SocketReader *reader) {

	struct pollfd poll_fd = { .fd = reader->wake_fd, .events = POLLIN, .revents = 0 };

	return poll (&poll_fd, 1, 0) > 0;

}

// takes what waits in the queue and releases it; returns how many sockets it had
static unsigned int blocking_reader_empty (SocketReader *reader) {

	unsigned int count = 0;

	Socket *socket = socket_reader_take (reader);
	while (socket) {
		Socket *next = socket_reader_next (socket);

		socket_delete (socket);
		count += 1;

		socket = next;
	}

	return count;

}

// the queue of a reader: a socket waits in it once, with a reference, however many times it is pushed and from
// however many threads; it can be pushed again once it was taken, and the end of the queue releases what is left
static void test_socket_reader_queue (void) {

	SocketReader reader;
	test_check_unsigned_eq (socket_reader_init (&reader), 0, NULL);

	test_check_false (blocking_reader_awake (&reader));
	test_check_null_ptr (socket_reader_take (&reader));

	Socket *sockets[BLOCKING_TEST_QUEUE_SOCKETS];
	for (unsigned int index = 0; index < BLOCKING_TEST_QUEUE_SOCKETS; index++) {
		sockets[index] = (Socket *) socket_create_empty ();
		test_check_ptr (sockets[index]);
	}

	socket_reader_push (&reader, sockets[0]);
	socket_reader_push (&reader, sockets[0]);
	socket_reader_push (&reader, sockets[1]);

	test_check_true (blocking_reader_awake (&reader));
	test_check_unsigned_eq (sockets[0]->references, 2, "a socket that is queued twice took two references");

	socket_reader_drain (&reader);
	test_check_false (blocking_reader_awake (&reader));

	// in the order of their first push
	Socket *first = socket_reader_take (&reader);
	test_check_ptr_eq (first, sockets[0]);

	Socket *second = socket_reader_next (first);
	test_check_ptr_eq (second, sockets[1]);
	test_check_null_ptr (socket_reader_next (second));

	// taken, they can be queued again
	socket_reader_push (&reader, sockets[0]);
	test_check_unsigned_eq (sockets[0]->references, 3, NULL);

	socket_delete (first);
	socket_delete (second);

	test_check_unsigned_eq (blocking_reader_empty (&reader), 1, NULL);
	test_check_unsigned_eq (sockets[0]->references, 1, NULL);

	BlockingPusher pusher = { &reader, sockets, 0 };
	pthread_t threads[BLOCKING_TEST_ENDS];
	for (unsigned int index = 0; index < BLOCKING_TEST_ENDS; index++) {
		test_check_int_eq (pthread_create (&threads[index], NULL, blocking_pusher_thread, &pusher), 0, NULL);
	}

	// taken while they push, until the last one ended: every socket comes out at least once, never twice in the
	// same list
	unsigned int taken = 0;
	while (__atomic_load_n (&pusher.ended, __ATOMIC_ACQUIRE) < BLOCKING_TEST_ENDS) {
		const unsigned int count = blocking_reader_empty (&reader);
		test_check (count <= BLOCKING_TEST_QUEUE_SOCKETS, "a socket waited twice in the queue");

		taken += count;

		// the threads that push get the processor: under valgrind only one thread runs at a time
		if (!count) (void) sched_yield ();
	}

	for (unsigned int index = 0; index < BLOCKING_TEST_ENDS; index++) {
		test_check_int_eq (pthread_join (threads[index], NULL), 0, NULL);
	}

	taken += blocking_reader_empty (&reader);
	test_check (taken >= BLOCKING_TEST_QUEUE_SOCKETS, "a socket that was pushed never came out");

	for (unsigned int index = 0; index < BLOCKING_TEST_QUEUE_SOCKETS; index++) {
		test_check_unsigned_eq (sockets[index]->references, 1, "the queue kept a reference");
	}

	// what still waits when the queue ends is released
	socket_reader_push (&reader, sockets[0]);
	socket_reader_push (&reader, sockets[1]);
	socket_reader_end (&reader);

	test_check_unsigned_eq (sockets[0]->references, 1, NULL);
	test_check_unsigned_eq (sockets[1]->references, 1, NULL);
	test_check_null_ptr (sockets[0]->reader_next);

	for (unsigned int index = 0; index < BLOCKING_TEST_QUEUE_SOCKETS; index++) {
		socket_delete (sockets[index]);
	}

}

// a socket with TLS has one reader: the thread of another one reads nothing of it, and the one that it is given
// to finds it in its queue, with what its peer already sent
static void test_socket_reader_assign (void) {

	BlockingPair pair;
	blocking_pair_create (&pair, true);
	blocking_pair_handshake (&pair);

	Socket *socket = blocking_socket_create (&pair);

	SocketReader first;
	SocketReader second;
	test_check_unsigned_eq (socket_reader_init (&first), 0, NULL);
	test_check_unsigned_eq (socket_reader_init (&second), 0, NULL);

	test_check_null_ptr (socket_reader_get (socket));

	test_check_true (blocking_send_pattern (pair.client, BLOCKING_TEST_SMALL_SIZE));

	socket_reader_assign (socket, &first);

	test_check_ptr_eq (socket_reader_get (socket), &first);
	test_check_true (blocking_reader_awake (&first));
	test_check_false (blocking_reader_awake (&second));

	char buffer[BLOCKING_TEST_BUFFER_SIZE];

	// not its reader: nothing is read, the bytes stay in the fd
	errno = 0;
	test_check_long_int_eq ((long) socket_receive_reader (socket, &second, buffer, sizeof (buffer)), -1, NULL);
	test_check_int_eq (errno, EAGAIN, NULL);

	errno = 0;
	test_check_long_int_eq ((long) socket_receive (socket, buffer, sizeof (buffer), MSG_DONTWAIT), -1, NULL);
	test_check_int_eq (errno, EAGAIN, NULL);

	char byte = 0;
	test_check_long_int_eq ((long) recv (socket->sock_fd, &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT), 1, NULL);

	// its reader takes it from its queue and reads it
	Socket *taken = socket_reader_take (&first);
	test_check_ptr_eq (taken, socket);
	test_check_null_ptr (socket_reader_next (taken));

	test_check_long_int_eq (
		(long) socket_receive_reader (taken, &first, buffer, sizeof (buffer)), (long) BLOCKING_TEST_SMALL_SIZE, NULL
	);

	socket_delete (taken);

	// given to another one, with nothing to read: it is queued there all the same, and the first one is not
	socket_reader_drain (&first);
	socket_reader_assign (socket, &second);

	test_check_ptr_eq (socket_reader_get (socket), &second);
	test_check_true (blocking_reader_awake (&second));
	test_check_false (blocking_reader_awake (&first));
	test_check_null_ptr (socket_reader_take (&first));

	// given back to the first one while it still waits in the queue of the second: it is not queued twice, and the
	// thread of the second one, that must not read it, passes it on when it takes it
	socket_reader_assign (socket, &first);
	test_check_null_ptr (socket_reader_take (&first));

	taken = socket_reader_take (&second);
	test_check_ptr_eq (taken, socket);
	test_check_null_ptr (socket_reader_next (taken));
	test_check_false (socket_reader_claim (&second, taken));
	socket_delete (taken);

	taken = socket_reader_take (&first);
	test_check_ptr_eq (taken, socket);
	test_check_null_ptr (socket_reader_next (taken));
	test_check_true (socket_reader_claim (&first, taken));
	test_check_null_ptr (socket_reader_take (&first));
	socket_delete (taken);

	// a thread of its own again: no queue
	socket_reader_assign (socket, &second);
	test_check_unsigned_eq (blocking_reader_empty (&second), 1, NULL);
	socket_reader_drain (&second);
	socket_reader_assign (socket, NULL);

	test_check_null_ptr (socket_reader_get (socket));
	test_check_false (blocking_reader_awake (&second));
	test_check_unsigned_eq (socket->references, 1, NULL);

	socket_reader_end (&first);
	socket_reader_end (&second);

	(void) socket_close (socket);
	socket_delete (socket);
	blocking_pair_delete (&pair);

}

#pragma endregion

void tls_tests_blocking (const TestCertificates *certificates) {

	(void) printf ("Testing TLS connections over sockets...\n");

	blocking_certificates = certificates;

	test_run (test_blocking_handshake);
	test_run (test_blocking_handshake_deadline);
	test_run (test_blocking_handshake_cancelled);
	test_run (test_blocking_handshake_uncancelled);
	test_run (test_blocking_handshake_dripped);
	test_run (test_blocking_handshake_garbage);
	test_run (test_blocking_handshake_left);
	test_run (test_blocking_handshake_established);
	test_run (test_blocking_handshake_data);

	test_run (test_blocking_reader_writer);
	test_run (test_blocking_receive_deadline);
	test_run (test_blocking_receive_updates);
	test_run (test_blocking_receive_dripped_turns);
	test_run (test_blocking_receive_dripped_deadline);
	test_run (test_blocking_receive_ended);
	test_run (test_blocking_receive_output_capped);
	test_run (test_blocking_receive_reader);
	test_run (test_blocking_send_deadline);
	test_run (test_blocking_send_flush_deadline);
	test_run (test_blocking_send_file);
	test_run (test_blocking_send_file_idle);

	test_run (test_blocking_end_closed);
	test_run (test_blocking_end_truncated);
	test_run (test_blocking_end_detached);
	test_run (test_blocking_end_detached_waiting);

	test_run (test_socket_receive);
	test_run (test_socket_receive_dripped);
	test_run (test_socket_send);
	test_run (test_socket_close);
	test_run (test_socket_close_sending);
	test_run (test_socket_replace);
	test_run (test_socket_delete);
	test_run (test_socket_reader_queue);
	test_run (test_socket_reader_assign);

	(void) printf ("Done!\n");

}
