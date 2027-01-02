#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <openssl/crypto.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/events/internal.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include "../quic/datagram.h"
#include "../quic/side.h"
#include "../test.h"
#include "faults.h"
#include "quic.h"
#include "sweep.h"

// the allocations of a QUIC connection that fail, one in each run: the ones of cerver and the ones of the provider in
// its handshake. A side that fails says so and ends, and nothing is left

#define FAULTS_QUIC_ROUNDS_MAX			32
#define FAULTS_QUIC_CLEAN_RUNS			2
#define FAULTS_QUIC_SERVER_STEPS		8
#define FAULTS_QUIC_SERVER_SLOW			100

typedef struct FaultsQuic {

	CryptoTlsContext *server_context;
	CryptoTlsContext *client_context;

	// the runs where both sides confirmed, and the ones where one failed or was not created
	unsigned int done;
	unsigned int failed;

} FaultsQuic;

// longer than what a side waits to acknowledge
#define FAULTS_QUIC_ROUND_TIME			30000

static u64 faults_quic_now = 1;

static size_t faults_quic_move (QuicConnection *from, QuicConnection *to) {

	size_t moved = 0;

	u8 datagram[QUIC_DATAGRAM_SIZE_MIN];
	size_t length = 0;
	while ((length = quic_test_send (from, datagram, sizeof (datagram), faults_quic_now))) {
		quic_test_receive (to, datagram, length, faults_quic_now);
		moved += 1;
	}

	return moved;

}

static void faults_quic_run (QuicConnection *client, QuicConnection *server) {

	size_t moved = 1;
	for (unsigned int i = 0; moved && (i < FAULTS_QUIC_ROUNDS_MAX); i++) {
		moved = faults_quic_move (client, server);
		moved += faults_quic_move (server, client);

		if (!moved) {
			faults_quic_now += FAULTS_QUIC_ROUND_TIME;
			moved = faults_quic_move (client, server);
			moved += faults_quic_move (server, client);
		}
	}

	test_check (!moved, "the two sides never stop");

}

static bool faults_quic_confirmed (const QuicConnection *connection) {

	return connection->state == QUIC_CONNECTION_STATE_CONFIRMED;

}

#define FAULTS_QUIC_STREAM_SIZE			20000

// gives a stream all its bytes; returns whether they fit
static bool faults_quic_write (QuicStream *stream) {

	static const u8 bytes[FAULTS_QUIC_STREAM_SIZE] = { 0 };

	return quic_stream_write (stream, bytes, sizeof (bytes), true) == sizeof (bytes);

}

static size_t faults_quic_read (QuicStream *stream) {

	size_t total = 0;
	const u8 *data = NULL;
	size_t ready = 0;
	while ((ready = quic_stream_peek (stream, &data))) {
		quic_stream_read (stream, ready);
		total += ready;
	}

	return total;

}

// a stream in both ways; without memory it can not be opened or written, and the connection goes on
static bool faults_quic_stream (QuicConnection *client, QuicConnection *server) {

	QuicStream *stream = quic_streams_open (&client->streams, true);
	bool done = stream && faults_quic_write (stream);

	faults_quic_run (client, server);

	QuicStream *accepted = quic_streams_accept (&server->streams);
	if (accepted) {
		done = (faults_quic_read (accepted) == FAULTS_QUIC_STREAM_SIZE) && done;
		done = faults_quic_write (accepted) && done;
		faults_quic_run (client, server);
		quic_stream_release (accepted);
	}

	if (stream) {
		done = (faults_quic_read (stream) == FAULTS_QUIC_STREAM_SIZE) && done;
		quic_stream_release (stream);
	}

	faults_quic_run (client, server);

	return done && accepted;

}

static void faults_quic_connect (FaultsQuic *faults) {

	bool done = false;
	bool streams = false;

	QuicConnection *client = quic_test_side (faults->client_context, NULL, NULL);
	QuicConnection *server = client ? quic_test_side (faults->server_context, client, NULL) : NULL;

	if (client && server) {
		faults_quic_run (client, server);

		done = faults_quic_confirmed (client) && faults_quic_confirmed (server);
		if (done) {
			// the keys of the next phase are also allocations
			(void) quic_connection_ping (client);
			faults_quic_run (client, server);
			(void) quic_connection_update_keys (client);
			(void) quic_connection_ping (client);
			faults_quic_run (client, server);

			streams = faults_quic_stream (client, server);

			done = faults_quic_confirmed (client) && faults_quic_confirmed (server);
		}

		// a side that failed ended with an error, it does not wait forever
		if (!done) {
			const bool ended = (client->state >= QUIC_CONNECTION_STATE_CLOSING)
				|| (server->state >= QUIC_CONNECTION_STATE_CLOSING);

			test_check (ended, "a side without memory did not end");
			test_check (client->error || server->error, "a side ended without its error");
		}
	}

	// only a stream can fail without its connection
	if (done && streams) faults->done += 1;
	else faults->failed += 1;

	quic_connection_delete (server);
	quic_connection_delete (client);

}

