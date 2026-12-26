#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <poll.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <cerver/types/types.h>

#include <cerver/client/client.h>
#include <cerver/client/connect.h>

#include <cerver/client/requests.h>

#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/connection/lifecycle.h>
#include <cerver/connection/send.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/files/cerver.h>

#include <cerver/handler/handler.h>

#include <cerver/network/network.h>

#include <cerver/packets/packets.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/client.h>
#include <cerver/tls/tls.h>

#include "../address.h"
#include "../test.h"
#include "tls.h"

// the clients of cerver with TLS, over TCP, against a cerver that cerver_start () started

#define CLIENTS_TEST_NAME				"tls-clients"
#define CLIENTS_TEST_PORT				7445
#define CLIENTS_TEST_SILENT_PORT		7446

// the handshake of the cerver whose clients are silent and the longest one of a client, in milliseconds
#define CLIENTS_TEST_HANDSHAKE_SHORT	512
#define CLIENTS_TEST_HANDSHAKE_LONG		65536

// a host with an IPv4 and an IPv6 address, the IPv4 one goes first
#define CLIENTS_TEST_HOST				"localhost"

// the deadline of the handshake that an UDP connection must not make, and of one that nobody answers, in milliseconds
#define CLIENTS_TEST_UDP_TIMEOUT		128
#define CLIENTS_TEST_REFUSED_TIMEOUT	128

// the milliseconds in which a connection that connects again each second would have done it twice
#define CLIENTS_TEST_NO_RECONNECT		2560

// the seconds of a backoff that must not start
#define CLIENTS_TEST_MAX_SLEEP_LONG		16

// a client that waits less than this did not wait for its handshake, in seconds
#define CLIENTS_TEST_SOON				4

// the nanoseconds between two looks at a count: 2^22
#define CLIENTS_TEST_POLL_NANOSECONDS	4194304

#define CLIENTS_TEST_REQUEST			1

// the bytes of the packets that go and come back: a small one, and one of many records
#define CLIENTS_TEST_SMALL				64
#define CLIENTS_TEST_LARGE				((1 << 16) - (1 << 10))

#define CLIENTS_TEST_PATTERN			251

// a buffer of a client that is smaller than a record
#define CLIENTS_TEST_BUFFER				512

// the packets that wait in a send queue when its connection ends, the bytes of each one, and how many times
#define CLIENTS_TEST_QUEUED				512
#define CLIENTS_TEST_QUEUED_SIZE		16384
#define CLIENTS_TEST_QUEUED_ROUNDS		8

// the milliseconds that the thread of a send queue gets to fill the socket of its peer: 2^6
#define CLIENTS_TEST_SETTLE				64

// the milliseconds of a second and the nanoseconds of a millisecond
#define CLIENTS_TEST_MILLISECONDS		1000
#define CLIENTS_TEST_NANOSECONDS		1000000L

// the ways of the application to register a connection that it made
#define CLIENTS_TEST_REGISTERS			2

// a file that a client sends, and where
#define CLIENTS_TEST_PATH_SIZE			(TEST_CERTIFICATE_PATH_SIZE * 2)
#define CLIENTS_TEST_FILE_SIZE			((1 << 17) + 1)
#define CLIENTS_TEST_FILE_NAME			"sent.bin"
#define CLIENTS_TEST_FOLDER_MODE		0700

// the first byte of a record of a handshake: what a client with TLS sends first
#define CLIENTS_TEST_RECORD_HANDSHAKE	0x16

static const TestCertificates *clients_certificates = NULL;

// the packets that came back whole, and the ones that did not
static unsigned int clients_echoed = 0;
static unsigned int clients_broken = 0;

// the files that arrived whole
static unsigned int clients_files = 0;

// while it is set the handler of the cerver does not return, so its thread reads nothing; the packets that it held
static bool clients_hold = false;
static unsigned int clients_held = 0;

typedef struct ClientsCerver {

	Cerver *cerver;
	pthread_t thread;

} ClientsCerver;

#pragma region cerver

