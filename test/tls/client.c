#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/client/events.h>
#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/connection/lifecycle.h>
#include <cerver/network/network.h>
#include <cerver/network/socket.h>
#include <cerver/packets/packets.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/client.h>
#include <cerver/tls/tls.h>

#include "../test.h"
#include "tls.h"

// the ports after the ones of the WebSocket test
#define CLIENT_PORT_BASE				(TLS_TEST_PORT_BASE + (1 << 8))

#define CLIENT_ADDRESS					"127.0.0.1"

#define CLIENT_THREADS					4

// the deadline of the handshakes of the cerver: a plain client never sends its hello
#define CLIENT_HANDSHAKE_TIMEOUT		(1 << 9)

// how long a plain socket waits for the close of the cerver, after its deadline
#define CLIENT_MILLISECONDS_PER_SECOND	1000
#define CLIENT_NANOSECONDS_PER_MILLISECOND	1000000
#define CLIENT_PLAIN_MARGIN_SECONDS		4

// the deadline of a handshake with a peer that never answers, longer than what its test takes to end it
#define CLIENT_SILENT_HANDSHAKE_MILLISECONDS	(1 << 16)

// the first byte of a record of the handshake (RFC 8446 section 5.1)
#define CLIENT_RECORD_HANDSHAKE			22
#define CLIENT_RECORD_VERSION_MAJOR		3
#define CLIENT_RECORD_START				2

// a connect that can not work fails before its first wait
#define CLIENT_NO_WAIT_MILLISECONDS		(1 << 9)

// the relay cuts each connection after a time, while a thread sends
#define CLIENT_RELAY_CONNECTIONS		4
#define CLIENT_RELAY_MILLISECONDS		(1 << 8)
#define CLIENT_RELAY_POLL_MILLISECONDS	(1 << 5)
#define CLIENT_RELAY_BUFFER_SIZE		(1 << 14)
#define CLIENT_RELAY_FDS				2

#define CLIENT_SENDER_PAUSE_MICROSECONDS	(1 << 10)

static u16 client_port = CLIENT_PORT_BASE;

static unsigned int client_connected_events = 0;
static unsigned int client_failed_events = 0;

static void *client_cerver_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static void client_wait_listen (const u16 port) {

	bool listening = false;
	for (unsigned int attempt = 0; !listening && (attempt < (1 << 9)); attempt++) {
		const int fd = socket (AF_INET, SOCK_STREAM, 0);
		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (address));
		address.sin_family = AF_INET;
		address.sin_port = htons (port);
		address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

		listening = !connect (fd, (struct sockaddr *) &address, sizeof (address));
		(void) close (fd);

		if (!listening) (void) usleep (1 << 12);
	}

	test_check_true (listening);

}

// a plain TCP socket that sends nothing
static int client_connect_silent (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_gt (fd, -1);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	test_check_int_eq (connect (fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);

	return fd;

}

// the monotonic clock in milliseconds
static u64 client_milliseconds (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * CLIENT_MILLISECONDS_PER_SECOND) + ((u64) now.tv_nsec / CLIENT_NANOSECONDS_PER_MILLISECOND);

}

// a plain TCP socket that never sends its hello: the cerver sends nothing and closes it at the deadline of its
// handshake (a client of cerver can not be used here: client_connect_to_cerver () returns 0 when its first read
// fails, after the receive already released the connection)
static void client_check_plain (const u16 port) {

	const int fd = client_connect_silent (port);

	const time_t seconds = (time_t) (
		(test_milliseconds (CLIENT_HANDSHAKE_TIMEOUT) / CLIENT_MILLISECONDS_PER_SECOND) + CLIENT_PLAIN_MARGIN_SECONDS
	);

	test_check_int_eq (sock_set_timeout (fd, seconds), 0, NULL);

	char byte = 0;
	test_check_int_eq ((int) recv (fd, &byte, sizeof (byte), 0), 0, "the cerver sent bytes to a client without TLS");

	(void) close (fd);

}

