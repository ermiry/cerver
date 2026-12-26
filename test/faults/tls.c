#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>

#include <openssl/ssl.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/data.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/events/internal.h"
#include "cerver/http/core/types.h"

#include "cerver/tls/internal.h"

#include "../handler.h"
#include "../test.h"
#include "../tls/tls.h"
#include "../websockets/raw.h"
#include "faults.h"
#include "tls.h"

// the allocations of a TLS connection that fail, one in each run: the ones of cerver (the connection, its input,
// the blocks of its output) and the ones of the provider inside its session

#define FAULTS_TLS_SERVER_NAME			"localhost"
#define FAULTS_TLS_DESTINATION			"localhost:443"

// more than a block of the output, so the output asks for more than one
#define FAULTS_TLS_DATA_SIZE			((1 << 15) + 1)

// the bytes of a pattern that never repeats inside a record
#define FAULTS_TLS_PATTERN_SIZE			251

// the rounds of a handshake are never more than these
#define FAULTS_TLS_ROUNDS_MAX			(1 << 6)

// what a run works with and what it left
typedef struct FaultsTls {

	CryptoTlsContext *server_context;
	CryptoTlsContext *client_context;

	char *data;
	char *received;

	// the runs that ended with everything done
	unsigned int done;
	// the runs where a connection failed or was not created
	unsigned int failed;

} FaultsTls;

// gives what one connection wrote to the other; a connection that failed takes nothing more
static void faults_tls_move (TlsConnection *from, TlsConnection *to) {

	size_t length = 0;
	const char *bytes = NULL;
	while ((bytes = tls_connection_output_peek (from, &length)) != NULL) {
		(void) tls_connection_feed (to, bytes, length);
		(void) tls_connection_output_sent (from, length);
	}

}

// true when the two handshakes ended; a step is only ever DONE, READ or FAILED
static bool faults_tls_handshake (TlsConnection *server, TlsConnection *client) {

	TlsStep server_step = TLS_STEP_READ;
	TlsStep client_step = TLS_STEP_READ;

	for (unsigned int round = 0; round < FAULTS_TLS_ROUNDS_MAX; round++) {
		if (client_step == TLS_STEP_READ) client_step = tls_connection_handshake (client);
		faults_tls_move (client, server);

		if (server_step == TLS_STEP_READ) server_step = tls_connection_handshake (server);
		faults_tls_move (server, client);

		test_check (
			(client_step == TLS_STEP_DONE) || (client_step == TLS_STEP_READ) || (client_step == TLS_STEP_FAILED),
			"a step of the handshake of the client that does not exist"
		);

		test_check (
			(server_step == TLS_STEP_DONE) || (server_step == TLS_STEP_READ) || (server_step == TLS_STEP_FAILED),
			"a step of the handshake of the cerver that does not exist"
		);

		if ((client_step != TLS_STEP_READ) && (server_step != TLS_STEP_READ)) break;
	}

	return (client_step == TLS_STEP_DONE) && (server_step == TLS_STEP_DONE);

}

// sends the data from one connection and reads it in the other
// true when all of it arrived as it was sent; false when a connection failed, never with other bytes
static bool faults_tls_send (FaultsTls *run, TlsConnection *from, TlsConnection *to) {

	size_t written = 0;
	size_t read = 0;
	bool failed = false;

	while (!failed && (read < FAULTS_TLS_DATA_SIZE)) {
		size_t count = 0;
		TlsStep step = TLS_STEP_DONE;
		while ((written < FAULTS_TLS_DATA_SIZE) && (step == TLS_STEP_DONE)) {
			step = tls_connection_write (from, run->data + written, FAULTS_TLS_DATA_SIZE - written, &count);
			written += count;
		}

		if (step == TLS_STEP_FAILED) failed = true;

		faults_tls_move (from, to);

		step = TLS_STEP_DONE;
		while ((step == TLS_STEP_DONE) || (step == TLS_STEP_AGAIN)) {
			step = tls_connection_read (to, run->received + read, FAULTS_TLS_DATA_SIZE - read, &count);
			read += count;

			if (read == FAULTS_TLS_DATA_SIZE) break;
		}

		if (step == TLS_STEP_FAILED) failed = true;

		// nothing moved and nothing failed: the bytes were lost
		else if (!tls_connection_output_waiting (from) && (written == FAULTS_TLS_DATA_SIZE) && (read < written)) {
			test_check (tls_connection_pending (to), "bytes that were sent never arrived");
		}
	}

	// what arrived is what was sent, also when the rest failed
	test_check_int_eq (memcmp (run->data, run->received, read), 0, "the bytes changed");

	return !failed && (read == FAULTS_TLS_DATA_SIZE);

}