static bool clients_wait_count (const unsigned int *count, const unsigned int value) {

	const struct timespec interval = { 0, CLIENTS_TEST_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	while ((__atomic_load_n (count, __ATOMIC_ACQUIRE) < value) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
	}

	return __atomic_load_n (count, __ATOMIC_ACQUIRE) >= value;

}

static void clients_send (
	Cerver *cerver, Client *client, Connection *connection, const void *data, const size_t size
) {

	Packet *packet = packet_generate_request (PACKET_TYPE_APP, CLIENTS_TEST_REQUEST, data, size);
	test_check_ptr (packet);

	size_t sent = 0;
	(void) packet_send_to (packet, &sent, false, cerver, client, connection, NULL);

	packet_delete (packet);

}

// the cerver sends back what it got
static void clients_cerver_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	const struct timespec interval = { 0, CLIENTS_TEST_POLL_NANOSECONDS };
	if (__atomic_load_n (&clients_hold, __ATOMIC_ACQUIRE)) (void) __atomic_fetch_add (&clients_held, 1, __ATOMIC_ACQ_REL);
	while (__atomic_load_n (&clients_hold, __ATOMIC_ACQUIRE)) (void) nanosleep (&interval, NULL);

	clients_send (packet->cerver, packet->client, packet->connection, packet->data, packet->data_size);

}

static void clients_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;
	const u8 *data = (const u8 *) packet->data;

	bool whole = true;
	for (size_t index = 0; index < packet->data_size; index++) {
		whole = whole && (data[index] == (u8) (index % CLIENTS_TEST_PATTERN));
	}

	(void) __atomic_fetch_add (whole ? &clients_echoed : &clients_broken, 1, __ATOMIC_ACQ_REL);

}

static void *clients_cerver_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static int clients_socket (const u16 port, struct sockaddr_in *address) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd >= 0, "socket () failed");

	(void) memset (address, 0, sizeof (struct sockaddr_in));
	address->sin_family = AF_INET;
	address->sin_port = htons (port);
	(void) inet_pton (AF_INET, TEST_DEFAULT_ADDRESS, &address->sin_addr);

	return fd;

}

static void clients_uploaded (Cerver *cerver, Client *client, Connection *connection, const char *saved_filename) {

	(void) cerver;
	(void) client;
	(void) connection;

	FILE *file = saved_filename ? fopen (saved_filename, "rb") : NULL;
	if (file) {
		size_t size = 0;
		bool same = true;
		for (int byte = fgetc (file); byte != EOF; byte = fgetc (file)) {
			same = same && ((u8) byte == (u8) (size % CLIENTS_TEST_PATTERN));
			size += 1;
		}

		(void) fclose (file);
		(void) unlink (saved_filename);

		if (same && (size == CLIENTS_TEST_FILE_SIZE)) (void) __atomic_fetch_add (&clients_files, 1, __ATOMIC_ACQ_REL);
	}

}

// with a folder for its uploads it is a cerver of files
static void clients_cerver_start_with (
	ClientsCerver *served, const char *chain, const char *key, const CerverHandlerType handler_type, const char *uploads
) {

	served->cerver = cerver_create (
		uploads ? CERVER_TYPE_FILES : CERVER_TYPE_CUSTOM, CLIENTS_TEST_NAME, CLIENTS_TEST_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	test_check_ptr (served->cerver);

	if (uploads) {
		FileCerver *file_cerver = (FileCerver *) served->cerver->cerver_data;
		file_cerver_set_uploads_path (file_cerver, uploads);
		file_cerver_set_file_upload_cb (file_cerver, clients_uploaded);
	}

	test_check_unsigned_eq (cerver_set_bind_address (served->cerver, TEST_DEFAULT_ADDRESS), 0, NULL);
	cerver_set_handler_type (served->cerver, handler_type);
	cerver_set_reusable_address_flags (served->cerver, true);

	Handler *handler = handler_create (clients_cerver_handler);
	test_check_ptr (handler);
	handler_set_direct_handle (handler, true);
	cerver_set_app_handlers (served->cerver, handler, NULL);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, chain, key), 0, NULL);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (CLIENTS_TEST_HANDSHAKE_SHORT));
	test_check_unsigned_eq (cerver_set_tls (served->cerver, settings), 0, NULL);

	test_check_int_eq (pthread_create (&served->thread, NULL, clients_cerver_thread, served->cerver), 0, NULL);

	const struct timespec interval = { 0, CLIENTS_TEST_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	bool listening = false;
	while (!listening && (test_wait_now () < deadline)) {
		struct sockaddr_in address;
		const int fd = clients_socket (CLIENTS_TEST_PORT, &address);
		listening = !connect (fd, (struct sockaddr *) &address, sizeof (address));
		(void) close (fd);

		if (!listening) (void) nanosleep (&interval, NULL);
	}

	test_check_true (listening);

}

static void clients_cerver_start (
	ClientsCerver *served, const char *chain, const char *key, const CerverHandlerType handler_type
) {

	clients_cerver_start_with (served, chain, key, handler_type, NULL);

}