// the client keeps the session of its last connection, and one that was resumed does not have the same allocations: the
// connections without a failure after the one that fails always leave a resumed one
static void faults_quic_connection (void *data) {

	FaultsQuic *faults = (FaultsQuic *) data;

	faults_quic_connect (faults);

	faults_disarm (FAULTS_FUNCTION_MALLOC);
	faults_disarm (FAULTS_FUNCTION_CALLOC);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	const unsigned int done = faults->done;
	for (unsigned int i = 0; i < FAULTS_QUIC_CLEAN_RUNS; i++) faults_quic_connect (faults);
	test_check_unsigned_eq (faults->done - done, FAULTS_QUIC_CLEAN_RUNS, "a connection after a failure did not end");

	// the thread keeps the texts of its errors, to use them again
	OPENSSL_thread_stop ();

}

#define FAULTS_ENDPOINT_ROUNDS			400
#define FAULTS_ENDPOINT_STEP			25000
#define FAULTS_ENDPOINT_IDLE			4000

typedef struct FaultsEndpoint {

	FaultsQuic *faults;
	QuicSecrets secrets;
	// the client has to prove its address
	bool retry;
	unsigned int opened;
	unsigned int closed;
	// the servers without a precise clock
	unsigned int slow;

} FaultsEndpoint;

static void *faults_endpoint_opened (void *owner, QuicConnection *connection) {

	(void) connection;
	((FaultsEndpoint *) owner)->opened += 1;

	return owner;

}

static void faults_endpoint_readable (void *owner, QuicConnection *connection) {

	(void) owner;

	QuicStream *stream = quic_streams_accept (&connection->streams);
	if (stream) {
		(void) faults_quic_read (stream);
		(void) faults_quic_write (stream);
		quic_stream_release (stream);
	}

}

static void faults_endpoint_closed (void *owner, const u64 error, const bool application) {

	(void) error;
	(void) application;
	((FaultsEndpoint *) owner)->closed += 1;

}

static void faults_endpoint_move (QuicEndpoint *endpoint, QuicConnection *client) {

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = bytes;

	const struct sockaddr_storage peer = client->path->peer;
	const struct sockaddr_storage local = client->path->local;

	while (quic_connection_send (client, &datagram, sizeof (bytes), faults_quic_now)) {
		datagram.peer = local;
		datagram.local = peer;
		(void) quic_endpoint_receive (endpoint, &datagram, faults_quic_now);
	}
	while (quic_endpoint_greet (endpoint, faults_quic_now));

	while (quic_endpoint_send (endpoint, &datagram, sizeof (bytes), faults_quic_now)) {
		datagram.peer = peer;
		datagram.local = local;
		quic_connection_receive (client, &datagram, faults_quic_now);
	}

}