// the life of two connections with one allocation failing: they are made, shake hands, send their bytes both
// ways and close
static void faults_tls_work (void *data) {

	FaultsTls *run = (FaultsTls *) data;

	TlsConnection *server = tls_connection_create (run->server_context, true, NULL, NULL, NULL);
	TlsConnection *client = tls_connection_create (
		run->client_context, false, FAULTS_TLS_SERVER_NAME, FAULTS_TLS_DESTINATION, NULL
	);

	bool done = false;

	if (server && client && faults_tls_handshake (server, client)) {
		(void) memset (run->received, 0, FAULTS_TLS_DATA_SIZE);

		done = faults_tls_send (run, client, server) && faults_tls_send (run, server, client);

		if (done) {
			char byte = 0;
			size_t count = 0;

			done = (tls_connection_close (server) == TLS_STEP_DONE);
			faults_tls_move (server, client);

			if (done) done = (tls_connection_read (client, &byte, 1, &count) == TLS_STEP_CLOSED);
		}
	}

	// a connection that failed stays failed
	if (server && !done && !tls_connection_established (server)) {
		const TlsStep step = tls_connection_handshake (server);
		test_check ((step == TLS_STEP_FAILED) || (step == TLS_STEP_READ), "a handshake ended after it failed");
	}

	tls_connection_delete (server);
	tls_connection_delete (client);

	if (done) run->done += 1;
	else run->failed += 1;

}

static CryptoTlsContext *faults_tls_context (TlsSettings *settings, const bool server) {

	char error[TLS_ERROR_SIZE] = { 0 };

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (
		settings, server, server, error, sizeof (error)
	);

	if (!context) (void) fprintf (stderr, "%s\n", error);
	test_check_ptr (context);

	tls_settings_delete (settings);

	return context;

}

// every allocation of the path fails once: a run ends with everything done or with a connection that failed, and
// the blocks and the connections of cerver are always released
static void faults_tls_connections (const TestCertificates *certificates) {

	FaultsTls run;
	(void) memset (&run, 0, sizeof (run));

	TlsSettings *server = tls_settings_create ();
	test_check_unsigned_eq (
		tls_settings_add_certificate (server, certificates->server_chain, certificates->server_key), 0, NULL
	);

	TlsSettings *client = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_set_ca (client, certificates->authority, NULL), 0, NULL);

	run.server_context = faults_tls_context (server, true);
	run.client_context = faults_tls_context (client, false);

	run.data = (char *) malloc (FAULTS_TLS_DATA_SIZE);
	run.received = (char *) malloc (FAULTS_TLS_DATA_SIZE);
	test_check_ptr (run.data);
	test_check_ptr (run.received);

	for (size_t index = 0; index < FAULTS_TLS_DATA_SIZE; index++) {
		run.data[index] = (char) (index % FAULTS_TLS_PATTERN_SIZE);
	}

	// what the provider keeps for the process is made before anything fails
	faults_tls_work (&run);
	test_check_unsigned_eq (run.done, 1, "the connections do not work without faults");
	run.done = 0;

	const size_t sizes[] = { sizeof (TlsBlock), sizeof (TlsConnection) };

	for (size_t index = 0; index < (sizeof (sizes) / sizeof (sizes[0])); index++) {
		run.done = 0;
		run.failed = 0;

		faults_watch_start (sizes[index]);
		const unsigned int allocations = faults_sweep (faults_tls_work, &run);
		faults_watch_stop ();

		test_check (allocations > 0, "the path of the connections has no allocations");
		test_check (run.failed > 0, "no allocation made a connection fail");
		test_check (run.done > 0, "the connections did not work once nothing failed");

		test_check (faults_watch_allocated () > 0, "no allocation of the connections was watched");
		test_check_unsigned_eq (faults_watch_alive (), 0, "a failure path of the connections leaks");
	}

	free (run.received);
	free (run.data);

	cerver_crypto_provider_tls_context_release (run.server_context);
	cerver_crypto_provider_tls_context_release (run.client_context);

}