static void clients_cerver_stop (ClientsCerver *served) {

	test_check_unsigned_eq (cerver_shutdown (served->cerver), 0, NULL);
	test_check_int_eq (pthread_join (served->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (served->cerver), 0, NULL);

}

#pragma endregion

#pragma region clients

static Client *clients_client (const char *authority, const char *server_name, const unsigned int timeout) {

	Client *client = client_create ();
	test_check_ptr (client);

	Handler *handler = handler_create (clients_handler);
	test_check_ptr (handler);
	handler_set_direct_handle (handler, true);
	client_set_app_handlers (client, handler, NULL);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_set_ca (settings, authority, NULL), 0, NULL);
	if (server_name) test_check_unsigned_eq (tls_settings_set_server_name (settings, server_name), 0, NULL);
	if (timeout) tls_settings_set_handshake_timeout_milliseconds (settings, timeout);
	test_check_unsigned_eq (client_set_tls (client, settings), 0, NULL);

	return client;

}

static Connection *clients_connection_to (Client *client, const char *host, const u16 port) {

	Connection *connection = client_connection_create (client, host, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);

	// a single attempt
	connection_set_max_sleep (connection, 1);

	return connection;

}

static Connection *clients_connection (Client *client, const u16 port) {

	return clients_connection_to (client, TEST_DEFAULT_ADDRESS, port);

}

// connects and reads the info of the cerver, the first thing that it sends; returns whether it arrived
static bool clients_reads_info (Client *client) {

	Connection *connection = clients_connection (client, CLIENTS_TEST_PORT);

	bool reported = false;

	if (client_connect (client, connection)) {
		(void) client_connection_end (client, connection);
	}

	// a first read that failed already released the connection
	else if (!client_connection_get_next_packet (client, connection)) {
		reported = (connection->cerver_report != NULL);

		(void) client_connection_end (client, connection);
	}

	return reported;

}

static TlsStats clients_stats (const Client *client) {

	TlsStats stats;
	test_check_unsigned_eq (client_tls_get_stats (client, &stats), 0, NULL);

	return stats;

}

// a packet that goes to the cerver and comes back whole
static void clients_echo (Client *client, Connection *connection, const size_t size) {

	const unsigned int before = __atomic_load_n (&clients_echoed, __ATOMIC_ACQUIRE);

	u8 *data = (u8 *) malloc (size);
	test_check_ptr (data);
	for (size_t index = 0; index < size; index++) data[index] = (u8) (index % CLIENTS_TEST_PATTERN);

	clients_send (NULL, client, connection, data, size);
	test_check_true (clients_wait_count (&clients_echoed, before + 1));
	test_check_unsigned_eq (__atomic_load_n (&clients_broken, __ATOMIC_ACQUIRE), 0, NULL);

	free (data);

}

#pragma endregion

#pragma region tests

static void test_client_settings (void) {

	TlsStats stats;
	Client *client = client_create ();
	test_check_ptr (client);

	test_check_unsigned_eq (client_tls_get_stats (client, &stats), 1, NULL);
	test_check_unsigned_eq (client_tls_get_stats (NULL, &stats), 1, NULL);
	test_check_unsigned_eq (client_set_tls (NULL, tls_settings_create ()), 1, NULL);
	test_check_unsigned_eq (client_set_tls (client, NULL), 1, NULL);
	test_check_null_ptr (client->tls);

	test_check_unsigned_eq (client_set_tls (client, tls_settings_create ()), 0, NULL);
	test_check_unsigned_eq (client_set_tls (client, tls_settings_create ()), 0, NULL);
	test_check_unsigned_eq (client_tls_get_stats (client, &stats), 0, NULL);

	// its connections count in the TLS that it has
	Connection *connection = clients_connection (client, CLIENTS_TEST_PORT);
	test_check_unsigned_eq (client_set_tls (client, tls_settings_create ()), 1, NULL);
	(void) client_connection_end (client, connection);

	client_delete (client);

	// a client that is used again starts without TLS
	client = client_create ();
	test_check_null_ptr (client->tls);
	client_delete (client);

}

// an UDP connection of a client with TLS has none: it connects at once, without a handshake
static void test_client_udp (void) {

	// a socket that takes the datagrams and never answers
	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	const int fd = socket (AF_INET, SOCK_DGRAM, 0);
	test_check (fd >= 0, NULL);
	test_check_int_eq (bind (fd, (const struct sockaddr *) &address, sizeof (address)), 0, NULL);

	socklen_t size = sizeof (address);
	test_check_int_eq (getsockname (fd, (struct sockaddr *) &address, &size), 0, NULL);

	Client *client = clients_client (
		clients_certificates->authority, NULL, test_milliseconds (CLIENTS_TEST_UDP_TIMEOUT)
	);

	Connection *connection = client_connection_create (
		client, TEST_DEFAULT_ADDRESS, ntohs (address.sin_port), PROTOCOL_UDP, false
	);
	test_check_ptr (connection);
	connection_set_max_sleep (connection, 1);

	test_check_unsigned_eq (client_connect (client, connection), 0, "an UDP connection did not connect");
	test_check_null_ptr (connection->socket->tls);

	const TlsStats stats = clients_stats (client);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 0, NULL);

	(void) client_connection_end (client, connection);
	client_delete (client);
	(void) close (fd);

}