// a connection through an endpoint, from its first datagram until nothing of it is left; returns whether it had its bytes
static bool faults_endpoint_connect (FaultsEndpoint *faults, const bool retry) {

	QuicParameters parameters;
	quic_parameters_init (&parameters);
	parameters.idle_timeout = FAULTS_ENDPOINT_IDLE;
	parameters.data = QUIC_TEST_DATA;
	parameters.stream_data_bidi_local = QUIC_TEST_DATA;
	parameters.stream_data_bidi_remote = QUIC_TEST_DATA;
	parameters.streams_bidi = QUIC_TEST_STREAMS;
	quic_parameters_mark (&parameters, QUIC_PARAMETER_IDLE_TIMEOUT);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_DATA);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_REMOTE);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAMS_BIDI);

	QuicEndpointSettings settings;
	(void) memset (&settings, 0, sizeof (QuicEndpointSettings));
	settings.context = faults->faults->server_context;
	settings.parameters = &parameters;
	settings.secrets = &faults->secrets;
	settings.owner.opened = faults_endpoint_opened;
	settings.owner.readable = faults_endpoint_readable;
	settings.owner.closed = faults_endpoint_closed;
	settings.endpoint_owner = faults;
	settings.n_loops = 1;
	settings.greets = true;

	size_t received = 0;
	QuicEndpoint *endpoint = quic_endpoint_create (&settings);
	QuicConnection *client = endpoint ? quic_test_side (faults->faults->client_context, NULL, NULL) : NULL;

	if (client) {
		// as if many other handshakes were waiting
		const size_t half = retry ? QUIC_ENDPOINT_HALF_RETRY : 0;
		QuicStream *stream = NULL;
		bool closed = false;

		for (unsigned int i = 0; i < FAULTS_ENDPOINT_ROUNDS; i++) {
			endpoint->half.count += half;
			faults_endpoint_move (endpoint, client);
			endpoint->half.count -= half;

			if (!stream && faults_quic_confirmed (client)) {
				stream = quic_streams_open (&client->streams, true);
				if (stream) (void) quic_stream_write (stream, (const u8 *) "GET", 3, true);
			}
			if (stream) received += faults_quic_read (stream);

			if (!closed && ((received == FAULTS_QUIC_STREAM_SIZE) || (i > (FAULTS_ENDPOINT_ROUNDS / 4)))) {
				closed = true;
				quic_connection_close (client, 0);
			}

			faults_quic_now += FAULTS_ENDPOINT_STEP;
			quic_connection_expire (client, faults_quic_now);
			quic_endpoint_expire (endpoint, faults_quic_now);
		}

		const size_t left = endpoint->half.count + endpoint->live.count + endpoint->closed.count;
		test_check_unsigned_eq (left, 0, "a connection stayed after its end");
		test_check_unsigned_eq (endpoint->table_count, 0, "an id stayed after its connection");
	}

	quic_connection_delete (client);
	quic_endpoint_delete (endpoint);
	test_check_unsigned_eq (faults->opened, faults->closed, "an owner was not told the end");

	return received == FAULTS_QUIC_STREAM_SIZE;

}

static void faults_quic_endpoint (void *data) {

	FaultsEndpoint *faults = (FaultsEndpoint *) data;

	if (faults_endpoint_connect (faults, faults->retry)) faults->faults->done += 1;
	else faults->faults->failed += 1;

	faults_disarm (FAULTS_FUNCTION_MALLOC);
	faults_disarm (FAULTS_FUNCTION_CALLOC);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	// only one: the watch has a limit of allocations
	test_check (faults_endpoint_connect (faults, faults->retry), "a connection after a failure did not end");

	OPENSSL_thread_stop ();

}

static void faults_quic_endpoint_retry (void *data) {

	((FaultsEndpoint *) data)->retry = true;
	faults_quic_endpoint (data);

}

// a server of a loop, from its start until its end, with the hello of a client
static void faults_quic_server (void *data) {

	FaultsEndpoint *faults = (FaultsEndpoint *) data;

	EventLoop *loop = event_loop_create_alone (CERVER_EVENTS_BACKEND_EPOLL);
	if (loop) {
		struct sockaddr_storage address;
		(void) memset (&address, 0, sizeof (struct sockaddr_storage));
		((struct sockaddr_in *) &address)->sin_family = AF_INET;
		((struct sockaddr_in *) &address)->sin_addr.s_addr = htonl (INADDR_LOOPBACK);

		QuicParameters parameters;
		quic_parameters_init (&parameters);

		void *owners[1] = { faults };
		QuicServerSettings settings;
		(void) memset (&settings, 0, sizeof (QuicServerSettings));
		settings.address = &address;
		settings.context = faults->faults->server_context;
		settings.parameters = &parameters;
		settings.owner.opened = faults_endpoint_opened;
		settings.owner.readable = faults_endpoint_readable;
		settings.owner.closed = faults_endpoint_closed;
		settings.owners = owners;

		QuicServer *server = quic_server_create (&loop, 1, &settings);
		QuicConnection *client = server ? quic_test_side (faults->faults->client_context, NULL, NULL) : NULL;
		if (client) {
			const struct sockaddr_storage *bound = quic_server_address (server);
			const int fd = socket (AF_INET, SOCK_DGRAM, 0);
			test_check_true (fd >= 0);

			u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
			const size_t length = quic_test_send (client, bytes, sizeof (bytes), faults_quic_now);
			if (length) (void) sendto (fd, bytes, length, 0, (const struct sockaddr *) bound, sizeof (struct sockaddr_in));

			QuicServerStats stats;
			(void) memset (&stats, 0, sizeof (QuicServerStats));
			bool answered = false;
			for (unsigned int i = 0; !answered && (i < FAULTS_QUIC_SERVER_STEPS); i++) {
				(void) event_loop_step (loop, 1);
				answered = (recv (fd, bytes, sizeof (bytes), MSG_DONTWAIT) > 0);
			}

			// without its precise clock it has the other one, that is slower
			quic_server_stats (server, 0, &stats);
			for (unsigned int i = 0; stats.clocks_failed && !answered && (i < FAULTS_QUIC_SERVER_SLOW); i++) {
				(void) event_loop_step (loop, 10);
				answered = (recv (fd, bytes, sizeof (bytes), MSG_DONTWAIT) > 0);
			}
			if (stats.clocks_failed) {
				test_check (answered, "a server without its precise clock did not answer");
				faults->slow += 1;
			}

			if (answered) faults->faults->done += 1;
			else faults->faults->failed += 1;
			(void) close (fd);
		}
		quic_connection_delete (client);

		event_loop_finish (loop);
		event_loop_run (loop);
		if (server) test_check_unsigned_eq (quic_server_delete (server), 0, "a server did not leave its loop");
		event_loop_delete (loop);
	}
	test_check_unsigned_eq (faults->opened, faults->closed, "an owner was not told the end");

	OPENSSL_thread_stop ();

}