#pragma region accept

// a web cerver with TLS in one event loop, and the allocations that fail while it accepts a connection: the
// connection is served or ended, never left without its TLS, and the cerver serves the next one

#define FAULTS_TLS_CERVER_NAME			"faults-tls"
#define FAULTS_TLS_PORT_BASE			((1 << 14) + (1 << 10) + (1 << 4))
#define FAULTS_TLS_LOOPS				1
#define FAULTS_TLS_THREADS				2

// the milliseconds that a cerver has to send its tickets after a handshake
#define FAULTS_TLS_TICKETS_MILLISECONDS	32
#define FAULTS_TLS_MILLISECOND			1000

// the seconds that a client waits for a cerver that does not end its connection
#define FAULTS_TLS_CLIENT_SECONDS		4

#define FAULTS_TLS_REQUEST				"GET /faults HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
#define FAULTS_TLS_RESPONSE_SIZE		512
#define FAULTS_TLS_OK					"HTTP/1.1 200"
// how the body of its response ends
#define FAULTS_TLS_BODY_END				"faults\"}"

// the record of a close_notify of TLS 1.3: its header, the alert, its type and its tag
#define FAULTS_TLS_CLOSE_NOTIFY_SIZE	(5 + 2 + 1 + 16)
// some of the last bytes of the record of a response
#define FAULTS_TLS_RESPONSE_LEFT		8

// the buffers of a loop for its connections with TLS
#define FAULTS_TLS_BUFFERS				2

typedef struct FaultsTlsServer {

	Cerver *cerver;
	u16 port;

	pthread_t thread;

} FaultsTlsServer;

static unsigned int faults_tls_port = FAULTS_TLS_PORT_BASE;

static void faults_tls_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_json_message (context, HTTP_STATUS_OK, "faults");

}

static void *faults_tls_server_thread (void *server_ptr) {

	(void) cerver_start (((FaultsTlsServer *) server_ptr)->cerver);

	return NULL;

}

// the loop of the cerver, NULL until its port listens: the thread that starts it publishes its loops after it
static const EventLoop *faults_tls_server_loop (const FaultsTlsServer *server) {

	const EventLoopGroup *group = __atomic_load_n (&server->cerver->event_loops, __ATOMIC_SEQ_CST);

	return group ? group->loops[0] : NULL;

}

static void faults_tls_server_start (FaultsTlsServer *server, const TestCertificates *certificates) {

	server->port = (u16) faults_tls_port++;

	Cerver *cerver = cerver_create_web (FAULTS_TLS_CERVER_NAME, server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);

	cerver_set_io_threads (cerver, FAULTS_TLS_LOOPS);
	cerver_set_thpool_n_threads (cerver, FAULTS_TLS_THREADS);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL
	);

	test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);

	CerverHttpGroup *group = cerver_http_group_create (cerver_http_get (cerver), "faults");
	test_check_ptr (group);
	test_check_ptr (cerver_http_group_root_add (group, REQUEST_METHOD_GET, faults_tls_handler));

	server->cerver = cerver;

	test_check_int_eq (pthread_create (&server->thread, NULL, faults_tls_server_thread, server), 0, NULL);

	// without a connection: the first one of a test is the one that asks for the buffers of the loop
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (TEST_WAIT_SECONDS * test_time_scale ());
	while (!faults_tls_server_loop (server) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);

	test_check (faults_tls_server_loop (server) != NULL, "the cerver did not start");

}

static void faults_tls_server_stop (FaultsTlsServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

// the handshakes that the cerver refused
static u64 faults_tls_server_rejected (const FaultsTlsServer *server) {

	TlsStats stats;
	(void) memset (&stats, 0, sizeof (stats));

	test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);

	return stats.failures[TLS_FAILURE_REJECTED];

}

// a socket to the cerver whose reads give up after some seconds: a cerver that keeps a connection that it can not
// serve is seen, the test does not wait for it forever
static int faults_tls_connect (const FaultsTlsServer *server) {

	const int fd = raw_connect (server->port);

	const struct timeval timeout = { FAULTS_TLS_CLIENT_SECONDS, 0 };
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)), 0, NULL);

	return fd;

}