// the handshake, the session that the second connection resumes, and what does not verify
static void clients_connect (const CerverHandlerType handler_type) {

	ClientsCerver served;
	clients_cerver_start (
		&served, clients_certificates->server_chain, clients_certificates->server_key, handler_type
	);

	// the address of the connection is in the certificate
	Client *client = clients_client (clients_certificates->authority, NULL, 0);
	test_check_true (clients_reads_info (client));
	test_check_true (clients_reads_info (client));

	TlsStats stats = clients_stats (client);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 2, NULL);
	test_check_unsigned_eq ((unsigned int) stats.resumed, 1, NULL);
	client_delete (client);

	client = clients_client (clients_certificates->authority, "other.test", 0);
	test_check_false (clients_reads_info (client));
	stats = clients_stats (client);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 0, NULL);
	test_check (stats.failures[TLS_FAILURE_CERTIFICATE] > 0, "a name that does not verify was not counted");
	client_delete (client);

	client = clients_client (clients_certificates->stranger_chain, NULL, 0);
	test_check_false (clients_reads_info (client));
	test_check (
		clients_stats (client).failures[TLS_FAILURE_CERTIFICATE] > 0, "an authority that did not sign was not counted"
	);
	client_delete (client);

	clients_cerver_stop (&served);

}

static void test_client_connect (void) {

	clients_connect (CERVER_HANDLER_TYPE_POLL);
	clients_connect (CERVER_HANDLER_TYPE_THREADS);

}

// packets in the two ways with the threads of a client that started, small ones and ones of many records
static void test_client_packets (void) {

	ClientsCerver served;
	clients_cerver_start (
		&served, clients_certificates->server_chain, clients_certificates->server_key, CERVER_HANDLER_TYPE_POLL
	);

	Client *client = clients_client (clients_certificates->authority, NULL, 0);
	Connection *connection = clients_connection (client, CLIENTS_TEST_PORT);

	// each record is read in many pieces, and its fd reports none of the ones that wait in the session
	connection_set_receive_buffer_size (connection, CLIENTS_TEST_BUFFER);
	connection_set_send_queue (connection, 0);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	clients_echo (client, connection, CLIENTS_TEST_SMALL);
	clients_echo (client, connection, CLIENTS_TEST_LARGE);

	// the thread of its send queue sends this one
	u8 data[CLIENTS_TEST_SMALL];
	for (size_t index = 0; index < sizeof (data); index++) data[index] = (u8) (index % CLIENTS_TEST_PATTERN);
	Packet *packet = packet_generate_request (PACKET_TYPE_APP, CLIENTS_TEST_REQUEST, data, sizeof (data));
	test_check_ptr (packet);

	const unsigned int before = __atomic_load_n (&clients_echoed, __ATOMIC_ACQUIRE);
	packet_set_network_values (packet, NULL, client, connection, NULL);
	connection_send_packet (connection, packet);
	test_check_true (clients_wait_count (&clients_echoed, before + 1));

	(void) client_connection_end (client, connection);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	clients_cerver_stop (&served);

}