// a CUSTOM cerver with TLS: its info packet is the first thing that goes encrypted, after the handshake that runs
// in the pool of its TLS
static Cerver *client_cerver_start (
	const char *chain, const char *key, const u16 port, const CerverHandlerType type, pthread_t *thread
) {

	Cerver *cerver = cerver_create (CERVER_TYPE_CUSTOM, "tls-custom", port, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, type);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, CLIENT_THREADS);

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, chain, key), 0, NULL);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (CLIENT_HANDSHAKE_TIMEOUT));
	test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);

	test_check_int_eq (pthread_create (thread, NULL, client_cerver_thread, cerver), 0, NULL);
	client_wait_listen (port);

	return cerver;

}

static void client_cerver_stop (Cerver *cerver, pthread_t thread) {

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static void client_set_test_tls (
	Client *client, const TestCertificates *certificates, const char *server_name, const unsigned int milliseconds
) {

	TlsSettings *settings = tls_settings_create ();
	tls_settings_set_handshake_timeout_milliseconds (settings, milliseconds);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	if (server_name) test_check_unsigned_eq (tls_settings_set_server_name (settings, server_name), 0, NULL);
	test_check_unsigned_eq (client_set_tls (client, settings), 0, NULL);

}

static Client *client_with_timeout (
	const TestCertificates *certificates, const char *server_name, const unsigned int milliseconds
) {

	Client *client = client_create ();
	test_check_ptr (client);

	client_set_test_tls (client, certificates, server_name, milliseconds);

	return client;

}

static Client *client_with_tls (const TestCertificates *certificates, const char *server_name) {

	return client_with_timeout (certificates, server_name, TLS_HANDSHAKE_TIMEOUT_MILLISECONDS_DEFAULT);

}

// connects, reads the info packet of the cerver, and closes
// returns true when the info of the cerver arrived (a plain connect to a cerver with TLS connects, but its
// cerver never sends it)
static bool client_check_connect (Client *client, const u16 port) {

	Connection *connection = client_connection_create (client, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	connection_set_max_sleep (connection, 1);

	bool reported = false;

	// a connect that fails keeps the connection
	if (client_connect (client, connection)) {
		(void) client_connection_drop (NULL, client, connection);
	}

	// a first read that fails has ended the connection, so it is not used after it
	else if (!client_connection_get_next_packet (client, connection)) {
		reported = (connection->cerver_report != NULL);
		(void) client_connection_drop (NULL, client, connection);
	}

	return reported;

}

static void client_check_model (const TestCertificates *certificates, const CerverHandlerType type) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, type, &thread
	);

	// the address of the connection is verified in the IP of the certificate
	Client *client = client_with_tls (certificates, NULL);
	test_check_true (client_check_connect (client, port));

	// a second connection resumes the session of the first one
	test_check_true (client_check_connect (client, port));

	TlsStats stats;
	test_check_unsigned_eq (client_tls_get_stats (client, &stats), 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 2, NULL);
	test_check_true (stats.resumed >= 1);

	client_delete (client);

	// a name that is not in the certificate never verifies
	client = client_with_tls (certificates, "other.test");
	test_check_false (client_check_connect (client, port));
	client_delete (client);

	// a client that never sends its hello holds a thread of the pool of the TLS, never the accept of the cerver:
	// the next client gets its info long before the deadline of the first handshake
	const int silent = client_connect_silent (port);
	client = client_with_tls (certificates, NULL);
	const u64 started = client_milliseconds ();
	test_check_true (client_check_connect (client, port));
	test_check_true ((client_milliseconds () - started) < (u64) (test_milliseconds (CLIENT_HANDSHAKE_TIMEOUT) / 2));
	client_delete (client);
	(void) close (silent);

	// a client without TLS gets nothing from a cerver with it: the handshake of the cerver ends with its deadline
	client_check_plain (port);

	TlsStats cerver_stats;
	test_check_unsigned_eq (cerver_tls_get_stats (cerver, &cerver_stats), 0, NULL);
	test_check_true (cerver_stats.handshakes >= 2);

	client_cerver_stop (cerver, thread);

}