// the handshake and a request over a socket that is already connected
// returns true when the cerver answered it
static bool faults_tls_request (SSL *ssl, const int fd) {

	bool answered = false;

	if ((SSL_set_fd (ssl, fd) == 1) && (SSL_connect (ssl) == 1)) {
		char response[FAULTS_TLS_RESPONSE_SIZE] = { 0 };
		size_t total = 0;

		size_t written = 0;
		if (SSL_write_ex (ssl, FAULTS_TLS_REQUEST, strlen (FAULTS_TLS_REQUEST), &written) == 1) {
			size_t read = 0;
			while (
				(total < (FAULTS_TLS_RESPONSE_SIZE - 1))
				&& (SSL_read_ex (ssl, response + total, FAULTS_TLS_RESPONSE_SIZE - 1 - total, &read) == 1)
			) {
				total += read;
			}
		}

		answered = !strncmp (response, FAULTS_TLS_OK, strlen (FAULTS_TLS_OK));
	}

	return answered;

}

// true when the cerver ended the connection: the socket gives its end or an error, not the timeout of its reads
static bool faults_tls_ended (const int fd) {

	char byte = 0;

	errno = 0;
	const ssize_t received = recv (fd, &byte, sizeof (byte), 0);

	return (received == 0) || ((received < 0) && (errno != EAGAIN) && (errno != EWOULDBLOCK));

}

// every connection that the loop of the cerver took
static u64 faults_tls_server_accepted (const FaultsTlsServer *server) {

	return __atomic_load_n (&faults_tls_server_loop (server)->n_accepted, __ATOMIC_SEQ_CST);

}

// waits until the accept of a connection ended: its allocation failed, or the loop took the connection and waits
// again for its events, with nothing left to allocate for it
static void faults_tls_accept_wait (const FaultsTlsServer *server, const u64 accepted, const unsigned int triggered) {

	const EventLoop *loop = faults_tls_server_loop (server);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (TEST_WAIT_SECONDS * test_time_scale ());

	bool ended = false;
	while (!ended && (test_wait_now () < deadline)) {
		ended = (faults_triggered (FAULTS_FUNCTION_MALLOC) != triggered)
			|| ((faults_tls_server_accepted (server) != accepted) && __atomic_load_n (&loop->sleeping, __ATOMIC_SEQ_CST));

		if (!ended) (void) nanosleep (&interval, NULL);
	}

	test_check (ended, "the cerver did not accept the connection");

}

// a cerver accepts a connection with the allocation after the passed ones failing, in any of its threads: a
// connection that got its TLS has all that its handshake and its tickets need, and one that did not is ended
// returns true if that allocation was reached, and failed
static bool faults_tls_accept_failed (const FaultsTlsServer *server, SSL_CTX *context, const unsigned int passed) {

	// nothing of the client is allocated while the cerver accepts its connection
	SSL *ssl = SSL_new (context);
	test_check_ptr (ssl);

	const u64 accepted = faults_tls_server_accepted (server);
	const unsigned int before = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm_after (FAULTS_FUNCTION_MALLOC, false, FAULTS_ANY_SIZE, passed);

	const int fd = faults_tls_connect (server);

	faults_tls_accept_wait (server, accepted, before);

	faults_disarm (FAULTS_FUNCTION_MALLOC);

	const bool failed = (faults_triggered (FAULTS_FUNCTION_MALLOC) != before);

	const bool answered = faults_tls_request (ssl, fd);

	// without a failure the request is answered, and with one it is answered or its connection ended
	if (!failed) test_check (answered, "a connection that was accepted with memory was not served");
	else if (!answered) test_check (faults_tls_ended (fd), "a connection that could not be served was kept");

	SSL_free (ssl);
	(void) close (fd);

	return failed;

}