// the cerver ends and another one takes its port: the connection connects again by itself, with a new handshake
// over the new fd of the same socket
static void test_client_reconnect (void) {

	ClientsCerver served;
	clients_cerver_start (
		&served, clients_certificates->server_chain, clients_certificates->server_key, CERVER_HANDLER_TYPE_POLL
	);

	Client *client = clients_client (clients_certificates->authority, NULL, 0);
	Connection *connection = clients_connection (client, CLIENTS_TEST_PORT);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	clients_echo (client, connection, CLIENTS_TEST_SMALL);

	clients_cerver_stop (&served);
	clients_cerver_start (
		&served, clients_certificates->server_chain, clients_certificates->server_key, CERVER_HANDLER_TYPE_POLL
	);

	const struct timespec interval = { 0, CLIENTS_TEST_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while ((clients_stats (client).handshakes < 2) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);

	test_check_unsigned_eq ((unsigned int) clients_stats (client).handshakes, 2, NULL);
	while (
		(connection_get_state (connection) != CONNECTION_STATE_WORKING) && (test_wait_now () < deadline)
	) (void) nanosleep (&interval, NULL);

	clients_echo (client, connection, CLIENTS_TEST_LARGE);

	(void) client_connection_end (client, connection);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	clients_cerver_stop (&served);

}

// waits these milliseconds, more in a build that is slow
static void clients_pause (const unsigned int milliseconds) {

	const unsigned int scaled = test_milliseconds (milliseconds);
	const struct timespec pause = {
		(time_t) (scaled / CLIENTS_TEST_MILLISECONDS),
		(long) (scaled % CLIENTS_TEST_MILLISECONDS) * CLIENTS_TEST_NANOSECONDS
	};
	(void) nanosleep (&pause, NULL);

}

// a socket that listens and never answers
static int clients_listen (const u16 port) {

	struct sockaddr_in address;
	const int fd = clients_socket (port, &address);
	const int enabled = 1;
	(void) setsockopt (fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof (enabled));
	test_check_int_eq (bind (fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);
	test_check_int_eq (listen (fd, SOMAXCONN), 0, NULL);

	return fd;

}

// takes the next connection and waits for the first thing that it sends: a record of its handshake, nothing in the
// clear; its client waits for the answer
static int clients_accept_hello (const int fd) {

	const int peer = accept (fd, NULL, NULL);
	test_check (peer >= 0, "accept () failed");

	u8 byte = 0;
	test_check_long_int_eq ((long) recv (peer, &byte, sizeof (byte), MSG_PEEK), (long) sizeof (byte), NULL);
	test_check_int_eq (byte, CLIENTS_TEST_RECORD_HANDSHAKE, "the client sent something before its handshake");

	return peer;

}

static void clients_check_soon (const double started, const char *message) {

	test_check ((test_wait_now () - started) < (double) (CLIENTS_TEST_SOON * test_time_scale ()), message);

}

// a peer that connects and never answers the hello: the deadline of the settings ends the handshake, and before it
// the teardown of the client does
static void test_client_silent (void) {

	const int fd = clients_listen (CLIENTS_TEST_SILENT_PORT);

	Client *client = clients_client (
		clients_certificates->authority, NULL, test_milliseconds (CLIENTS_TEST_HANDSHAKE_SHORT)
	);
	Connection *connection = clients_connection (client, CLIENTS_TEST_SILENT_PORT);
	test_check_unsigned_eq (client_connect (client, connection), 1, NULL);
	const unsigned int attempts = (unsigned int) clients_stats (client).failures[TLS_FAILURE_TIMEOUT];
	test_check (attempts > 0, "the handshake had no deadline");
	(void) client_connection_end (client, connection);
	client_delete (client);

	// the ones that it left in the queue
	for (unsigned int index = 0; index < attempts; index++) (void) close (clients_accept_hello (fd));

	client = clients_client (
		clients_certificates->authority, NULL, test_milliseconds (CLIENTS_TEST_HANDSHAKE_LONG)
	);
	connection = clients_connection (client, CLIENTS_TEST_SILENT_PORT);
	test_check_unsigned_eq (client_connect_and_start_async (client, connection), 0, NULL);

	const int peer = clients_accept_hello (fd);

	const double started = test_wait_now ();
	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	clients_check_soon (started, "the teardown of the client waited for its handshake");

	(void) close (peer);
	(void) close (fd);

}

// a connection that connects again by itself and that the application took out of its client: its thread goes on with
// the TLS of that client, the first thing that arrives to who took the port of its cerver is a hello
static void test_client_reconnect_taken_out (void) {

	ClientsCerver served;
	clients_cerver_start (
		&served, clients_certificates->server_chain, clients_certificates->server_key, CERVER_HANDLER_TYPE_POLL
	);

	Client *client = clients_client (clients_certificates->authority, NULL, 0);
	Connection *connection = clients_connection_to (client, CLIENTS_TEST_HOST, CLIENTS_TEST_PORT);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	clients_echo (client, connection, CLIENTS_TEST_SMALL);

	test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);
	clients_cerver_stop (&served);

	const int fd = clients_listen (CLIENTS_TEST_PORT);
	int peer = clients_accept_hello (fd);

	// in the middle of the handshake: the IPv6 address of the host still uses the TLS that the client had, and the
	// next attempt, the one of the second hello, the one that it has now
	test_check_unsigned_eq (client_set_tls (client, tls_settings_create ()), 0, NULL);
	(void) close (peer);
	peer = clients_accept_hello (fd);

	// it is deleted in the middle of the handshake
	const double started = test_wait_now ();
	connection_delete (connection);
	clients_check_soon (started, "the handshake went on after the connection was deleted");
	(void) close (peer);
	(void) close (fd);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// a connection that connected for a client with TLS never does it without one: neither alone nor for a client in the
// clear, and nothing arrives to its peer
static void test_client_taken_out_connect (void) {

	const int fd = clients_listen (CLIENTS_TEST_SILENT_PORT);

	Client *client = clients_client (
		clients_certificates->authority, NULL, test_milliseconds (CLIENTS_TEST_REFUSED_TIMEOUT)
	);
	Connection *connection = clients_connection (client, CLIENTS_TEST_SILENT_PORT);
	test_check_unsigned_eq (client_connect (client, connection), 1, NULL);
	(void) close (clients_accept_hello (fd));

	// it still belongs to the client with TLS
	Client *clear = client_create ();
	test_check_ptr (clear);
	test_check_unsigned_eq (client_connect (clear, connection), 1, "a client connected the connection of another");

	// it fails at once, no backoff gives it the TLS
	connection_set_max_sleep (connection, CLIENTS_TEST_MAX_SLEEP_LONG);
	const double started = test_wait_now ();

	test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);
	test_check_int_eq (connection_connect (connection), 1, "a connection without its client connected");

	test_check_int_eq (client_connection_register (clear, connection), 0, NULL);
	test_check_unsigned_eq (client_connect (clear, connection), 1, "a connection with TLS connected without it");
	clients_check_soon (started, "a connection without TLS to use waited for its backoff");

	struct pollfd arrived = { fd, POLLIN, 0 };
	test_check_int_eq (poll (&arrived, 1, 0), 0, NULL);

	(void) client_connection_end (clear, connection);
	client_delete (clear);
	client_delete (client);
	(void) close (fd);

}

// a connection that connected with TLS and that goes on in the thread of a client in the clear: it does not connect
// again until that client has TLS
static void test_client_reconnect_without_tls (void) {

	ClientsCerver served;
	clients_cerver_start (
		&served, clients_certificates->server_chain, clients_certificates->server_key, CERVER_HANDLER_TYPE_POLL
	);

	Client *client = clients_client (clients_certificates->authority, NULL, 0);
	Connection *connection = clients_connection (client, CLIENTS_TEST_PORT);
	connection_set_attempt_reconnect (connection, 1);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);
	test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);

	Client *clear = client_create ();
	test_check_ptr (clear);
	test_check_int_eq (client_connection_register (clear, connection), 0, NULL);
	test_check_int_eq (client_connection_start (clear, connection), 0, NULL);
	clients_cerver_stop (&served);

	const int fd = clients_listen (CLIENTS_TEST_PORT);
	struct pollfd arrived = { fd, POLLIN, 0 };
	test_check_int_eq (poll (&arrived, 1, CLIENTS_TEST_NO_RECONNECT), 0, "it connected again in the clear");

	test_check_unsigned_eq (client_set_tls (clear, tls_settings_create ()), 0, NULL);
	const int peer = clients_accept_hello (fd);

	(void) client_connection_end (clear, connection);
	(void) close (peer);
	(void) close (fd);

	test_check_unsigned_eq (client_teardown (clear), 0, NULL);
	client_delete (client);

}