static bool client_check_name (
	const TestCertificates *certificates, const char *chain, const char *key, const char *name
) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (chain, key, port, CERVER_HANDLER_TYPE_THREADS, &thread);

	Client *client = client_with_tls (certificates, name);
	const bool connected = client_check_connect (client, port);
	client_delete (client);

	client_cerver_stop (cerver, thread);

	return connected;

}

// the name of a cerver is only looked for in the alternative names of its certificate, never in its common name
static void test_client_common_name (const TestCertificates *certificates) {

	test_check_true (client_check_name (
		certificates, certificates->other_chain, certificates->other_key, "other.test"
	));

	test_check_false (client_check_name (
		certificates, certificates->unnamed_chain, certificates->unnamed_key, "unnamed.test"
	));

}

static Connection *client_application_connection (const u16 port) {

	Connection *connection = connection_create_complete ();
	test_check_ptr (connection);
	connection_set_values (connection, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	connection_set_max_sleep (connection, 1);
	test_check_unsigned_eq (connection_init (connection), 0, NULL);

	return connection;

}

static unsigned int client_handshakes (const Client *client) {

	TlsStats stats;
	test_check_unsigned_eq (client_tls_get_stats (client, &stats), 0, NULL);

	return (unsigned int) stats.handshakes;

}

// waits for the handshakes of the client, for up to TEST_WAIT_SECONDS
static bool client_wait_handshakes (const Client *client, const unsigned int handshakes) {

	const u64 deadline = client_milliseconds () + (TEST_WAIT_SECONDS * CLIENT_MILLISECONDS_PER_SECOND);
	while ((client_handshakes (client) < handshakes) && (client_milliseconds () < deadline)) (void) usleep (1 << 12);

	return (client_handshakes (client) == handshakes);

}

// a connection that the application creates has the TLS of the client that it is registered to
static void test_client_registered (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_tls (certificates, NULL);

	Connection *registered = client_application_connection (port);
	test_check_int_eq (client_connection_register (client, registered), 0, NULL);
	test_check_unsigned_eq (client_connect (client, registered), 0, NULL);
	test_check_ptr (registered->socket->tls);
	test_check_unsigned_eq (client_handshakes (client), 1, NULL);
	(void) client_connection_end (client, registered);

	Connection *added = client_application_connection (port);
	test_check_unsigned_eq (client_connection_add (client, added), 0, NULL);
	test_check_unsigned_eq (client_connect (client, added), 0, NULL);
	test_check_ptr (added->socket->tls);
	test_check_unsigned_eq (client_handshakes (client), 2, NULL);
	(void) client_connection_end (client, added);

	client_delete (client);

	client_cerver_stop (cerver, thread);

}

// the async connects have the same TLS
static void test_client_registered_async (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_tls (certificates, NULL);

	Connection *connection = client_application_connection (port);
	test_check_int_eq (client_connection_register (client, connection), 0, NULL);
	test_check_unsigned_eq (client_connect_to_cerver_async (client, connection), 0, NULL);
	test_check_true (client_wait_handshakes (client, 1));

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	client_cerver_stop (cerver, thread);

}

// a client with TLS does not connect a connection that is not registered to it
static void test_client_unregistered (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_tls (certificates, NULL);

	Connection *connection = client_application_connection (port);
	test_check_unsigned_eq (client_connect (client, connection), 1, "connected without being registered");
	(void) socket_close (connection->socket);
	connection_delete (connection);

	client_delete (client);

	client_cerver_stop (cerver, thread);

}

static void test_client_foreign (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_tls (certificates, NULL);
	Client *other = client_create ();
	test_check_ptr (other);

	Connection *connection = client_connection_create (other, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	test_check_unsigned_eq (client_connect (client, connection), 1, "connected with the connection of another client");
	test_check_unsigned_eq (client_handshakes (client), 0, NULL);

	(void) client_connection_end (other, connection);

	// the same with a client without TLS, and the connection of the one that has it
	connection = client_connection_create (client, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	test_check_unsigned_eq (client_connect (other, connection), 1, "connected with the connection of a client with TLS");
	test_check_unsigned_eq (client_handshakes (client), 0, NULL);

	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);
	test_check_int_eq (client_connection_start (other, connection), 1, "started with a client without TLS");

	(void) client_connection_end (client, connection);
	client_delete (other);
	client_delete (client);

	client_cerver_stop (cerver, thread);

}

// a connection that is taken out of its client can outlive it
static void test_client_removed (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *other = client_create ();
	test_check_ptr (other);

	for (unsigned int turn = 0; turn < 2; turn++) {
		Client *client = client_with_tls (certificates, NULL);

		Connection *connection = client_connection_create (client, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
		test_check_ptr (connection);

		test_check_int_eq (
			turn ? client_connection_remove (client, connection) : client_connection_unregister (client, connection), 0, NULL
		);

		client_delete (client);

		// without a client with TLS it connects in the clear
		test_check_unsigned_eq (client_connect (other, connection), 0, NULL);
		test_check_null_ptr (connection->socket->tls);

		connection_end (connection);
		connection_delete (connection);
	}

	client_delete (other);

	client_cerver_stop (cerver, thread);

}

// a connection that connects again makes a new handshake
static void test_client_reconnect (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_tls (certificates, NULL);

	Connection *connection = client_connection_create (client, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	connection_set_attempt_reconnect (connection, 1);

	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	test_check_unsigned_eq (client_handshakes (client), 1, NULL);

	client_cerver_stop (cerver, thread);

	cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	test_check (client_wait_handshakes (client, 2), "the connection did not make a handshake when it connected again");

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	client_cerver_stop (cerver, thread);

}

static void *client_event_count (void *event_data_ptr) {

	ClientEventData *event_data = (ClientEventData *) event_data_ptr;

	(void) __atomic_add_fetch ((unsigned int *) event_data->action_args, 1, __ATOMIC_SEQ_CST);

	client_event_data_delete (event_data);

	return NULL;

}

static Client *client_with_events (const TestCertificates *certificates, const unsigned int milliseconds) {

	__atomic_store_n (&client_connected_events, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&client_failed_events, 0, __ATOMIC_SEQ_CST);

	Client *client = client_with_timeout (certificates, NULL, milliseconds);

	test_check_unsigned_eq (client_event_register (
		client, CLIENT_EVENT_CONNECTED, client_event_count, &client_connected_events, NULL, false, false
	), 0, NULL);

	test_check_unsigned_eq (client_event_register (
		client, CLIENT_EVENT_CONNECTION_FAILED, client_event_count, &client_failed_events, NULL, false, false
	), 0, NULL);

	return client;

}

// the application connects a connection that it took out of its client with TLS
static void test_client_removed_connect (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_tls (certificates, NULL);

	Connection *connection = client_connection_create (client, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);
	test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);
	(void) socket_close (connection->socket);

	const u64 start = client_milliseconds ();
	test_check_int_eq (connection_connect (connection), 1, "connected without its TLS");
	test_check ((client_milliseconds () - start) < test_milliseconds (CLIENT_NO_WAIT_MILLISECONDS), "it waited to fail");
	test_check_int_eq (connection->socket->sock_fd, -1, NULL);

	connection_delete (connection);
	client_delete (client);

	client_cerver_stop (cerver, thread);

}

// a connection that is taken out of its client while it works still connects again with the TLS of that client
static void test_client_reconnect_unregistered (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_tls (certificates, NULL);

	Connection *connection = client_connection_create (client, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);

	client_cerver_stop (cerver, thread);

	cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	test_check (client_wait_handshakes (client, 2), "the unregistered connection did not make a handshake");

	// the client ends it again
	test_check_int_eq (client_connection_register (client, connection), 0, NULL);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	client_cerver_stop (cerver, thread);

}

// the client is deleted while the application keeps a connection that it took out of it, and then the cerver goes
static void test_client_removed_teardown (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_tls (certificates, NULL);

	Connection *connection = client_connection_create (client, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	// the thread of the connection still uses the client, and the teardown waits for it
	test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	// the cerver still accepts connections
	(void) socket_close (connection->socket);
	test_check_int_eq (connection_connect (connection), 1, "connected without its TLS");
	connection_delete (connection);

	client_cerver_stop (cerver, thread);

}

typedef struct ClientRelay {

	int listener;
	u16 cerver_port;

	unsigned int connections;
	unsigned int records;

	// the first connection is not cut before the client is connected
	unsigned int started;

} ClientRelay;

static bool client_relay_copy (const int from, const int to) {

	char buffer[CLIENT_RELAY_BUFFER_SIZE];
	const ssize_t received = recv (from, buffer, sizeof (buffer), 0);

	return (received > 0) && (send (to, buffer, (size_t) received, MSG_NOSIGNAL) == received);

}

static void client_relay_forward (ClientRelay *relay, const int client_fd, const int cerver_fd) {

	struct pollfd fds[CLIENT_RELAY_FDS] = { { client_fd, POLLIN, 0 }, { cerver_fd, POLLIN, 0 } };
	const u64 deadline = client_milliseconds () + test_milliseconds (CLIENT_RELAY_MILLISECONDS);

	bool open = true;
	while (open && ((client_milliseconds () < deadline) || !__atomic_load_n (&relay->started, __ATOMIC_SEQ_CST))) {
		if (poll (fds, CLIENT_RELAY_FDS, CLIENT_RELAY_POLL_MILLISECONDS) > 0) {
			if (fds[0].revents) open = client_relay_copy (client_fd, cerver_fd);
			if (open && fds[1].revents) open = client_relay_copy (cerver_fd, client_fd);
		}
	}

}

// the first bytes of each connection are read before they are sent to the cerver
static void *client_relay_thread (void *relay_ptr) {

	ClientRelay *relay = (ClientRelay *) relay_ptr;

	for (unsigned int index = 0; index < CLIENT_RELAY_CONNECTIONS; index++) {
		const int client_fd = accept (relay->listener, NULL, NULL);
		test_check_int_gt (client_fd, -1);

		u8 start[CLIENT_RECORD_START] = { 0, 0 };
		const ssize_t received = recv (client_fd, start, sizeof (start), MSG_PEEK | MSG_WAITALL);
		if (
			(received == (ssize_t) sizeof (start))
			&& (start[0] == CLIENT_RECORD_HANDSHAKE) && (start[1] == CLIENT_RECORD_VERSION_MAJOR)
		) {
			test_counter_add (&relay->records);
		}

		const int cerver_fd = client_connect_silent (relay->cerver_port);
		client_relay_forward (relay, client_fd, cerver_fd);
		(void) close (cerver_fd);
		(void) close (client_fd);

		test_counter_add (&relay->connections);
	}

	return NULL;

}

static int client_relay_listen (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_gt (fd, -1);

	const int reuse = 1;
	(void) setsockopt (fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof (reuse));

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	test_check_int_eq (bind (fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);
	test_check_int_eq (listen (fd, CLIENT_RELAY_CONNECTIONS), 0, NULL);

	return fd;

}

typedef struct ClientSender {

	Client *client;
	Connection *connection;
	bool stop;

} ClientSender;

static void *client_sender_thread (void *sender_ptr) {

	ClientSender *sender = (ClientSender *) sender_ptr;

	Packet *packet = packet_create_ping ();
	test_check_ptr (packet);
	packet_set_network_values (packet, NULL, sender->client, sender->connection, NULL);

	// the sends fail while there is no connection, and the pause leaves a turn to the thread that connects again
	while (!__atomic_load_n (&sender->stop, __ATOMIC_SEQ_CST)) {
		(void) packet_send (packet, 0, NULL, false);
		(void) usleep (CLIENT_SENDER_PAUSE_MICROSECONDS);
	}

	packet_delete (packet);

	return NULL;

}

// a thread sends all the time while the connection is cut and connects again, and the TLS of its client is replaced:
// each one starts with a handshake
static void test_client_reconnect_sending (const TestCertificates *certificates) {

	const u16 port = client_port++;
	const u16 relay_port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	ClientRelay relay = { client_relay_listen (relay_port), port, 0, 0, 0 };
	pthread_t relay_thread;
	test_check_int_eq (pthread_create (&relay_thread, NULL, client_relay_thread, &relay), 0, NULL);

	Client *client = client_with_tls (certificates, NULL);

	Connection *connection = client_connection_create (client, CLIENT_ADDRESS, relay_port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	test_counter_add (&relay.started);

	ClientSender sender = { client, connection, false };
	pthread_t sender_thread;
	test_check_int_eq (pthread_create (&sender_thread, NULL, client_sender_thread, &sender), 0, NULL);

	// the application replaces the TLS of the client while the connection uses it
	const u64 deadline = client_milliseconds () + (TEST_WAIT_SECONDS * CLIENT_MILLISECONDS_PER_SECOND);
	while (
		(__atomic_load_n (&relay.connections, __ATOMIC_SEQ_CST) < CLIENT_RELAY_CONNECTIONS)
		&& (client_milliseconds () < deadline)
	) {
		client_set_test_tls (client, certificates, NULL, TLS_HANDSHAKE_TIMEOUT_MILLISECONDS_DEFAULT);
		(void) usleep (1 << 12);
	}

	test_check_unsigned_eq (relay.connections, CLIENT_RELAY_CONNECTIONS, NULL);

	__atomic_store_n (&sender.stop, true, __ATOMIC_SEQ_CST);
	test_check_int_eq (pthread_join (sender_thread, NULL), 0, NULL);
	test_check_int_eq (pthread_join (relay_thread, NULL), 0, NULL);
	(void) close (relay.listener);

	test_check_unsigned_eq (relay.records, CLIENT_RELAY_CONNECTIONS, "a connection did not start with a handshake");

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	client_cerver_stop (cerver, thread);

}

// a certificate that stops being valid between two connects fails each attempt, and the connection keeps trying
static void test_client_reconnect_refused (const TestCertificates *certificates) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_events (certificates, TLS_HANDSHAKE_TIMEOUT_MILLISECONDS_DEFAULT);

	Connection *connection = client_connection_create (client, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	client_cerver_stop (cerver, thread);

	// the certificate of this one does not have the address of the connection
	cerver = client_cerver_start (
		certificates->unnamed_chain, certificates->unnamed_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	const unsigned int failed = __atomic_load_n (&client_failed_events, __ATOMIC_SEQ_CST) + 2;
	test_check_true (test_wait_counter (&client_failed_events, failed, TEST_WAIT_SECONDS) >= failed);
	test_check_unsigned_eq (__atomic_load_n (&client_connected_events, __ATOMIC_SEQ_CST), 1, "connected without its TLS");
	test_check_unsigned_eq (client_handshakes (client), 1, NULL);

	client_cerver_stop (cerver, thread);

	cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	test_check_true (client_wait_handshakes (client, 2));
	test_check_unsigned_eq (test_wait_counter (&client_connected_events, 2, TEST_WAIT_SECONDS), 2, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	client_cerver_stop (cerver, thread);

}

static int client_listen_silent (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_gt (fd, -1);

	const int reuse = 1;
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof (reuse)), 0, NULL);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	test_check_int_eq (bind (fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);
	test_check_int_eq (listen (fd, 1), 0, NULL);
	test_check_int_eq (sock_set_timeout (fd, TEST_WAIT_SECONDS), 0, NULL);

	return fd;

}

typedef enum ClientSilentEnd {

	CLIENT_SILENT_END_CONNECTION,
	CLIENT_SILENT_END_TEARDOWN,
	CLIENT_SILENT_END_TAKEN_OUT

} ClientSilentEnd;

// a peer that accepts the connection and never answers its handshake: another thread can not send meanwhile,
// and the end of the connection does not wait for the deadline of the handshake
static void client_check_reconnect_silent (const TestCertificates *certificates, const ClientSilentEnd end) {

	const u16 port = client_port++;

	pthread_t thread;
	Cerver *cerver = client_cerver_start (
		certificates->server_chain, certificates->server_key, port, CERVER_HANDLER_TYPE_POLL, &thread
	);

	Client *client = client_with_events (certificates, CLIENT_SILENT_HANDSHAKE_MILLISECONDS);

	Connection *connection = client_connection_create (client, CLIENT_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	client_cerver_stop (cerver, thread);

	const int listener = client_listen_silent (port);
	const int accepted = accept (listener, NULL, NULL);
	test_check (accepted > -1, "the connection did not connect again");
	test_check_int_eq (sock_set_timeout (accepted, TEST_WAIT_SECONDS), 0, NULL);

	Packet *packet = packet_generate_request (PACKET_TYPE_TEST, 0, NULL, 0);
	test_check_ptr (packet);
	packet_set_network_values (packet, NULL, client, connection, NULL);
	test_check_unsigned_eq (packet_send (packet, 0, NULL, false), 1, "a packet was sent before the end of the handshake");
	packet_delete (packet);

	unsigned char first = 0;
	test_check_int_eq ((int) recv (accepted, &first, sizeof (first), 0), 1, NULL);
	test_check_unsigned_eq (first, CLIENT_RECORD_HANDSHAKE, "the first byte is not of a handshake");

	// the handshake that waits keeps the TLS that it started with
	client_set_test_tls (client, certificates, NULL, CLIENT_SILENT_HANDSHAKE_MILLISECONDS);

	const u64 started = client_milliseconds ();
	if (end == CLIENT_SILENT_END_CONNECTION) {
		test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	}

	else if (end == CLIENT_SILENT_END_TAKEN_OUT) {
		test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);
		connection_delete (connection);
	}

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	test_check (
		(client_milliseconds () - started) < (CLIENT_SILENT_HANDSHAKE_MILLISECONDS / 2),
		"the end waited for the handshake"
	);

	test_check_unsigned_eq (__atomic_load_n (&client_connected_events, __ATOMIC_SEQ_CST), 1, NULL);

	(void) close (accepted);
	(void) close (listener);

}

static void test_client_reconnect_silent (const TestCertificates *certificates) {

	client_check_reconnect_silent (certificates, CLIENT_SILENT_END_CONNECTION);
	client_check_reconnect_silent (certificates, CLIENT_SILENT_END_TEARDOWN);
	client_check_reconnect_silent (certificates, CLIENT_SILENT_END_TAKEN_OUT);

}

void tls_tests_client (const TestCertificates *certificates) {

	(void) printf ("Testing TLS client...\n");

	client_check_model (certificates, CERVER_HANDLER_TYPE_THREADS);
	client_check_model (certificates, CERVER_HANDLER_TYPE_POLL);
	test_client_common_name (certificates);
	test_client_registered (certificates);
	test_client_registered_async (certificates);
	test_client_unregistered (certificates);
	test_client_foreign (certificates);
	test_client_removed (certificates);
	test_client_reconnect (certificates);
	test_client_removed_connect (certificates);
	test_client_reconnect_unregistered (certificates);
	test_client_removed_teardown (certificates);
	test_client_reconnect_sending (certificates);
	test_client_reconnect_refused (certificates);
	test_client_reconnect_silent (certificates);

	(void) printf ("Done!\n");

}