// every allocation of the accept of a connection with TLS fails once
static void faults_tls_accept (const TestCertificates *certificates) {

	FaultsTlsServer server = { NULL, 0, 0 };
	faults_tls_server_start (&server, certificates);

	SSL_CTX *context = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (context);

	// what a first connection makes only once is already made
	test_check_false (faults_tls_accept_failed (&server, context, (unsigned int) -1));

	unsigned int passed = 0;
	while (faults_tls_accept_failed (&server, context, passed)) passed++;

	test_check_unsigned_gt (passed, 0);

	(void) printf ("\ttls accept: %u malloc failed\n", passed);

	// the ones that left a connection without its TLS were counted as handshakes that the cerver refused
	test_check (faults_tls_server_rejected (&server) > 0, "no connection without its TLS was counted");

	test_check_false (faults_tls_accept_failed (&server, context, (unsigned int) -1));

	SSL_CTX_free (context);

	faults_tls_server_stop (&server);

}

// the first connection with TLS of a loop asks for its two buffers: without memory for one of them the
// connection never spoke, it is ended and counted, and the next one asks for the buffer again
static void faults_tls_buffer (const TestCertificates *certificates, const unsigned int buffer) {

	FaultsTlsServer server = { NULL, 0, 0 };
	faults_tls_server_start (&server, certificates);

	SSL_CTX *context = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (context);

	SSL *ssl = SSL_new (context);
	test_check_ptr (ssl);

	const u64 accepted = faults_tls_server_accepted (&server);
	const unsigned int before = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm_after (FAULTS_FUNCTION_MALLOC, false, TLS_RECORD_PLAINTEXT_SIZE, buffer);

	const int fd = faults_tls_connect (&server);

	faults_tls_accept_wait (&server, accepted, before);

	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), before + 1, "the buffer of the loop was not asked for");

	// before the client says anything: the connection has no handshake to fail
	test_check (faults_tls_ended (fd), "a connection without the buffers of its loop was kept");
	test_check_unsigned_eq ((unsigned int) faults_tls_server_rejected (&server), 1, NULL);

	SSL_free (ssl);
	(void) close (fd);

	// the loop asks again, and serves
	ssl = SSL_new (context);
	test_check_ptr (ssl);

	const int next = faults_tls_connect (&server);
	test_check (faults_tls_request (ssl, next), "the loop did not serve after it got its buffers");
	test_check_unsigned_eq ((unsigned int) faults_tls_server_rejected (&server), 1, NULL);

	SSL_free (ssl);
	(void) close (next);

	SSL_CTX_free (context);

	faults_tls_server_stop (&server);

}

// the failed responses that the cerver counted
static u64 faults_tls_server_failed_responses (const FaultsTlsServer *server) {

	return CERVER_STATS_GET (cerver_http_get (server->cerver)->n_failed_responses);

}

// a client is gone between two sends of the cerver, with some bytes of what it was sent left: when they are only
// the close_notify that follows a response that left whole, the response was sent, and it failed when some of
// its bytes were left too
static void faults_tls_send_reset (const TestCertificates *certificates, const size_t left, const bool sent) {

	FaultsTlsServer server = { NULL, 0, 0 };
	faults_tls_server_start (&server, certificates);

	SSL_CTX *context = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (context);

	SSL *ssl = SSL_new (context);
	test_check_ptr (ssl);

	const int fd = faults_tls_connect (&server);

	test_check_int_eq (SSL_set_fd (ssl, fd), 1, NULL);
	test_check_int_eq (SSL_connect (ssl), 1, NULL);
	test_check_int_eq (SSL_version (ssl), TLS1_3_VERSION, NULL);

	// the tickets of the cerver left before its send is armed
	(void) usleep ((useconds_t) (FAULTS_TLS_TICKETS_MILLISECONDS * test_time_scale () * FAULTS_TLS_MILLISECOND));

	// the header of the record of a close_notify: the last record of what the cerver sends
	static const unsigned char record[] = { 0x17, 0x03, 0x03, 0x00, FAULTS_TLS_CLOSE_NOTIFY_SIZE - 5 };

	faults_arm_send (record, sizeof (record), FAULTS_TLS_CLOSE_NOTIFY_SIZE, left, ECONNRESET);

	char response[FAULTS_TLS_RESPONSE_SIZE] = { 0 };
	size_t total = 0;

	size_t written = 0;
	test_check_int_eq (SSL_write_ex (ssl, FAULTS_TLS_REQUEST, strlen (FAULTS_TLS_REQUEST), &written), 1, NULL);

	size_t read = 0;
	while (
		(total < (FAULTS_TLS_RESPONSE_SIZE - 1))
		&& (SSL_read_ex (ssl, response + total, FAULTS_TLS_RESPONSE_SIZE - 1 - total, &read) == 1)
	) {
		total += read;
	}

	test_check (faults_send_failed (), "no send of the cerver was cut and failed");

	faults_disarm_send ();

	test_check (faults_tls_ended (fd), "a connection whose send failed was kept");

	// its body is the last thing of a response
	const bool whole = !strncmp (response, FAULTS_TLS_OK, strlen (FAULTS_TLS_OK))
		&& (total >= strlen (FAULTS_TLS_BODY_END))
		&& !strcmp (response + total - strlen (FAULTS_TLS_BODY_END), FAULTS_TLS_BODY_END);

	test_check (whole == sent, sent ? "a response that left whole was not read" : "a response that was cut was read");
	test_check_unsigned_eq ((unsigned int) faults_tls_server_failed_responses (&server), sent ? 0 : 1, NULL);

	// the bytes of a response that left whole were all counted
	if (sent) {
		test_check_unsigned_eq (
			(unsigned int) CERVER_STATS_GET (server.cerver->stats->total_bytes_sent), (unsigned int) total, NULL
		);
	}

	SSL_free (ssl);
	(void) close (fd);

	SSL_CTX_free (context);

	faults_tls_server_stop (&server);

}