// the list of a client finds a connection by its fd, and two that never connected have the same one: the one that
// leaves the list is the one that has no client anymore
static void test_client_unregister_same_fd (void) {

	Client *client = client_create ();
	test_check_ptr (client);

	Connection *first = connection_create_empty ();
	Connection *second = connection_create_empty ();
	test_check_ptr (first);
	test_check_ptr (second);
	test_check_int_eq (client_connection_register (client, first), 0, NULL);
	test_check_int_eq (client_connection_register (client, second), 0, NULL);

	test_check_int_eq (client_connection_unregister (client, second), 0, NULL);
	test_check_unsigned_eq ((unsigned int) dlist_size (client->connections), 1, NULL);

	Connection *left = (Connection *) dlist_start (client->connections)->data;
	Connection *removed = (left == first) ? second : first;
	test_check (left->client == client, "a connection of the client lost it");
	test_check_null_ptr (removed->client);

	connection_delete (removed);
	client_delete (client);

}

// the end of a connection that is connecting again, in the middle of its handshake: it does not wait for it, and
// the first thing that the new socket sent is its hello, although the application goes on sending
static void test_client_reconnect_end (void) {

	ClientsCerver served;
	clients_cerver_start (
		&served, clients_certificates->server_chain, clients_certificates->server_key, CERVER_HANDLER_TYPE_POLL
	);

	Client *client = clients_client (
		clients_certificates->authority, NULL, test_milliseconds (CLIENTS_TEST_HANDSHAKE_LONG)
	);
	Connection *connection = clients_connection (client, CLIENTS_TEST_PORT);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	clients_echo (client, connection, CLIENTS_TEST_SMALL);

	clients_cerver_stop (&served);
	const int fd = clients_listen (CLIENTS_TEST_PORT);

	// sends that fail, before and while it connects
	const u8 byte = 1;
	struct pollfd poll_fd = { .fd = fd, .events = POLLIN, .revents = 0 };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (!poll (&poll_fd, 1, 1) && (test_wait_now () < deadline)) {
		clients_send (NULL, client, connection, &byte, sizeof (byte));
	}

	const int peer = clients_accept_hello (fd);
	clients_send (NULL, client, connection, &byte, sizeof (byte));

	const double started = test_wait_now ();
	test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	clients_check_soon (started, "the end of the connection waited for its handshake");

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	(void) close (peer);
	(void) close (fd);

}