static void faults_quic_crypto (void *data) {

	(void) data;

	static const u8 bytes[QUIC_CRYPTO_MAX_SIZE] = { 0 };

	QuicCrypto crypto;
	(void) memset (&crypto, 0, sizeof (QuicCrypto));

	// it grows while TLS has its bytes
	const u8 *lent = NULL;
	(void) quic_crypto_receive (&crypto, 0, bytes, 10, QUIC_CRYPTO_MAX_SIZE);
	(void) quic_crypto_lend (&crypto, &lent);
	(void) quic_crypto_receive (&crypto, 10, bytes, QUIC_CRYPTO_MAX_SIZE - 10, QUIC_CRYPTO_MAX_SIZE);
	quic_crypto_release (&crypto);

	(void) quic_output_append (&crypto.output, bytes, 10);
	(void) quic_output_append (&crypto.output, bytes, QUIC_CRYPTO_MAX_SIZE);

	quic_crypto_end (&crypto);

}

void faults_tests_quic (void) {

	faults_sweep_path ("quic crypto", faults_quic_crypto, NULL);

	if (quic_provider_available ()) {
		TestCertificates certificates;
		test_certificates_create (&certificates);

		TlsSettings *server = quic_test_server_settings (&certificates);
		TlsSettings *client = quic_test_client_settings (&certificates);

		FaultsQuic faults;
		(void) memset (&faults, 0, sizeof (FaultsQuic));
		faults.server_context = quic_test_context (server, true);
		faults.client_context = quic_test_context (client, false);

		faults_sweep_path ("quic connection", faults_quic_connection, &faults);
		test_check (faults.done > 0, "no run ended with everything done");
		test_check (faults.failed > 0, "no run failed");

		FaultsEndpoint endpoint;
		(void) memset (&endpoint, 0, sizeof (FaultsEndpoint));
		endpoint.faults = &faults;
		test_check_unsigned_eq (quic_secrets_init (&endpoint.secrets), 0, NULL);
		faults.done = 0;
		faults.failed = 0;

		faults_sweep_path ("quic endpoint", faults_quic_endpoint, &endpoint);
		faults_sweep_path ("quic endpoint with a Retry", faults_quic_endpoint_retry, &endpoint);
		test_check (faults.done > 0, "no run of the endpoint ended with everything done");
		test_check (faults.failed > 0, "no run of the endpoint failed");

		faults.done = 0;
		faults.failed = 0;
		faults_sweep_path ("quic server", faults_quic_server, &endpoint);
		test_check (faults.done > 0, "no server answered");
		test_check (faults.failed > 0, "no server failed");
		test_check (endpoint.slow > 0, "no server was without its precise clock");

		cerver_crypto_provider_tls_context_release (faults.server_context);
		cerver_crypto_provider_tls_context_release (faults.client_context);

		tls_settings_delete (server);
		tls_settings_delete (client);

		test_certificates_delete (&certificates);
	}

}