#pragma endregion

// what the handshakes over a pair of sockets left
typedef struct FaultsTlsBlocking {

	CryptoTlsContext *server_context;
	CryptoTlsContext *client_context;

	TlsCounters counters;

	// the runs where the two handshakes ended
	unsigned int done;
	// the runs where the handshake of the cerver failed, and the ones that it counted as without memory
	unsigned int failed;
	unsigned int memory;

} FaultsTlsBlocking;

// the handshake of a cerver and a client over a pair of sockets, in this thread, with one allocation failing
static void faults_tls_blocking_work (void *data) {

	FaultsTlsBlocking *run = (FaultsTlsBlocking *) data;

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	TlsBlocking *server = tls_blocking_create (
		tls_connection_create (run->server_context, true, NULL, NULL, &run->counters), fds[0]
	);

	TlsBlocking *client = tls_blocking_create (
		tls_connection_create (run->client_context, false, FAULTS_TLS_SERVER_NAME, FAULTS_TLS_DESTINATION, NULL),
		fds[1]
	);

	TlsStep server_step = server ? TLS_STEP_READ : TLS_STEP_FAILED;
	TlsStep client_step = client ? TLS_STEP_READ : TLS_STEP_FAILED;

	for (unsigned int round = 0; round < FAULTS_TLS_ROUNDS_MAX; round++) {
		if ((client_step == TLS_STEP_READ) || (client_step == TLS_STEP_WRITE)) {
			client_step = tls_blocking_handshake_step (client, NULL);
		}

		if ((server_step == TLS_STEP_READ) || (server_step == TLS_STEP_WRITE)) {
			server_step = tls_blocking_handshake_step (server, NULL);
		}

		if ((client_step == TLS_STEP_DONE) && (server_step == TLS_STEP_DONE)) break;
	}

	if ((client_step == TLS_STEP_DONE) && (server_step == TLS_STEP_DONE)) run->done += 1;

	// a cerver that failed tells why: the sockets never fail here and its client is a good one, so a failure
	// is one of memory, its own or the one that the alert of its client tells about
	if (server && (server_step == TLS_STEP_FAILED)) {
		const TlsFailure failure = tls_blocking_failure (server);

		test_check (failure != TLS_FAILURE_NONE, "a handshake failed without a reason");
		test_check (failure != TLS_FAILURE_SYSTEM, "a handshake without memory was told as a socket that failed");

		run->failed += 1;
		if (failure == TLS_FAILURE_MEMORY) run->memory += 1;
	}

	tls_blocking_delete (server);
	tls_blocking_delete (client);

	(void) close (fds[0]);
	(void) close (fds[1]);

}