// a connection that the application made and registered by itself has the TLS of its client, and one that belongs to
// no client is refused: neither connects in the clear
static void test_client_registered (void) {

	ClientsCerver served;
	clients_cerver_start (
		&served, clients_certificates->server_chain, clients_certificates->server_key, CERVER_HANDLER_TYPE_POLL
	);

	Client *client = clients_client (clients_certificates->authority, NULL, 0);

	for (unsigned int turn = 0; turn < CLIENTS_TEST_REGISTERS; turn++) {
		Connection *connection = connection_create_complete ();
		test_check_ptr (connection);
		connection_set_values (connection, TEST_DEFAULT_ADDRESS, CLIENTS_TEST_PORT, PROTOCOL_TCP, false);
		connection_set_max_sleep (connection, 1);
		test_check_unsigned_eq (connection_init (connection), 0, NULL);

		test_check_unsigned_eq (client_connect (client, connection), 1, "a client with TLS connected in the clear");
		test_check_unsigned_eq ((unsigned int) clients_stats (client).handshakes, turn, NULL);

		test_check_int_eq (
			turn ? client_connection_add (client, connection) : client_connection_register (client, connection), 0, NULL
		);

		test_check_unsigned_eq (client_connect (client, connection), 0, NULL);
		test_check_unsigned_eq ((unsigned int) clients_stats (client).handshakes, turn + 1, NULL);

		(void) client_connection_end (client, connection);
	}

	// one of another client, and one that left the client that it had
	Client *other = client_create ();
	test_check_ptr (other);
	Connection *connection = clients_connection (other, CLIENTS_TEST_PORT);
	test_check_unsigned_eq (client_connect (client, connection), 1, "it connected a connection of another client");

	test_check_int_eq (client_connection_unregister (other, connection), 0, NULL);
	test_check_null_ptr (connection->client);
	client_delete (other);

	test_check_int_eq (client_connection_register (client, connection), 0, NULL);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);
	test_check_unsigned_eq ((unsigned int) clients_stats (client).handshakes, CLIENTS_TEST_REGISTERS + 1, NULL);
	(void) client_connection_end (client, connection);

	client_delete (client);

	clients_cerver_stop (&served);

}

// a connection that ends with its send queue full, whose thread is blocked in a send to a peer that does not read:
// the thread ends before the socket and its TLS are released, and the end does not wait for the timeout of the send.
// Nobody read the info of the cerver: with it, the end sends a close packet first, and waits for the write mutex
static void clients_send_queue_end (Client *client, const u16 port, const int fd) {

	Connection *connection = clients_connection (client, port);
	connection_set_send_queue (connection, 0);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);
	test_check_unsigned_eq (connection_start (connection), 0, NULL);

	const int peer = (fd >= 0) ? accept (fd, NULL, NULL) : -1;
	const unsigned int held = __atomic_load_n (&clients_held, __ATOMIC_ACQUIRE);

	u8 *data = (u8 *) calloc (1, CLIENTS_TEST_QUEUED_SIZE);
	test_check_ptr (data);

	for (unsigned int index = 0; index < CLIENTS_TEST_QUEUED; index++) {
		Packet *packet = packet_generate_request (
			PACKET_TYPE_APP, CLIENTS_TEST_REQUEST, data, CLIENTS_TEST_QUEUED_SIZE
		);
		test_check_ptr (packet);
		connection_send_packet (connection, packet);
	}

	free (data);

	// a cerver whose thread is in the handler of the first packet, or a peer that reads nothing
	if (fd < 0) test_check_true (clients_wait_count (&clients_held, held + 1));

	// the first bytes left: the thread is sending
	else {
		const int timeout = (int) (TEST_WAIT_SECONDS * CLIENTS_TEST_MILLISECONDS * test_time_scale ());
		struct pollfd arrived = { peer, POLLIN, 0 };
		test_check_int_eq (poll (&arrived, 1, timeout), 1, NULL);
	}

	clients_pause (CLIENTS_TEST_SETTLE);

	const double started = test_wait_now ();
	test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	clients_check_soon (started, "the end of the connection waited for its send queue");

	if (peer >= 0) (void) close (peer);

}

