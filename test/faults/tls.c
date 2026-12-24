#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/ssl.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "../test.h"
#include "../tls/tls.h"
#include "../websockets/raw.h"
#include "faults.h"
#include "tls.h"

// the allocations of TLS that fail, with a fault injected in one of its calls

#define FAULTS_TLS_PORT					((1 << 14) + (1 << 10) + (1 << 4))
#define FAULTS_TLS_THREADS				2

// the milliseconds that a cerver has to make the TLS of a connection that it accepted, the ones between two looks at
// the fault, and the seconds that the client waits for the cerver
#define FAULTS_TLS_ACCEPT_MILLISECONDS	256
#define FAULTS_TLS_STEP_MILLISECONDS	2
#define FAULTS_TLS_MILLISECOND			1000
#define FAULTS_TLS_CLIENT_SECONDS		8

#define FAULTS_TLS_REQUEST				"GET /faults HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
#define FAULTS_TLS_RESPONSE_SIZE		512
#define FAULTS_TLS_OK					"HTTP/1.1 200"

typedef struct FaultsTlsServer {

	Cerver *cerver;
	pthread_t thread;

} FaultsTlsServer;

static void faults_tls_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;
	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "faults");

}

static void *faults_tls_server_thread (void *server_ptr) {

	(void) cerver_start (((FaultsTlsServer *) server_ptr)->cerver);

	return NULL;

}

static void faults_tls_server_start (FaultsTlsServer *server, const TestCertificates *certificates) {

	Cerver *cerver = cerver_create_web ("faults-tls", FAULTS_TLS_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_THREADS);
	cerver_set_reusable_address_flags (cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (cerver, FAULTS_TLS_THREADS);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "faults", faults_tls_handler));

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL
	);

	test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);

	server->cerver = cerver;

	test_check_int_eq (pthread_create (&server->thread, NULL, faults_tls_server_thread, server), 0, NULL);

	// the first connection waits until it listens, it ends without sending anything
	(void) close (raw_connect (FAULTS_TLS_PORT));

}

static void faults_tls_server_stop (FaultsTlsServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

// the handshake and a request of a client that was made before its connection; returns true when it was answered
static bool faults_tls_request (SSL *ssl, const int fd) {

	bool answered = false;

	if ((SSL_set_fd (ssl, fd) == 1) && (SSL_connect (ssl) == 1)) {
		char response[FAULTS_TLS_RESPONSE_SIZE] = { 0 };
		size_t written = 0;
		size_t total = 0;
		size_t read = 0;

		if (SSL_write_ex (ssl, FAULTS_TLS_REQUEST, strlen (FAULTS_TLS_REQUEST), &written) == 1) {
			// the tickets of the cerver come with its response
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

// a cerver makes the TLS of a connection with the allocation after the passed ones failing, in any of its threads:
// a connection that got its TLS has all that its handshake and its tickets need
// returns true if that allocation was reached, and failed
static bool faults_tls_connection_failed (SSL_CTX *context, const unsigned int passed) {

	// nothing of the client is allocated while the cerver makes the TLS of its connection
	SSL *ssl = SSL_new (context);
	test_check_ptr (ssl);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_MALLOC);
	faults_arm_after (FAULTS_FUNCTION_MALLOC, false, FAULTS_ANY_SIZE, passed);

	const int fd = raw_connect (FAULTS_TLS_PORT);

	// until the allocation fails, or for the time that the cerver has: a run without a failure waits all of it
	const unsigned int steps = (FAULTS_TLS_ACCEPT_MILLISECONDS * test_time_scale ()) / FAULTS_TLS_STEP_MILLISECONDS;
	for (unsigned int step = 0; (step < steps) && (faults_triggered (FAULTS_FUNCTION_MALLOC) == before); step++) {
		(void) usleep ((useconds_t) (FAULTS_TLS_STEP_MILLISECONDS * FAULTS_TLS_MILLISECOND));
	}

	faults_disarm (FAULTS_FUNCTION_MALLOC);

	const bool failed = (faults_triggered (FAULTS_FUNCTION_MALLOC) != before);

	// a cerver that left the connection open without its TLS does not keep the test
	const struct timeval timeout = { (time_t) (FAULTS_TLS_CLIENT_SECONDS * test_time_scale ()), 0 };
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (struct timeval)), 0, NULL);
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof (struct timeval)), 0, NULL);

	const bool answered = faults_tls_request (ssl, fd);

	// a run with a failure only has to end without bringing the process down; without one the request is answered
	if (!failed) test_check_true (answered);

	SSL_free (ssl);
	(void) close (fd);

	return failed;

}

static void faults_tls_connections (void) {

	TestCertificates certificates;
	test_certificates_create (&certificates);

	FaultsTlsServer server = { NULL, 0 };
	faults_tls_server_start (&server, &certificates);

	SSL_CTX *context = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (context);

	// what a first connection makes only once is already made
	test_check_false (faults_tls_connection_failed (context, (unsigned int) -1));

	unsigned int passed = 0;
	while (faults_tls_connection_failed (context, passed)) passed++;

	test_check_unsigned_gt (passed, 0);

	(void) printf ("\ttls connection: %u malloc failed\n", passed);

	SSL_CTX_free (context);

	faults_tls_server_stop (&server);

	test_certificates_delete (&certificates);

}

void faults_tests_tls (void) {

	(void) printf ("Testing FAULTS tls...\n");

	faults_tls_connections ();

}