// the cerver has no memory to keep the first bytes that its socket gave: its handshake fails, counted as without
// memory and not as a socket that failed
static void faults_tls_blocking_feed (FaultsTlsBlocking *run) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	TlsBlocking *server = tls_blocking_create (
		tls_connection_create (run->server_context, true, NULL, NULL, &run->counters), fds[0]
	);

	TlsBlocking *client = tls_blocking_create (
		tls_connection_create (run->client_context, false, FAULTS_TLS_SERVER_NAME, FAULTS_TLS_DESTINATION, NULL),
		fds[1]
	);

	test_check_ptr (server);
	test_check_ptr (client);

	// the hello of the client is in the socket of the cerver
	test_check_int_eq (tls_blocking_handshake_step (client, NULL), TLS_STEP_READ, NULL);

	TlsStats before;
	tls_counters_copy (&run->counters, &before);

	// the input of a connection grows with realloc ()
	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_ANY_SIZE);

	bool received = false;
	test_check_int_eq (tls_blocking_handshake_step (server, &received), TLS_STEP_FAILED, NULL);

	test_check_unsigned_eq (
		faults_triggered (FAULTS_FUNCTION_REALLOC) - triggered, 1, "the input of the cerver did not grow"
	);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	test_check_true (received);
	test_check_int_eq (tls_blocking_failure (server), TLS_FAILURE_MEMORY, NULL);

	TlsStats after;
	tls_counters_copy (&run->counters, &after);
	test_check_unsigned_eq (
		(unsigned int) (after.failures[TLS_FAILURE_MEMORY] - before.failures[TLS_FAILURE_MEMORY]), 1, NULL
	);

	tls_blocking_delete (server);
	tls_blocking_delete (client);

	(void) close (fds[0]);
	(void) close (fds[1]);

}

// the handshake over sockets with each of the blocks that it asks for failing: the block of the bytes that the
// socket gave is one of them, and the handshake that could not keep them is counted as without memory
static void faults_tls_blocking (const TestCertificates *certificates) {

	FaultsTlsBlocking run;
	(void) memset (&run, 0, sizeof (run));

	TlsSettings *server = tls_settings_create ();
	test_check_unsigned_eq (
		tls_settings_add_certificate (server, certificates->server_chain, certificates->server_key), 0, NULL
	);

	TlsSettings *client = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_set_ca (client, certificates->authority, NULL), 0, NULL);

	run.server_context = faults_tls_context (server, true);
	run.client_context = faults_tls_context (client, false);

	faults_tls_blocking_work (&run);
	test_check_unsigned_eq (run.done, 1, "the handshake over sockets does not work without faults");
	run.done = 0;

	faults_watch_start (sizeof (TlsBlock));
	const unsigned int allocations = faults_sweep (faults_tls_blocking_work, &run);
	faults_watch_stop ();

	test_check (allocations > 0, "the handshake over sockets has no allocations");
	test_check (run.done > 0, "the handshake did not work once nothing failed");
	test_check (run.failed > 0, "no allocation made a handshake fail");
	test_check (run.memory > 0, "no handshake was told as without memory");

	TlsStats stats;
	tls_counters_copy (&run.counters, &stats);
	test_check_unsigned_eq (
		(unsigned int) stats.failures[TLS_FAILURE_MEMORY], run.memory, "a handshake without memory was not counted"
	);

	test_check_unsigned_eq (faults_watch_alive (), 0, "a failure path of the handshake over sockets leaks");

	faults_tls_blocking_feed (&run);

	cerver_crypto_provider_tls_context_release (run.server_context);
	cerver_crypto_provider_tls_context_release (run.client_context);

}

void faults_tests_tls (void) {

	(void) printf ("Testing the faults of TLS...\n");

	TestCertificates certificates;
	test_certificates_create (&certificates);

	faults_tls_connections (&certificates);
	faults_tls_blocking (&certificates);

	for (unsigned int buffer = 0; buffer < FAULTS_TLS_BUFFERS; buffer++) faults_tls_buffer (&certificates, buffer);

	faults_tls_accept (&certificates);

	// only the backend of epoll sends with send ()
	if (test_backend_is (TEST_BACKEND_EPOLL)) {
		faults_tls_send_reset (&certificates, FAULTS_TLS_CLOSE_NOTIFY_SIZE, true);
		faults_tls_send_reset (&certificates, FAULTS_TLS_CLOSE_NOTIFY_SIZE + FAULTS_TLS_RESPONSE_LEFT, false);
	}

	test_certificates_delete (&certificates);

	(void) printf ("Done!\n");

}