static void test_client_send_queue_end (void) {

	const int fd = clients_listen (CLIENTS_TEST_SILENT_PORT);

	Client *client = client_create ();
	test_check_ptr (client);
	for (unsigned int round = 0; round < CLIENTS_TEST_QUEUED_ROUNDS; round++) {
		clients_send_queue_end (client, CLIENTS_TEST_SILENT_PORT, fd);
	}

	client_delete (client);
	(void) close (fd);

	for (unsigned int round = 0; round < CLIENTS_TEST_QUEUED_ROUNDS; round++) {
		ClientsCerver served;
		clients_cerver_start (
			&served, clients_certificates->server_chain, clients_certificates->server_key, CERVER_HANDLER_TYPE_POLL
		);

		__atomic_store_n (&clients_hold, true, __ATOMIC_RELEASE);

		client = clients_client (clients_certificates->authority, NULL, 0);
		clients_send_queue_end (client, CLIENTS_TEST_PORT, -1);
		client_delete (client);

		__atomic_store_n (&clients_hold, false, __ATOMIC_RELEASE);

		clients_cerver_stop (&served);
	}

}

// a file that a client sends: it is read, encrypted and sent, sendfile () would send it in the clear
static void test_client_file (void) {

	char uploads[CLIENTS_TEST_PATH_SIZE];
	(void) snprintf (uploads, sizeof (uploads), "%s/client-uploads", clients_certificates->directory);
	(void) mkdir (uploads, CLIENTS_TEST_FOLDER_MODE);

	char path[CLIENTS_TEST_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "%s/%s", clients_certificates->directory, CLIENTS_TEST_FILE_NAME);
	FILE *file = fopen (path, "wb");
	test_check_ptr (file);
	for (size_t index = 0; index < CLIENTS_TEST_FILE_SIZE; index++) (void) fputc ((int) (index % CLIENTS_TEST_PATTERN), file);
	(void) fclose (file);

	ClientsCerver served;
	clients_cerver_start_with (
		&served, clients_certificates->server_chain, clients_certificates->server_key, CERVER_HANDLER_TYPE_POLL, uploads
	);

	Client *client = clients_client (clients_certificates->authority, NULL, 0);
	Connection *connection = clients_connection (client, CLIENTS_TEST_PORT);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	test_check_unsigned_eq (client_file_send (client, connection, path), 0, NULL);
	test_check_true (clients_wait_count (&clients_files, 1));

	(void) client_connection_end (client, connection);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	clients_cerver_stop (&served);

	(void) unlink (path);
	(void) rmdir (uploads);

}

// the name of a cerver is only looked for in the alternative names of its certificate, never in its common name
static void test_client_common_name (void) {

	ClientsCerver served;
	clients_cerver_start (
		&served, clients_certificates->unnamed_chain, clients_certificates->unnamed_key, CERVER_HANDLER_TYPE_THREADS
	);

	Client *client = clients_client (clients_certificates->authority, "unnamed.test", 0);
	test_check_false (clients_reads_info (client));
	test_check (clients_stats (client).failures[TLS_FAILURE_CERTIFICATE] > 0, "a common name was taken");
	client_delete (client);

	clients_cerver_stop (&served);

	clients_cerver_start (
		&served, clients_certificates->other_chain, clients_certificates->other_key, CERVER_HANDLER_TYPE_THREADS
	);

	client = clients_client (clients_certificates->authority, "other.test", 0);
	test_check_true (clients_reads_info (client));
	client_delete (client);

	clients_cerver_stop (&served);

}

#pragma endregion

void tls_tests_client (const TestCertificates *certificates) {

	(void) printf ("Testing the TLS of a client...\n");

	clients_certificates = certificates;

	test_run (test_client_settings);
	test_run (test_client_udp);
	test_run (test_client_connect);
	test_run (test_client_packets);
	test_run (test_client_reconnect);
	test_run (test_client_reconnect_taken_out);
	test_run (test_client_taken_out_connect);
	test_run (test_client_reconnect_without_tls);
	test_run (test_client_unregister_same_fd);
	test_run (test_client_reconnect_end);
	test_run (test_client_silent);
	test_run (test_client_registered);
	test_run (test_client_file);
	test_run (test_client_send_queue_end);
	test_run (test_client_common_name);

	(void) printf ("Done!\n");

}
