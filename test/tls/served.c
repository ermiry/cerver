#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <poll.h>
#include <pthread.h>

#include <sys/stat.h>
#include <sys/syscall.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <cerver/types/types.h>

#include <cerver/auth/auth.h>
#include <cerver/auth/sessions.h>

#include <cerver/client/client.h>

#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>

#include <cerver/files/cerver.h>
#include <cerver/files/send.h>

#include <cerver/handler/events.h>
#include <cerver/handler/handler.h>

#include <cerver/network/network.h>
#include <cerver/network/socket.h>

#include <cerver/packets/header.h>
#include <cerver/packets/packets.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/tls/internal.h"

#include "../address.h"
#include "../test.h"
#include "tls.h"

// a cerver with TLS that cerver_start () started, with its accept, its threads of handshakes, its thpool of
// registrations and its polls, and clients of OpenSSL that connect to its port: what a connection does from its
// handshake until its packets reach the handler of the application

#define SERVED_TEST_NAME				"tls-served"
#define SERVED_TEST_PORT				7444
#define SERVED_TEST_SERVER_NAME			"localhost"

#define SERVED_TEST_PATH_SIZE			(TEST_CERTIFICATE_PATH_SIZE * 2)

// the path of a file in a folder of the tests
#define SERVED_TEST_FILE_PATH_SIZE		(SERVED_TEST_PATH_SIZE * 2)

// the files that the cerver serves
#define SERVED_TEST_LIVE_CHAIN			"served.pem"
#define SERVED_TEST_LIVE_KEY			"served.key"

// the milliseconds that a client waits for its socket in each round: 2^5
#define SERVED_TEST_PAUSE				32

// the microseconds of a millisecond
#define SERVED_TEST_MICROSECONDS		1000

// the room for the record of a small packet: 2^10
#define SERVED_TEST_RECORD_SIZE			1024

// the milliseconds that the threads of the cerver get to do what a test expects them not to do: 2^7
#define SERVED_TEST_SETTLE				128

// the packets that follow an auth packet in its write, more than the bad ones that a connection on hold can send
#define SERVED_TEST_BUFFERED			(CERVER_DEFAULT_ON_HOLD_MAX_BAD_PACKETS + 2)

// the bytes of the data of a packet that does not fit in a buffer of a poll: 2^13
#define SERVED_TEST_LARGE_SIZE			8192

// the nanoseconds between two looks at a count: 2^22
#define SERVED_TEST_POLL_NANOSECONDS	4194304

// the bytes of the data of a packet of the tests: 2^6
#define SERVED_TEST_DATA_SIZE			64

// the request type of the packets of the application of the tests
#define SERVED_TEST_REQUEST				1

// the tries that a connection on hold has to authenticate
#define SERVED_TEST_AUTH_TRIES			2

// the clients that fill the thpool of the registrations: its threads, its queue and the ones that it rejects
#define SERVED_TEST_REJECTED			4
#define SERVED_TEST_FULL				(TLS_REGISTER_THREADS + TLS_REGISTER_QUEUE + SERVED_TEST_REJECTED)

// the clients that never end their handshake, more than the threads of the thpool of the registrations
#define SERVED_TEST_STALLED				(TLS_REGISTER_THREADS * 4)

// the handshake timeout of the cerver whose clients stall, in milliseconds: 2^9
#define SERVED_TEST_STALL_TIMEOUT		512

// the bytes of a file that a client uploads, more than any buffer of the cerver, and the pattern of its contents
#define SERVED_TEST_FILE_SIZE			((1 << 17) + 1)
#define SERVED_TEST_FILE_PATTERN		251
#define SERVED_TEST_FILE_NAME			"upload.bin"
#define SERVED_TEST_FOLDER_MODE			0700

// a client that sends a byte of its file each time: the pause between them, and the most that the test waits, more
// than the 4 timeouts of a connection that a file can take
#define SERVED_TEST_DRIP_MILLISECONDS	256
#define SERVED_TEST_DRIP_SECONDS		28

// the key updates that a client sends in a row, more than the reads of a call that give no plaintext
#define SERVED_TEST_UPDATES				(TLS_BLOCKING_EMPTY_TURNS + (TLS_BLOCKING_EMPTY_TURNS / 2))

// the early data that the cerver takes: 2^14
#define SERVED_TEST_EARLY_SIZE			16384

// the threads that reload the certificates while the cerver serves, and how many times each one does it
#define SERVED_TEST_RELOADERS			2
#define SERVED_TEST_RELOADS				32

// the bytes of the keys of a file of keys of tickets
#define SERVED_TEST_TICKET_KEY_SIZE		80

// the debounce of the watch of the tests, in milliseconds: 2^6
#define SERVED_TEST_DEBOUNCE			64

// the rotation of the keys of the tickets is only waited for in a build that makes it this short, in seconds
#define SERVED_TEST_ROTATION_MOST		4
// the keys that a cerver keeps: a ticket is taken until its key left
#define SERVED_TEST_ROTATION_KEPT		2

static const TestCertificates *served_certificates = NULL;

// while it is set no folder can be watched
static bool served_watch_fails = false;

// the watches that failed because a test asked for it
static unsigned int served_watch_failed = 0;

// the library calls it by its name of C
#ifdef __cplusplus
extern "C"
#endif
int inotify_add_watch (int fd, const char *path, uint32_t mask);

// the one of the library is this one, so a test decides when it fails
int inotify_add_watch (int fd, const char *path, uint32_t mask) {

	if (__atomic_load_n (&served_watch_fails, __ATOMIC_ACQUIRE)) {
		(void) __atomic_fetch_add (&served_watch_failed, 1, __ATOMIC_ACQ_REL);

		errno = ENOSPC;

		return -1;
	}

	return (int) syscall (SYS_inotify_add_watch, fd, path, mask);

}

// a cerver that serves, with what its application saw
typedef struct ServedCerver {

	Cerver *cerver;
	pthread_t thread;
	char chain[SERVED_TEST_PATH_SIZE];
	char key[SERVED_TEST_PATH_SIZE];

	// the events of clients that connected, and the packets that its handler got
	unsigned int connected;
	unsigned int packets;
	// the bytes of the data of those packets
	size_t bytes;

	// while it is set, the event of a client that connected does not return
	bool hold;
	// the events that run at this moment, and the most that ran at once
	unsigned int running;
	unsigned int running_max;

	// the packets that the thread of the on hold poll handled as the ones of a client, and the connections on hold
	// that the cerver dropped
	unsigned int held;
	unsigned int dropped;

	// the connections that joined the client of their token, and the files that arrived whole
	unsigned int joined;
	unsigned int files;
	// the connections of clients that ended
	unsigned int ended;

	// while it is set, the handler ends the connection of each packet
	bool ends;

	// while it is set, the event of a client that connected takes its connection out of the cerver
	bool takes;
	Connection *taken;

} ServedCerver;

// only one cerver serves at a time: the handlers of the application reach it from here
static ServedCerver *served_current = NULL;

// a client of OpenSSL with its connection to the cerver
typedef struct ServedClient {

	int fd;
	RawTls *raw;

} ServedClient;

#pragma region cerver

static void served_wait (void) {

	const struct timespec interval = { 0, SERVED_TEST_POLL_NANOSECONDS };
	(void) nanosleep (&interval, NULL);

}

// waits until the count reaches the value; returns whether it did
static bool served_wait_count (const unsigned int *count, const unsigned int value) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	while ((__atomic_load_n (count, __ATOMIC_ACQUIRE) < value) && (test_wait_now () < deadline)) {
		served_wait ();
	}

	return __atomic_load_n (count, __ATOMIC_ACQUIRE) >= value;

}

static void served_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	ServedCerver *served = served_current;

	if (pthread_equal (pthread_self (), served->cerver->on_hold_poll_thread_id)) {
		(void) __atomic_fetch_add (&served->held, 1, __ATOMIC_ACQ_REL);
	}

	(void) __atomic_fetch_add (&served->bytes, packet->data_size, __ATOMIC_ACQ_REL);
	(void) __atomic_fetch_add (&served->packets, 1, __ATOMIC_ACQ_REL);

	if (__atomic_load_n (&served->ends, __ATOMIC_ACQUIRE)) connection_end (packet->connection);

}

static void *served_on_hold_dropped (void *event_data_ptr) {

	(void) __atomic_fetch_add (&served_current->dropped, 1, __ATOMIC_ACQ_REL);

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	return NULL;

}

static void served_connected_count (ServedCerver *served) {

	const unsigned int running = __atomic_add_fetch (&served->running, 1, __ATOMIC_ACQ_REL);

	unsigned int most = __atomic_load_n (&served->running_max, __ATOMIC_ACQUIRE);
	while (
		(running > most)
		&& !__atomic_compare_exchange_n (
			&served->running_max, &most, running, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		)
	);

}

// with TLS it runs in a thread of the thpool of the registrations
static void *served_connected (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	ServedCerver *served = served_current;

	served_connected_count (served);

	while (__atomic_load_n (&served->hold, __ATOMIC_ACQUIRE)) served_wait ();

	if (served->takes) {
		Connection *connection = (Connection *) event_data->connection;
		test_check_unsigned_eq (
			client_connection_remove ((Client *) event_data->client, connection), 0, NULL
		);

		served->taken = connection;
	}

	(void) __atomic_fetch_sub (&served->running, 1, __ATOMIC_ACQ_REL);
	(void) __atomic_fetch_add (&served->connected, 1, __ATOMIC_ACQ_REL);

	cerver_event_data_delete (event_data);

	return NULL;

}

// any connection that sends auth data authenticates
static u8 served_authenticate (void *auth_method_ptr) {

	(void) auth_method_ptr;

	return 0;

}

static void *served_thread (void *served_ptr) {

	(void) cerver_start (((ServedCerver *) served_ptr)->cerver);

	return NULL;

}

static int served_socket_port (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd >= 0, "socket () failed");

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	(void) inet_pton (AF_INET, TEST_DEFAULT_ADDRESS, &address.sin_addr);

	if (connect (fd, (struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
		(void) close (fd);

		return -1;
	}

	return fd;

}

static int served_socket (void) {

	return served_socket_port (SERVED_TEST_PORT);

}

// the cerver listens once a connection to its port completes
static void served_wait_listening (void) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	int fd = served_socket ();
	while ((fd < 0) && (test_wait_now () < deadline)) {
		served_wait ();

		fd = served_socket ();
	}

	test_check (fd >= 0, "the cerver never listened");

	// a connection that leaves before its handshake
	(void) close (fd);

}

static void *served_ended (void *event_data_ptr) {

	(void) __atomic_fetch_add (&served_current->ended, 1, __ATOMIC_ACQ_REL);

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	return NULL;

}

static void *served_joined (void *event_data_ptr) {

	(void) __atomic_fetch_add (&served_current->joined, 1, __ATOMIC_ACQ_REL);

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	return NULL;

}

// a cerver that has not started, still without its TLS, and the files of its certificate
static void served_make (
	ServedCerver *served, const CerverType type, const CerverHandlerType handler_type, const bool auth
) {

	(void) memset (served, 0, sizeof (ServedCerver));

	(void) snprintf (
		served->chain, sizeof (served->chain), "%s/%s", served_certificates->directory, SERVED_TEST_LIVE_CHAIN
	);

	(void) snprintf (
		served->key, sizeof (served->key), "%s/%s", served_certificates->directory, SERVED_TEST_LIVE_KEY
	);

	test_certificates_replace (served_certificates->server_chain, served->chain);
	test_certificates_replace (served_certificates->server_key, served->key);

	served->cerver = cerver_create (
		type, SERVED_TEST_NAME,
		SERVED_TEST_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (served->cerver);

	test_check_unsigned_eq (cerver_set_bind_address (served->cerver, TEST_DEFAULT_ADDRESS), 0, NULL);
	cerver_set_reusable_address_flags (served->cerver, true);
	cerver_set_handler_type (served->cerver, handler_type);

	Handler *handler = handler_create (served_handler);
	test_check_ptr (handler);
	handler_set_direct_handle (handler, true);
	cerver_set_app_handlers (served->cerver, handler, NULL);

	if (auth) {
		test_check_unsigned_eq (
			cerver_set_auth (served->cerver, SERVED_TEST_AUTH_TRIES, served_authenticate), 0, NULL
		);
	}

	test_check_unsigned_eq (
		cerver_event_register (
			served->cerver, CERVER_EVENT_CLIENT_CONNECTED, served_connected, NULL, NULL, false, false
		),
		0, NULL
	);

	test_check_unsigned_eq (
		cerver_event_register (
			served->cerver, CERVER_EVENT_ON_HOLD_DROPPED, served_on_hold_dropped, NULL, NULL, false, false
		),
		0, NULL
	);

	test_check_unsigned_eq (
		cerver_event_register (
			served->cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, served_joined, NULL, NULL, false, false
		),
		0, NULL
	);

	test_check_unsigned_eq (
		cerver_event_register (
			served->cerver, CERVER_EVENT_CLIENT_CLOSE_CONNECTION, served_ended, NULL, NULL, false, false
		),
		0, NULL
	);

}

// the TLS of the cerver, with the certificate of its files; returns its settings, that the cerver owns
static TlsSettings *served_secure (ServedCerver *served) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, served->chain, served->key), 0, NULL);
	test_check_unsigned_eq (cerver_set_tls (served->cerver, settings), 0, NULL);

	return settings;

}

// a cerver with TLS that has not started; returns its settings, that the cerver owns
static TlsSettings *served_create (ServedCerver *served, const CerverHandlerType handler_type, const bool auth) {

	served_make (served, CERVER_TYPE_CUSTOM, handler_type, auth);

	return served_secure (served);

}

// cerver_start () in its own thread, until the cerver listens
static void served_start (ServedCerver *served) {

	served_current = served;

	test_check_int_eq (pthread_create (&served->thread, NULL, served_thread, served), 0, NULL);

	served_wait_listening ();

}

// the cerver stops, its thread ends and it is released with the connections that it still had
static void served_end (ServedCerver *served) {

	(void) cerver_shutdown (served->cerver);

	test_check_int_eq (pthread_join (served->thread, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (served->cerver), 0, NULL);

	served_current = NULL;

	(void) unlink (served->chain);
	(void) unlink (served->key);

}

static TlsStats served_stats (const ServedCerver *served) {

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (served->cerver, &stats), 0, NULL);

	return stats;

}

// waits until the cerver counted these handshakes that failed with the reason
static void served_wait_failures (const ServedCerver *served, const TlsFailure failure, const u64 count) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	TlsStats stats = served_stats (served);
	while ((stats.failures[failure] < count) && (test_wait_now () < deadline)) {
		served_wait ();

		stats = served_stats (served);
	}

	test_check ((stats.failures[failure] >= count), "the cerver did not count the handshakes that failed");

}

// waits until the cerver counted these handshakes that ended: a client ends its own before the cerver reads its
// last flight
static void served_wait_handshakes (const ServedCerver *served, const u64 count) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	TlsStats stats = served_stats (served);
	while ((stats.handshakes < count) && (test_wait_now () < deadline)) {
		served_wait ();

		stats = served_stats (served);
	}

	test_check_unsigned_eq ((unsigned int) stats.handshakes, (unsigned int) count, NULL);

}

#pragma endregion

#pragma region client

// a connection to the cerver and a client of OpenSSL for it, before its handshake
static void served_client_connect_port (ServedClient *client, struct ssl_session_st *session, const u16 port) {

	client->fd = served_socket_port (port);
	test_check (client->fd >= 0, "the client did not connect");

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));
	options.server_name = SERVED_TEST_SERVER_NAME;
	options.authority = served_certificates->authority;
	options.session = session;

	client->raw = raw_tls_create (&options);
	test_check_ptr (client->raw);

}

static void served_client_connect_session (ServedClient *client, struct ssl_session_st *session) {

	served_client_connect_port (client, session, SERVED_TEST_PORT);

}

static void served_client_connect (ServedClient *client) {

	served_client_connect_session (client, NULL);

}

static void served_client_end (ServedClient *client) {

	raw_tls_delete (client->raw);
	client->raw = NULL;

	if (client->fd >= 0) (void) close (client->fd);
	client->fd = -1;

}

// what the client wrote goes to its socket, in a single write
static void served_client_flush (ServedClient *client) {

	char bytes[TLS_INPUT_READ_SIZE];

	size_t size = raw_tls_take (client->raw, bytes, sizeof (bytes));
	while (size) {
		test_check_long_int_eq ((long) send (client->fd, bytes, size, MSG_NOSIGNAL), (long) size, NULL);

		size = raw_tls_take (client->raw, bytes, sizeof (bytes));
	}

}

// what its socket has is given to the client, after a wait for it
// returns false once the cerver closed the connection
static bool served_client_fill (ServedClient *client) {

	bool open = true;

	struct pollfd poll_fd = { .fd = client->fd, .events = POLLIN, .revents = 0 };
	(void) poll (&poll_fd, 1, SERVED_TEST_PAUSE);

	char bytes[TLS_INPUT_READ_SIZE];
	const ssize_t received = recv (client->fd, bytes, sizeof (bytes), MSG_DONTWAIT);
	if (received > 0) test_check_true (raw_tls_give (client->raw, bytes, (size_t) received));

	else if (!received || ((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR))) open = false;

	return open;

}

// the handshake of the client; with data, it leaves in the same write as the last flight of the handshake, so the
// cerver reads it with it and its socket is never ready for it again
static void served_client_handshake (ServedClient *client, const void *data, const size_t size) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	RawTlsStep step = RAW_TLS_STEP_READ;
	while ((step != RAW_TLS_STEP_DONE) && (test_wait_now () < deadline)) {
		step = raw_tls_handshake (client->raw);
		test_check (step != RAW_TLS_STEP_FAILED, "the handshake of the client failed");

		if ((step == RAW_TLS_STEP_DONE) && data) {
			test_check_int_eq (raw_tls_write (client->raw, data, size), RAW_TLS_STEP_DONE, NULL);
		}

		served_client_flush (client);

		if (step != RAW_TLS_STEP_DONE) (void) served_client_fill (client);
	}

	test_check_int_eq (step, RAW_TLS_STEP_DONE, NULL);

}

static void served_client_write (ServedClient *client, const void *data, const size_t size) {

	test_check_int_eq (raw_tls_write (client->raw, data, size), RAW_TLS_STEP_DONE, NULL);

	served_client_flush (client);

}

// the plaintext that the cerver sent, until these bytes of it; returns the ones that were read
static size_t served_client_read (ServedClient *client, char *buffer, const size_t size) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	size_t total = 0;
	bool open = true;
	while ((total < size) && open && (test_wait_now () < deadline)) {
		size_t read = 0;
		const RawTlsStep step = raw_tls_read (client->raw, buffer + total, size - total, &read);
		total += read;

		// what the client answers alone (a key update) leaves too
		served_client_flush (client);

		if (step == RAW_TLS_STEP_READ) open = served_client_fill (client);

		else if (step != RAW_TLS_STEP_DONE) open = false;
	}

	return total;

}

// the cerver closed the connection: the client reads its end
static bool served_client_closed (ServedClient *client) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	bool open = true;
	while (open && (test_wait_now () < deadline)) {
		open = served_client_fill (client);
	}

	return !open;

}

// without waiting: whether the cerver closed the connection, after whatever it sent before; counted once, as the
// client forgets its socket
static bool served_client_ended (ServedClient *client) {

	bool ended = false;

	char bytes[TLS_INPUT_READ_SIZE];
	ssize_t received = 1;
	while ((client->fd >= 0) && (received > 0)) {
		received = recv (client->fd, bytes, sizeof (bytes), MSG_DONTWAIT);
	}

	if ((client->fd >= 0) && (!received || (errno == ECONNRESET))) {
		(void) close (client->fd);
		client->fd = -1;

		ended = true;
	}

	return ended;

}

// a packet of the tests in the wire format, with its data; returns its size
static size_t served_packet (
	char *bytes, const PacketType packet_type, const u32 request_type, const size_t data_size
) {

	PacketHeader header;
	(void) memset (&header, 0, sizeof (PacketHeader));
	header.packet_type = packet_type;
	header.packet_size = PACKET_HEADER_SIZE + data_size;
	header.request_type = request_type;
	header.version = packet_version_local ();

	packet_header_encode (&header, (u8 *) bytes);

	(void) memset (bytes + PACKET_HEADER_SIZE, 'x', data_size);

	return PACKET_HEADER_SIZE + data_size;

}

// the first thing that the cerver sends to a client that it registered: its info
static void served_client_check_info (ServedClient *client) {

	char bytes[PACKET_HEADER_SIZE];
	test_check_unsigned_eq (
		(unsigned int) served_client_read (client, bytes, sizeof (bytes)), PACKET_HEADER_SIZE, NULL
	);

	PacketHeader header;
	test_check_int_eq (packet_header_decode ((const u8 *) bytes, &header), PACKET_HEADER_RESULT_NONE, NULL);
	test_check_int_eq (header.packet_type, PACKET_TYPE_CERVER, NULL);

}

#pragma endregion

#pragma region register

// the whole way of a connection: the accept leaves it to a thread of handshakes, its handshake ends, a thread of
// the thpool registers it, its client gets the info of the cerver and its event runs, and then its packets reach
// the handler
static void served_registers (const CerverHandlerType handler_type) {

	ServedCerver served;
	(void) served_create (&served, handler_type, false);
	served_start (&served);

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);

	test_check_true (served_wait_count (&served.connected, 1));
	served_client_check_info (&client);

	test_check_unsigned_eq ((unsigned int) served_stats (&served).handshakes, 1, NULL);

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	served_client_write (&client, packet, size);
	test_check_true (served_wait_count (&served.packets, 1));

	served_client_write (&client, packet, size);
	test_check_true (served_wait_count (&served.packets, 2));

	test_check_unsigned_eq (
		(unsigned int) __atomic_load_n (&served.bytes, __ATOMIC_ACQUIRE), SERVED_TEST_DATA_SIZE * 2, NULL
	);

	served_client_end (&client);
	served_end (&served);

}

static void test_served_registers (void) {

	served_registers (CERVER_HANDLER_TYPE_POLL);
	served_registers (CERVER_HANDLER_TYPE_THREADS);

}

// the packet that came in the same write as the end of the handshake is already in the session when the
// connection is registered: its socket is never ready for it, and the thread that reads it is told
static void served_first_packet (const CerverHandlerType handler_type) {

	ServedCerver served;
	(void) served_create (&served, handler_type, false);
	served_start (&served);

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, packet, size);

	// the client sends nothing more
	test_check_true (served_wait_count (&served.connected, 1));
	test_check_true (served_wait_count (&served.packets, 1));

	served_client_check_info (&client);

	served_client_end (&client);
	served_end (&served);

}

static void test_served_first_packet (void) {

	served_first_packet (CERVER_HANDLER_TYPE_POLL);
	served_first_packet (CERVER_HANDLER_TYPE_THREADS);

}

// waits until the cerver has no connections of clients
static void served_wait_empty (const ServedCerver *served) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (
		__atomic_load_n (&served->cerver->stats->current_active_client_connections, __ATOMIC_ACQUIRE)
		&& (test_wait_now () < deadline)
	) {
		served_wait ();
	}

	test_check_unsigned_eq (
		(unsigned int) __atomic_load_n (&served->cerver->stats->current_active_client_connections, __ATOMIC_ACQUIRE),
		0, NULL
	);

}

// the handler ends the connection of a packet that no fd announced: the thread that read it from the session
// takes the connection out of the cerver, and the packet behind it is not handled
static void served_handler_ends (const CerverHandlerType handler_type) {

	ServedCerver served;
	(void) served_create (&served, handler_type, false);

	// a read gives one packet
	cerver_set_receive_buffer_size (served.cerver, PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE);
	__atomic_store_n (&served.ends, true, __ATOMIC_RELEASE);

	served_start (&served);

	char packets[(PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE) * 2];
	size_t size = served_packet (packets, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);
	size += served_packet (packets + size, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, packets, size);

	test_check_true (served_wait_count (&served.packets, 1));
	test_check_true (served_client_closed (&client));

	test_check_true (served_wait_count (&served.ended, 1));
	if (handler_type == CERVER_HANDLER_TYPE_POLL) served_wait_empty (&served);
	test_check_unsigned_eq (__atomic_load_n (&served.packets, __ATOMIC_ACQUIRE), 1, NULL);

	served_client_end (&client);
	served_end (&served);

}

static void test_served_handler_ends (void) {

	served_handler_ends (CERVER_HANDLER_TYPE_POLL);
	served_handler_ends (CERVER_HANDLER_TYPE_THREADS);

}

// a connection on hold whose auth packet and whose first packet came with the end of its handshake: the on hold
// poll reads the first one from the session without its fd, and once the connection authenticated the thread
// that reads it from then on finds the second one, that no fd announces
static void served_first_packet_on_hold (const CerverHandlerType handler_type) {

	ServedCerver served;
	(void) served_create (&served, handler_type, true);

	// a read of the on hold poll gives the auth packet and nothing more
	cerver_set_on_hold_receive_buffer_size (served.cerver, PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE);

	served_start (&served);

	char packets[(PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE) * 2];
	size_t size = served_packet (
		packets, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, SERVED_TEST_DATA_SIZE
	);

	size += served_packet (packets + size, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, packets, size);

	// the client sends nothing more
	test_check_true (served_wait_count (&served.connected, 1));
	test_check_true (served_wait_count (&served.packets, 1));

	served_client_end (&client);
	served_end (&served);

}

static void test_served_first_packet_on_hold (void) {

	served_first_packet_on_hold (CERVER_HANDLER_TYPE_POLL);
	served_first_packet_on_hold (CERVER_HANDLER_TYPE_THREADS);

}

// a connection on hold that sends, in a single write and with the buffer of the on hold poll as it comes, its auth
// packet, more packets than the bad ones that a connection on hold can send, and one that does not fit in the
// buffer: the ones behind the auth packet are the ones of its client, the on hold thread ends the buffer before the
// connection changes of thread, and its new thread goes on from the middle of the last packet
static void served_on_hold_buffer (const CerverHandlerType handler_type) {

	ServedCerver served;
	(void) served_create (&served, handler_type, true);
	served_start (&served);

	const size_t each = PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE;
	const size_t size = (each * (SERVED_TEST_BUFFERED + 1)) + PACKET_HEADER_SIZE + SERVED_TEST_LARGE_SIZE;

	char *packets = (char *) malloc (size);
	test_check_ptr (packets);

	size_t written = served_packet (packets, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, SERVED_TEST_DATA_SIZE);
	for (unsigned int index = 0; index < SERVED_TEST_BUFFERED; index++) {
		written += served_packet (packets + written, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);
	}

	written += served_packet (packets + written, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_LARGE_SIZE);
	test_check_unsigned_eq ((unsigned int) written, (unsigned int) size, NULL);

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);

	served_client_write (&client, packets, size);

	test_check_true (served_wait_count (&served.connected, 1));
	test_check_true (served_wait_count (&served.packets, SERVED_TEST_BUFFERED + 1));

	test_check_unsigned_eq (
		(unsigned int) __atomic_load_n (&served.bytes, __ATOMIC_ACQUIRE),
		(SERVED_TEST_DATA_SIZE * SERVED_TEST_BUFFERED) + SERVED_TEST_LARGE_SIZE, NULL
	);

	// the connection is still served by its new thread
	served_client_write (&client, packets + each, each);
	test_check_true (served_wait_count (&served.packets, SERVED_TEST_BUFFERED + 2));

	// the on hold thread handled no packet of the client, and took none of them as a bad one of a connection on hold
	test_check_unsigned_eq (__atomic_load_n (&served.held, __ATOMIC_ACQUIRE), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.dropped, __ATOMIC_ACQUIRE), 0, NULL);

	free (packets);

	served_client_end (&client);
	served_end (&served);

}

static void test_served_on_hold_buffer (void) {

	served_on_hold_buffer (CERVER_HANDLER_TYPE_POLL);
	served_on_hold_buffer (CERVER_HANDLER_TYPE_THREADS);

}

// the event of a connection that authenticated takes it out of the cerver, with more packets behind its auth packet
// in the same record than the bad ones that a connection on hold can send: they are of the application, that reads
// them, and the on hold thread does not read the connection anymore
static void served_on_hold_taken (const CerverHandlerType handler_type) {

	ServedCerver served;
	(void) served_create (&served, handler_type, true);
	served.takes = true;

	served_start (&served);

	const size_t each = PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE;
	const size_t behind = each * SERVED_TEST_BUFFERED;

	char packets[(PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE) * (SERVED_TEST_BUFFERED + 1)];
	size_t size = served_packet (packets, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, SERVED_TEST_DATA_SIZE);
	for (unsigned int index = 0; index < SERVED_TEST_BUFFERED; index++) {
		size += served_packet (packets + size, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);
	}

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);
	served_client_write (&client, packets, size);

	test_check_true (served_wait_count (&served.connected, 1));

	// the on hold thread has had its time to go on with the connection
	(void) usleep (test_milliseconds (SERVED_TEST_SETTLE) * SERVED_TEST_MICROSECONDS);

	test_check_unsigned_eq (__atomic_load_n (&served.dropped, __ATOMIC_ACQUIRE), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.packets, __ATOMIC_ACQUIRE), 0, NULL);

	char received[sizeof (packets)];
	size_t total = 0;
	ssize_t result = 1;
	while ((total < behind) && (result > 0)) {
		result = socket_receive (served.taken->socket, received + total, behind - total, MSG_DONTWAIT);
		if (result > 0) total += (size_t) result;
	}

	test_check_unsigned_eq ((unsigned int) total, (unsigned int) behind, NULL);
	test_check_int_eq (memcmp (received, packets + each, behind), 0, NULL);

	connection_delete (served.taken);

	test_check_true (served_client_closed (&client));

	served_client_end (&client);
	served_end (&served);

}

static void test_served_on_hold_taken (void) {

	served_on_hold_taken (CERVER_HANDLER_TYPE_POLL);
	served_on_hold_taken (CERVER_HANDLER_TYPE_THREADS);

}

// a connection that authenticates when the main poll has its max of connections, with packets behind its auth
// packet in the same write: it is closed without its event, and the on hold thread does not handle what follows
// of a connection that it already deleted
static void test_served_on_hold_full (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, true);
	test_check_unsigned_eq (cerver_set_poll_fds (served.cerver, CERVER_DEFAULT_POLL_FDS, 1), 0, NULL);

	served_start (&served);

	const size_t each = PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE;
	const size_t size = each * (SERVED_TEST_BUFFERED + 1);

	char *packets = (char *) malloc (size);
	test_check_ptr (packets);

	size_t written = served_packet (packets, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, SERVED_TEST_DATA_SIZE);
	for (unsigned int index = 0; index < SERVED_TEST_BUFFERED; index++) {
		written += served_packet (packets + written, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);
	}

	ServedClient first;
	served_client_connect (&first);
	served_client_handshake (&first, NULL, 0);
	served_client_write (&first, packets, size);

	test_check_true (served_wait_count (&served.connected, 1));
	test_check_true (served_wait_count (&served.packets, SERVED_TEST_BUFFERED));

	ServedClient second;
	served_client_connect (&second);
	served_client_handshake (&second, NULL, 0);
	served_client_write (&second, packets, size);

	test_check_true (served_client_closed (&second));

	// the on hold thread has had its time to go on with the packets of the connection that it deleted
	(void) usleep (test_milliseconds (SERVED_TEST_SETTLE) * SERVED_TEST_MICROSECONDS);

	test_check_unsigned_eq (__atomic_load_n (&served.connected, __ATOMIC_ACQUIRE), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.packets, __ATOMIC_ACQUIRE), SERVED_TEST_BUFFERED, NULL);
	test_check_unsigned_eq ((unsigned int) served.cerver->stats->total_rejected_connections, 1, NULL);

	// it was closed because it had no place, never as a connection on hold that sent bad packets
	test_check_unsigned_eq (__atomic_load_n (&served.dropped, __ATOMIC_ACQUIRE), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.held, __ATOMIC_ACQUIRE), 0, NULL);

	// the first one is still served
	served_client_write (&first, packets + each, each);
	test_check_true (served_wait_count (&served.packets, SERVED_TEST_BUFFERED + 1));

	free (packets);

	served_client_end (&first);
	served_client_end (&second);
	served_end (&served);

}

// an event that is dropped after its trigger, with two connections that are registered at the same time by the
// two threads of the thpool: one of them runs it, and nobody reads it once it is released
static void test_served_event_once (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);

	test_check_unsigned_eq (cerver_event_unregister (served.cerver, CERVER_EVENT_CLIENT_CONNECTED), 0, NULL);
	test_check_unsigned_eq (
		cerver_event_register (
			served.cerver, CERVER_EVENT_CLIENT_CONNECTED, served_connected, NULL, NULL, false, true
		),
		0, NULL
	);

	__atomic_store_n (&served.hold, true, __ATOMIC_RELEASE);

	served_start (&served);

	ServedClient clients[TLS_REGISTER_THREADS];
	for (unsigned int index = 0; index < TLS_REGISTER_THREADS; index++) {
		served_client_connect (&clients[index]);
		served_client_handshake (&clients[index], NULL, 0);
	}

	test_check_true (served_wait_count (&served.running, 1));

	// the two of them are being registered while the application still has the event of one: each got the info of
	// the cerver, that is sent before the event
	for (unsigned int index = 0; index < TLS_REGISTER_THREADS; index++) {
		served_client_check_info (&clients[index]);
	}

	(void) usleep (test_milliseconds (SERVED_TEST_SETTLE) * SERVED_TEST_MICROSECONDS);

	__atomic_store_n (&served.hold, false, __ATOMIC_RELEASE);

	// the one that ran returns, and no other one runs after it
	test_check_true (served_wait_count (&served.connected, 1));
	(void) usleep (test_milliseconds (SERVED_TEST_SETTLE) * SERVED_TEST_MICROSECONDS);

	test_check_unsigned_eq (__atomic_load_n (&served.connected, __ATOMIC_ACQUIRE), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.running_max, __ATOMIC_ACQUIRE), 1, NULL);

	for (unsigned int index = 0; index < TLS_REGISTER_THREADS; index++) {
		served_client_end (&clients[index]);
	}

	served_end (&served);

}

// a client that updates its keys more times than the reads without plaintext of a call, and then sends a packet,
// all of it in one write: the thread reads what the session still has until the packet, that its fd does not tell
static void served_updates (const CerverHandlerType handler_type) {

	ServedCerver served;
	(void) served_create (&served, handler_type, false);
	served_start (&served);

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);

	test_check_true (served_wait_count (&served.connected, 1));

	for (unsigned int index = 0; index < SERVED_TEST_UPDATES; index++) {
		test_check_true (raw_tls_key_update (client.raw, false));
		test_check_int_eq (raw_tls_handshake (client.raw), RAW_TLS_STEP_DONE, NULL);
	}

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	served_client_write (&client, packet, size);

	test_check_true (served_wait_count (&served.packets, 1));

	served_client_end (&client);
	served_end (&served);

}

static void test_served_updates (void) {

	served_updates (CERVER_HANDLER_TYPE_POLL);
	served_updates (CERVER_HANDLER_TYPE_THREADS);

}

// more plaintext than the reads in a row that a poll thread gives to a socket: the socket is queued and read again
// until the last packet, with nothing else that makes its fd ready
static void test_served_pending_rounds (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);

	// a read gives one packet
	cerver_set_receive_buffer_size (served.cerver, PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE);

	served_start (&served);

	const unsigned int count = CERVER_RECEIVE_PENDING_ROUNDS * 4;
	const size_t each = PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE;

	char *packets = (char *) malloc (each * count);
	test_check_ptr (packets);

	for (unsigned int index = 0; index < count; index++) {
		(void) served_packet (packets + (each * index), PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);
	}

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);

	test_check_true (served_wait_count (&served.connected, 1));

	// a single record with every packet
	served_client_write (&client, packets, each * count);

	test_check_true (served_wait_count (&served.packets, count));

	free (packets);

	served_client_end (&client);
	served_end (&served);

}

// a cerver whose main poll has its max of connections: the place of a connection with TLS is taken before its
// registration, so the one that does not fit is closed without the info of the cerver and without its event
static void test_served_poll_max (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);
	test_check_unsigned_eq (cerver_set_poll_fds (served.cerver, CERVER_DEFAULT_POLL_FDS, 1), 0, NULL);

	served_start (&served);

	ServedClient first;
	served_client_connect (&first);
	served_client_handshake (&first, NULL, 0);

	test_check_true (served_wait_count (&served.connected, 1));
	served_client_check_info (&first);

	ServedClient second;
	served_client_connect (&second);
	served_client_handshake (&second, NULL, 0);

	// the cerver closes it, and it got nothing before
	char bytes[PACKET_HEADER_SIZE];
	test_check_unsigned_eq ((unsigned int) served_client_read (&second, bytes, sizeof (bytes)), 0, NULL);
	test_check_true (served_client_closed (&second));

	test_check_unsigned_eq (__atomic_load_n (&served.connected, __ATOMIC_ACQUIRE), 1, NULL);
	test_check_unsigned_eq ((unsigned int) served.cerver->stats->total_rejected_connections, 1, NULL);

	// the place was given back: the first one leaves and another one fits
	served_client_end (&first);
	served_client_end (&second);

	// until the cerver removed the first one
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (
		__atomic_load_n (&served.cerver->stats->current_active_client_connections, __ATOMIC_ACQUIRE)
		&& (test_wait_now () < deadline)
	) {
		served_wait ();
	}

	ServedClient third;
	served_client_connect (&third);
	served_client_handshake (&third, NULL, 0);

	test_check_true (served_wait_count (&served.connected, 2));
	served_client_check_info (&third);

	served_client_end (&third);
	served_end (&served);

}

// the place of the poll counts from the moment it is taken: while the event of the only connection that fits has
// not returned, and its fd is still not in the poll, a second one is already rejected
static void test_served_poll_max_held (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);
	test_check_unsigned_eq (cerver_set_poll_fds (served.cerver, CERVER_DEFAULT_POLL_FDS, 1), 0, NULL);

	__atomic_store_n (&served.hold, true, __ATOMIC_RELEASE);

	served_start (&served);

	ServedClient first;
	served_client_connect (&first);
	served_client_handshake (&first, NULL, 0);

	test_check_true (served_wait_count (&served.running, 1));

	ServedClient second;
	served_client_connect (&second);
	served_client_handshake (&second, NULL, 0);

	test_check_true (served_client_closed (&second));

	test_check_unsigned_eq (__atomic_load_n (&served.running_max, __ATOMIC_ACQUIRE), 1, NULL);
	test_check_unsigned_eq ((unsigned int) served.cerver->stats->total_rejected_connections, 1, NULL);

	__atomic_store_n (&served.hold, false, __ATOMIC_RELEASE);

	test_check_true (served_wait_count (&served.connected, 1));
	served_client_check_info (&first);

	served_client_end (&first);
	served_client_end (&second);
	served_end (&served);

}

// the fd of a connection with TLS enters the poll as the last step of its registration: a packet that it already
// has is not handled while the event of its client has not returned
static void test_served_registers_last (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);

	__atomic_store_n (&served.hold, true, __ATOMIC_RELEASE);

	served_start (&served);

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, packet, size);

	test_check_true (served_wait_count (&served.running, 1));

	// the info of the cerver arrives before its event returns, and the thread of the poll has had its time
	served_client_check_info (&client);
	(void) usleep (test_milliseconds (SERVED_TEST_SETTLE) * SERVED_TEST_MICROSECONDS);

	test_check_unsigned_eq (__atomic_load_n (&served.packets, __ATOMIC_ACQUIRE), 0, NULL);

	__atomic_store_n (&served.hold, false, __ATOMIC_RELEASE);

	test_check_true (served_wait_count (&served.packets, 1));

	served_client_end (&client);
	served_end (&served);

}

#pragma endregion

#pragma region overload

// the events of the application run in the threads of the thpool of the registrations: while they do not return,
// the connections whose handshake ended wait in its queue, and the ones that do not fit are closed and counted;
// the accept and the handshakes never wait for the application
static void test_served_slow_callback (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);

	__atomic_store_n (&served.hold, true, __ATOMIC_RELEASE);

	served_start (&served);

	ServedClient *clients = (ServedClient *) calloc (SERVED_TEST_FULL, sizeof (ServedClient));
	test_check_ptr (clients);

	for (unsigned int index = 0; index < SERVED_TEST_FULL; index++) {
		served_client_connect (&clients[index]);
		served_client_handshake (&clients[index], NULL, 0);
	}

	// every handshake ended although no event has returned
	served_wait_failures (&served, TLS_FAILURE_REJECTED, SERVED_TEST_REJECTED);

	test_check_unsigned_eq ((unsigned int) served_stats (&served).handshakes, SERVED_TEST_FULL, NULL);
	test_check_unsigned_eq (
		(unsigned int) served_stats (&served).failures[TLS_FAILURE_REJECTED], SERVED_TEST_REJECTED, NULL
	);

	test_check_unsigned_eq (__atomic_load_n (&served.connected, __ATOMIC_ACQUIRE), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.running_max, __ATOMIC_ACQUIRE), TLS_REGISTER_THREADS, NULL);

	// the ones that did not fit were closed, whichever they are: the threads of handshakes can end two of them in
	// another order than the one they connected in
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	unsigned int closed = 0;
	while ((closed < SERVED_TEST_REJECTED) && (test_wait_now () < deadline)) {
		served_wait ();

		for (unsigned int index = 0; index < SERVED_TEST_FULL; index++) {
			if (served_client_ended (&clients[index])) closed += 1;
		}
	}

	test_check_unsigned_eq (closed, SERVED_TEST_REJECTED, NULL);

	// the ones that waited are registered once the application returns
	__atomic_store_n (&served.hold, false, __ATOMIC_RELEASE);

	test_check_true (served_wait_count (&served.connected, SERVED_TEST_FULL - SERVED_TEST_REJECTED));

	for (unsigned int index = 0; index < SERVED_TEST_FULL; index++) {
		served_client_end (&clients[index]);
	}

	free (clients);

	served_end (&served);

}

// cerver_delete () without the teardown and with live clients: the close_notify of each of their sockets is counted
// in the TLS of the cerver when it is deleted, so that is released after them, and the queues of the polls go too
static void test_served_delete_alive (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);
	served_start (&served);

	ServedClient clients[SERVED_TEST_STALLED];
	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
		served_client_connect (&clients[index]);
		served_client_handshake (&clients[index], NULL, 0);
	}

	test_check_true (served_wait_count (&served.connected, SERVED_TEST_STALLED));

	(void) cerver_shutdown (served.cerver);
	test_check_int_eq (pthread_join (served.thread, NULL), 0, NULL);

	// the teardown closes it, and the port is the one of the tests that follow
	(void) close (served.cerver->sock);

	cerver_delete (served.cerver);

	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
		test_check_true (served_client_closed (&clients[index]));

		served_client_end (&clients[index]);
	}

	served_current = NULL;

	(void) unlink (served.chain);
	(void) unlink (served.key);

}

// a listener with its own TLS in a cerver without one; returns its id
static u32 served_listener_create (ServedCerver *served, const CerverHandlerType handler_type) {

	served_make (served, CERVER_TYPE_CUSTOM, handler_type, false);

	u32 id = 0;
	test_check_unsigned_eq (cerver_listener_add (served->cerver, TEST_DEFAULT_ADDRESS, 0, &id), 0, NULL);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, served->chain, served->key), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (served->cerver, id, settings), 0, NULL);

	return id;

}

// only the listener has TLS: its connections use it and the ones of the port of the cerver do not, and none of the
// first ones is ever read in the clear
static void served_listener (const CerverHandlerType handler_type) {

	ServedCerver served;
	const u32 id = served_listener_create (&served, handler_type);
	served_start (&served);

	ServedClient client;
	served_client_connect_port (&client, NULL, cerver_listener_get_port (served.cerver, id));
	served_client_handshake (&client, NULL, 0);

	served_client_check_info (&client);

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	served_client_write (&client, packet, size);
	test_check_true (served_wait_count (&served.packets, 1));

	TlsStats stats;
	test_check_unsigned_eq (cerver_listener_tls_get_stats (served.cerver, id, &stats), 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 1, NULL);

	const int plain = served_socket ();
	test_check (plain >= 0, "the client without TLS did not connect");
	test_check_long_int_eq ((long) send (plain, packet, size, MSG_NOSIGNAL), (long) size, NULL);
	test_check_true (served_wait_count (&served.packets, 2));

	test_check_unsigned_eq (cerver_listener_tls_get_stats (served.cerver, id, &stats), 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 1, NULL);

	(void) close (plain);

	served_client_end (&client);
	served_end (&served);

}

static void test_served_listener (void) {

	served_listener (CERVER_HANDLER_TYPE_POLL);
	served_listener (CERVER_HANDLER_TYPE_THREADS);

}

// cerver_delete () without the teardown and with a live client of a listener that has its own TLS: its socket is
// counted in that TLS when it is deleted, so the listener is released after it
static void test_served_listener_delete_alive (void) {

	ServedCerver served;
	const u32 id = served_listener_create (&served, CERVER_HANDLER_TYPE_POLL);
	served_start (&served);

	ServedClient client;
	served_client_connect_port (&client, NULL, cerver_listener_get_port (served.cerver, id));
	served_client_handshake (&client, NULL, 0);
	served_client_check_info (&client);

	(void) cerver_shutdown (served.cerver);
	test_check_int_eq (pthread_join (served.thread, NULL), 0, NULL);

	// the teardown closes it, and the port is the one of the tests that follow
	(void) close (served.cerver->sock);

	cerver_delete (served.cerver);

	test_check_true (served_client_closed (&client));
	served_client_end (&client);

	served_current = NULL;

	(void) unlink (served.chain);
	(void) unlink (served.key);

}

static void *served_teardown_thread (void *served_ptr) {

	test_check_unsigned_eq (cerver_teardown (((ServedCerver *) served_ptr)->cerver), 0, NULL);

	return NULL;

}

// the cerver ends while registrations wait in the queue of the thpool and two of them run: the ones that wait are
// closed and counted, the ones that run end, and nothing is left
static void test_served_end_queued (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);

	__atomic_store_n (&served.hold, true, __ATOMIC_RELEASE);

	served_start (&served);

	const unsigned int count = TLS_REGISTER_THREADS * 4;

	ServedClient clients[TLS_REGISTER_THREADS * 4];
	for (unsigned int index = 0; index < count; index++) {
		served_client_connect (&clients[index]);
		served_client_handshake (&clients[index], NULL, 0);
	}

	test_check_true (served_wait_count (&served.running, TLS_REGISTER_THREADS));

	// every other one waits in the queue of the thpool
	served_wait_handshakes (&served, count);

	(void) cerver_shutdown (served.cerver);
	test_check_int_eq (pthread_join (served.thread, NULL), 0, NULL);

	// the end of the cerver waits for the registrations that run, in a thread of its own
	pthread_t teardown;
	test_check_int_eq (pthread_create (&teardown, NULL, served_teardown_thread, &served), 0, NULL);

	// the ones that waited are closed and counted while the application still has not returned
	served_wait_failures (&served, TLS_FAILURE_REJECTED, count - TLS_REGISTER_THREADS);

	__atomic_store_n (&served.hold, false, __ATOMIC_RELEASE);

	test_check_int_eq (pthread_join (teardown, NULL), 0, NULL);

	test_check_unsigned_eq (__atomic_load_n (&served.connected, __ATOMIC_ACQUIRE), TLS_REGISTER_THREADS, NULL);

	for (unsigned int index = 0; index < count; index++) {
		served_client_end (&clients[index]);
	}

	served_current = NULL;

	(void) unlink (served.chain);
	(void) unlink (served.key);

}

// clients that never end their handshake, more than the threads that register: they take nothing from the ones
// that do, that go on connecting, and their deadline closes them
static void test_served_stalled (void) {

	ServedCerver served;
	TlsSettings *settings = served_create (&served, CERVER_HANDLER_TYPE_POLL, false);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (SERVED_TEST_STALL_TIMEOUT));

	served_start (&served);

	// the first flight of a handshake and nothing more
	ServedClient stalled[SERVED_TEST_STALLED];
	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
		served_client_connect (&stalled[index]);

		test_check_int_eq (raw_tls_handshake (stalled[index].raw), RAW_TLS_STEP_READ, NULL);
		served_client_flush (&stalled[index]);
	}

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);

	test_check_true (served_wait_count (&served.connected, 1));
	served_client_check_info (&client);

	served_wait_failures (&served, TLS_FAILURE_TIMEOUT, SERVED_TEST_STALLED);

	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
		test_check_true (served_client_closed (&stalled[index]));

		served_client_end (&stalled[index]);
	}

	// the one that ended its handshake is still served
	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	served_client_write (&client, packet, size);
	test_check_true (served_wait_count (&served.packets, 1));

	served_client_end (&client);
	served_end (&served);

}

// a client that sends records without data for as long as its socket takes them
typedef struct ServedFlood {

	ServedClient client;
	pthread_t thread;
	bool stop;
	size_t written;

} ServedFlood;

static void *served_flood_thread (void *flood_ptr) {

	ServedFlood *flood = (ServedFlood *) flood_ptr;

	char bytes[TLS_INPUT_READ_SIZE];
	bool sending = true;
	while (sending && !__atomic_load_n (&flood->stop, __ATOMIC_ACQUIRE)) {
		// a key update is a record that gives no plaintext
		sending = raw_tls_key_update (flood->client.raw, false);
		if (sending) (void) raw_tls_handshake (flood->client.raw);

		const size_t size = sending ? raw_tls_take (flood->client.raw, bytes, sizeof (bytes)) : 0;

		sending = size && (send (flood->client.fd, bytes, size, MSG_NOSIGNAL) == (ssize_t) size);
		if (sending) (void) __atomic_fetch_add (&flood->written, size, __ATOMIC_ACQ_REL);
	}

	return NULL;

}

// clients that never stop sending records without data, more than the threads that register and all read by the
// one thread of the poll: each one gets a few reads in its turn, so the others go on being served
static void test_served_flooded (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);
	served_start (&served);

	ServedFlood floods[SERVED_TEST_STALLED];
	(void) memset (floods, 0, sizeof (floods));

	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
		served_client_connect (&floods[index].client);
		served_client_handshake (&floods[index].client, NULL, 0);
	}

	test_check_true (served_wait_count (&served.connected, SERVED_TEST_STALLED));

	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
		test_check_int_eq (
			pthread_create (&floods[index].thread, NULL, served_flood_thread, &floods[index]), 0, NULL
		);
	}

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);

	test_check_true (served_wait_count (&served.connected, SERVED_TEST_STALLED + 1));
	served_client_check_info (&client);

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	for (unsigned int index = 1; index <= CERVER_RECEIVE_PENDING_ROUNDS; index++) {
		served_client_write (&client, packet, size);
		test_check_true (served_wait_count (&served.packets, index));
	}

	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
		__atomic_store_n (&floods[index].stop, true, __ATOMIC_RELEASE);
		test_check_int_eq (pthread_join (floods[index].thread, NULL), 0, NULL);

		test_check ((floods[index].written > 0), "a client sent no record without data");

		served_client_end (&floods[index].client);
	}

	served_client_end (&client);
	served_end (&served);

}

// clients that leave while they are registered: their handshake ended and the application still has their event
// when their connection is closed; the cerver removes them and goes on serving
static void test_served_leaves (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);

	__atomic_store_n (&served.hold, true, __ATOMIC_RELEASE);

	served_start (&served);

	ServedClient leaving[TLS_REGISTER_THREADS * 2];
	for (unsigned int index = 0; index < (TLS_REGISTER_THREADS * 2); index++) {
		served_client_connect (&leaving[index]);
		served_client_handshake (&leaving[index], NULL, 0);
	}

	test_check_true (served_wait_count (&served.running, TLS_REGISTER_THREADS));

	for (unsigned int index = 0; index < (TLS_REGISTER_THREADS * 2); index++) {
		served_client_end (&leaving[index]);
	}

	__atomic_store_n (&served.hold, false, __ATOMIC_RELEASE);

	test_check_true (served_wait_count (&served.connected, TLS_REGISTER_THREADS * 2));

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);

	test_check_true (served_wait_count (&served.connected, (TLS_REGISTER_THREADS * 2) + 1));
	served_client_check_info (&client);

	served_client_end (&client);
	served_end (&served);

}

#pragma endregion

#pragma region features

// the next packet that the cerver sent, whole; returns the size of its data
static size_t served_client_read_packet (ServedClient *client, PacketHeader *header, char *data, const size_t size) {

	char bytes[PACKET_HEADER_SIZE];
	test_check_unsigned_eq (
		(unsigned int) served_client_read (client, bytes, sizeof (bytes)), PACKET_HEADER_SIZE, NULL
	);

	test_check_int_eq (packet_header_decode ((const u8 *) bytes, header), PACKET_HEADER_RESULT_NONE, NULL);

	const size_t data_size = (size_t) header->packet_size - PACKET_HEADER_SIZE;
	test_check (data_size <= size, "the packet of the cerver does not fit");
	test_check_unsigned_eq (
		(unsigned int) served_client_read (client, data, data_size), (unsigned int) data_size, NULL
	);

	return data_size;

}

// waits until the cerver has these active connections
static void served_wait_active (const ServedCerver *served, const u64 count) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	const u64 *active = &served->cerver->stats->current_active_client_connections;
	while ((__atomic_load_n (active, __ATOMIC_ACQUIRE) != count) && (test_wait_now () < deadline)) served_wait ();

	test_check_unsigned_eq ((unsigned int) __atomic_load_n (active, __ATOMIC_ACQUIRE), (unsigned int) count, NULL);

}

// a session of the cerver that a client can resume, from a connection that both sides closed well
static struct ssl_session_st *served_client_session (void) {

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);

	// the tickets come before the info of the cerver
	served_client_check_info (&client);

	struct ssl_session_st *session = raw_tls_session_get (client.raw);
	test_check_ptr (session);
	test_check (raw_tls_session_is_resumable (session), "the cerver gave no ticket to resume its session");

	raw_tls_close (client.raw);
	served_client_flush (&client);
	test_check_true (served_client_closed (&client));

	served_client_end (&client);

	return session;

}

// a client whose first packet leaves with its hello, as early data: the cerver has it before the handshake ends, no
// fd ever reports it, and its handler gets it once, and before what the client writes later
static void served_first_packet_early (const CerverHandlerType handler_type) {

	ServedCerver served;
	TlsSettings *settings = served_create (&served, handler_type, false);
	tls_settings_set_early_data (settings, SERVED_TEST_EARLY_SIZE);
	served_start (&served);

	struct ssl_session_st *session = served_client_session ();
	test_check_true (served_wait_count (&served.connected, 1));

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	ServedClient client;
	served_client_connect_session (&client, session);
	test_check_int_eq (
		raw_tls_write_early (client.raw, packet, size), RAW_TLS_STEP_DONE, "the client could not write its early data"
	);

	served_client_handshake (&client, NULL, 0);
	test_check_true (raw_tls_early_accepted (client.raw));

	test_check_true (served_wait_count (&served.connected, 2));
	test_check_true (served_wait_count (&served.packets, 1));

	(void) usleep (test_milliseconds (SERVED_TEST_SETTLE) * SERVED_TEST_MICROSECONDS);
	test_check_unsigned_eq (__atomic_load_n (&served.packets, __ATOMIC_ACQUIRE), 1, NULL);

	served_client_write (&client, packet, size);
	test_check_true (served_wait_count (&served.packets, 2));
	test_check_unsigned_eq (
		(unsigned int) __atomic_load_n (&served.bytes, __ATOMIC_ACQUIRE), SERVED_TEST_DATA_SIZE * 2, NULL
	);

	raw_tls_session_free (session);

	served_client_end (&client);
	served_end (&served);

}

static void test_served_first_packet_early (void) {

	served_first_packet_early (CERVER_HANDLER_TYPE_POLL);
	served_first_packet_early (CERVER_HANDLER_TYPE_THREADS);

}

static void *served_reload_thread (void *cerver_ptr) {

	unsigned int failed = 0;
	for (unsigned int index = 0; index < SERVED_TEST_RELOADS; index++) {
		failed += cerver_tls_reload ((Cerver *) cerver_ptr);
	}

	return failed ? cerver_ptr : NULL;

}

// reloads from two threads while the live connections go on sending and new ones arrive: a connection keeps the
// certificates that it started with until it ends, and none is cut
static void test_served_reloads_alive (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);
	served_start (&served);

	ServedClient alive[SERVED_TEST_STALLED];
	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
		served_client_connect (&alive[index]);
		served_client_handshake (&alive[index], NULL, 0);
	}

	test_check_true (served_wait_count (&served.connected, SERVED_TEST_STALLED));

	pthread_t reloaders[SERVED_TEST_RELOADERS];
	for (unsigned int index = 0; index < SERVED_TEST_RELOADERS; index++) {
		test_check_int_eq (
			pthread_create (&reloaders[index], NULL, served_reload_thread, served.cerver), 0, NULL
		);
	}

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	unsigned int packets = 0;
	for (unsigned int round = 0; round < SERVED_TEST_RELOADS; round++) {
		ServedClient passing;
		served_client_connect (&passing);
		served_client_handshake (&passing, packet, size);

		for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
			served_client_write (&alive[index], packet, size);
		}

		packets += SERVED_TEST_STALLED + 1;
		test_check_true (served_wait_count (&served.packets, packets));

		served_client_end (&passing);
	}

	for (unsigned int index = 0; index < SERVED_TEST_RELOADERS; index++) {
		void *failed = NULL;
		test_check_int_eq (pthread_join (reloaders[index], &failed), 0, NULL);
		test_check_null_ptr (failed);
	}

	// the certificates that they started with are gone from the cerver by now
	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) {
		served_client_write (&alive[index], packet, size);
	}

	test_check_true (served_wait_count (&served.packets, packets + SERVED_TEST_STALLED));
	test_check_unsigned_eq (
		(unsigned int) served_stats (&served).reloads, SERVED_TEST_RELOADERS * SERVED_TEST_RELOADS, NULL
	);

	for (unsigned int index = 0; index < SERVED_TEST_STALLED; index++) served_client_end (&alive[index]);

	served_end (&served);

}

// the contents of the file that a client uploads
static char served_file_byte (const size_t index) {

	return (char) (index % SERVED_TEST_FILE_PATTERN);

}

static void served_uploaded (Cerver *cerver, Client *client, Connection *connection, const char *saved_filename) {

	(void) cerver;
	(void) client;
	(void) connection;

	FILE *file = saved_filename ? fopen (saved_filename, "rb") : NULL;
	if (file) {
		size_t size = 0;
		bool same = true;
		for (int byte = fgetc (file); byte != EOF; byte = fgetc (file)) {
			same = same && ((char) byte == served_file_byte (size));
			size += 1;
		}

		(void) fclose (file);
		(void) unlink (saved_filename);

		if (same && (size == SERVED_TEST_FILE_SIZE)) {
			(void) __atomic_fetch_add (&served_current->files, 1, __ATOMIC_ACQ_REL);
		}
	}

}

// sends a byte in its own record; returns true when the cerver ended the connection
static bool served_client_drip (ServedClient *client, const char *byte) {

	test_check_int_eq (raw_tls_write (client->raw, byte, 1), RAW_TLS_STEP_DONE, NULL);

	char record[TLS_INPUT_READ_SIZE];
	const size_t size = raw_tls_take (client->raw, record, sizeof (record));

	return send (client->fd, record, size, MSG_NOSIGNAL) < 0;

}

// the packet that asks for the upload and the file behind it; returns their size
static size_t served_file_request (char *bytes, const size_t room) {

	FileHeader file_header;
	(void) memset (&file_header, 0, sizeof (FileHeader));
	(void) snprintf (file_header.filename, sizeof (file_header.filename), "%s", SERVED_TEST_FILE_NAME);
	file_header.len = SERVED_TEST_FILE_SIZE;

	Packet *packet = packet_create_serialized (
		PACKET_TYPE_REQUEST, REQUEST_PACKET_TYPE_SEND_FILE, &file_header_schema, &file_header
	);
	test_check_ptr (packet);
	test_check_unsigned_eq (packet_generate (packet), 0, NULL);

	const size_t size = packet->packet_size;
	test_check ((size + SERVED_TEST_FILE_SIZE) <= room, "the request and the file do not fit");

	(void) memcpy (bytes, packet->packet, size);
	packet_delete (packet);

	for (size_t index = 0; index < SERVED_TEST_FILE_SIZE; index++) bytes[size + index] = served_file_byte (index);

	return size + SERVED_TEST_FILE_SIZE;

}

// a file that a client uploads: its bytes are decrypted and saved, splice () would save the records; with auth, its
// request and its first bytes come behind the auth packet, and the thread that reads the connection next has them.
// A packet after the file is still in its place
static void served_file (const CerverHandlerType handler_type, const bool auth) {

	ServedCerver served;
	served_make (&served, CERVER_TYPE_FILES, handler_type, auth);
	(void) served_secure (&served);

	char uploads[SERVED_TEST_PATH_SIZE];
	(void) snprintf (uploads, sizeof (uploads), "%s/uploads", served_certificates->directory);
	(void) mkdir (uploads, SERVED_TEST_FOLDER_MODE);

	FileCerver *file_cerver = (FileCerver *) served.cerver->cerver_data;
	file_cerver_set_uploads_path (file_cerver, uploads);
	file_cerver_set_file_upload_cb (file_cerver, served_uploaded);

	served_start (&served);

	const size_t each = PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE;
	const size_t room = (each * 2) + SERVED_TEST_RECORD_SIZE + SERVED_TEST_FILE_SIZE;
	char *bytes = (char *) malloc (room);
	test_check_ptr (bytes);

	size_t size = auth ?
		served_packet (bytes, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, SERVED_TEST_DATA_SIZE) : 0;
	size += served_file_request (bytes + size, room - size);
	size += served_packet (bytes + size, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);
	served_client_write (&client, bytes, size);

	test_check_true (served_wait_count (&served.files, 1));
	test_check_true (served_wait_count (&served.packets, 1));

	free (bytes);

	served_client_end (&client);
	served_end (&served);

	(void) rmdir (uploads);

}

static void test_served_file (void) {

	served_file (CERVER_HANDLER_TYPE_POLL, false);
	served_file (CERVER_HANDLER_TYPE_THREADS, false);
	served_file (CERVER_HANDLER_TYPE_POLL, true);
	served_file (CERVER_HANDLER_TYPE_THREADS, true);

}

// a client that sends a byte of its file each time: each one is a record that comes before its timeout, and the
// connection is ended anyway when the file is slower than the minimum rate
static void test_served_file_drip (void) {

	ServedCerver served;
	served_make (&served, CERVER_TYPE_FILES, CERVER_HANDLER_TYPE_THREADS, false);
	(void) served_secure (&served);

	char uploads[SERVED_TEST_PATH_SIZE];
	(void) snprintf (uploads, sizeof (uploads), "%s/uploads", served_certificates->directory);
	(void) mkdir (uploads, SERVED_TEST_FOLDER_MODE);

	FileCerver *file_cerver = (FileCerver *) served.cerver->cerver_data;
	file_cerver_set_uploads_path (file_cerver, uploads);
	file_cerver_set_file_upload_cb (file_cerver, served_uploaded);

	served_start (&served);

	const size_t room = PACKET_HEADER_SIZE + SERVED_TEST_RECORD_SIZE + SERVED_TEST_FILE_SIZE;
	char *bytes = (char *) malloc (room);
	test_check_ptr (bytes);
	const size_t size = served_file_request (bytes, room) - SERVED_TEST_FILE_SIZE;

	ServedClient client;
	served_client_connect (&client);
	served_client_handshake (&client, NULL, 0);
	served_client_write (&client, bytes, size);

	const double deadline = test_wait_now () + (double) (SERVED_TEST_DRIP_SECONDS * test_time_scale ());

	bool ended = false;
	size_t sent = 0;
	while (!ended && (test_wait_now () < deadline)) {
		(void) usleep (SERVED_TEST_DRIP_MILLISECONDS * SERVED_TEST_MICROSECONDS);

		ended = served_client_ended (&client);
		if (!ended) ended = served_client_drip (&client, bytes + size + sent);
		sent += 1;
	}

	test_check (ended, "a file that comes one byte at a time kept its connection");
	test_check_unsigned_eq (__atomic_load_n (&served.files, __ATOMIC_ACQUIRE), 0, NULL);

	free (bytes);

	served_client_end (&client);
	served_end (&served);

	test_check_int_eq (rmdir (uploads), 0, "a file that was not complete was saved");

}

// a client that authenticates, and the auth packet of another connection with the token that it got
static size_t served_client_token (ServedClient *client, char *bytes, const size_t room) {

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (
		packet, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, SERVED_TEST_DATA_SIZE
	);

	served_client_connect (client);
	served_client_handshake (client, packet, size);

	PacketHeader header;
	size_t data_size = 0;
	do {
		data_size = served_client_read_packet (
			client, &header, bytes + PACKET_HEADER_SIZE, room - PACKET_HEADER_SIZE
		);
	} while (header.packet_type != PACKET_TYPE_AUTH);

	test_check_unsigned_eq (header.request_type, AUTH_PACKET_TYPE_SUCCESS, NULL);
	test_check (data_size > 0, "the cerver gave no token");

	header.request_type = AUTH_PACKET_TYPE_CLIENT_TOKEN;
	packet_header_encode (&header, (u8 *) bytes);

	return PACKET_HEADER_SIZE + data_size;

}

// a second connection that authenticates with the token of the client of the first one, with packets behind it in
// the same write: they are the ones of that client, and the thread that reads the connection next handles them.
// In a poll with a single place it does not fit: it stays on hold, where the packets behind it are more than the bad
// ones that it can send, so it is closed there, and its client goes on with the first one
static void served_token (const CerverHandlerType handler_type, const bool full) {

	ServedCerver served;
	(void) served_create (&served, handler_type, true);
	test_check_unsigned_eq (cerver_set_sessions (served.cerver, session_default_generate_id), 0, NULL);
	if (full) {
		test_check_unsigned_eq (cerver_set_poll_fds (served.cerver, CERVER_DEFAULT_POLL_FDS, 1), 0, NULL);
	}

	served_start (&served);

	const size_t each = PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE;
	const size_t room = SERVED_TEST_RECORD_SIZE + (each * SERVED_TEST_BUFFERED);
	char *bytes = (char *) malloc (room);
	test_check_ptr (bytes);

	ServedClient first;
	size_t size = served_client_token (&first, bytes, SERVED_TEST_RECORD_SIZE);
	test_check_true (served_wait_count (&served.connected, 1));
	if (handler_type == CERVER_HANDLER_TYPE_POLL) served_wait_active (&served, 1);

	for (unsigned int index = 0; index < SERVED_TEST_BUFFERED; index++) {
		size += served_packet (bytes + size, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);
	}

	ServedClient second;
	served_client_connect (&second);
	served_client_handshake (&second, NULL, 0);
	served_client_write (&second, bytes, size);

	unsigned int packets = 0;
	if (full) {
		test_check_true (served_client_closed (&second));
		(void) usleep (test_milliseconds (SERVED_TEST_SETTLE) * SERVED_TEST_MICROSECONDS);
	}

	else {
		packets = SERVED_TEST_BUFFERED;
		test_check_true (served_wait_count (&served.joined, 1));
		test_check_true (served_wait_count (&served.packets, packets));

		served_client_write (&second, bytes + size - each, each);
		packets += 1;
		test_check_true (served_wait_count (&served.packets, packets));
	}

	test_check_unsigned_eq (__atomic_load_n (&served.joined, __ATOMIC_ACQUIRE), full ? 0 : 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.packets, __ATOMIC_ACQUIRE), packets, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.connected, __ATOMIC_ACQUIRE), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.held, __ATOMIC_ACQUIRE), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.dropped, __ATOMIC_ACQUIRE), full ? 1 : 0, NULL);

	// the first connection of the client is still served, also once the second one ended
	served_client_end (&second);
	if (!full) test_check_true (served_wait_count (&served.ended, 1));

	served_client_write (&first, bytes + size - each, each);
	test_check_true (served_wait_count (&served.packets, packets + 1));

	free (bytes);

	served_client_end (&first);
	served_end (&served);

}

// the second connection did not fit in the poll & stays on hold, out of the client of its token: once that client
// ended it authenticates with the same session, and each packet is handled once, by who reads it then
static void test_served_token_again (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, true);
	test_check_unsigned_eq (cerver_set_sessions (served.cerver, session_default_generate_id), 0, NULL);
	test_check_unsigned_eq (cerver_set_poll_fds (served.cerver, CERVER_DEFAULT_POLL_FDS, 1), 0, NULL);
	served_start (&served);

	const size_t each = PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE;
	const size_t room = SERVED_TEST_RECORD_SIZE + (each * SERVED_TEST_BUFFERED);
	char *bytes = (char *) malloc (room);
	test_check_ptr (bytes);

	ServedClient first;
	size_t size = served_client_token (&first, bytes, SERVED_TEST_RECORD_SIZE);
	test_check_true (served_wait_count (&served.connected, 1));
	served_wait_active (&served, 1);

	// a single packet behind the token, that is a bad one on hold
	size += served_packet (bytes + size, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	ServedClient second;
	served_client_connect (&second);
	served_client_handshake (&second, NULL, 0);
	served_client_write (&second, bytes, size);

	PacketHeader header;
	char data[SERVED_TEST_RECORD_SIZE];
	do (void) served_client_read_packet (&second, &header, data, SERVED_TEST_RECORD_SIZE);
	while (header.packet_type != PACKET_TYPE_ERROR);

	served_client_end (&first);
	served_wait_active (&served, 0);

	size = served_packet (bytes, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, SERVED_TEST_DATA_SIZE);
	for (unsigned int index = 0; index < SERVED_TEST_BUFFERED; index++) {
		size += served_packet (bytes + size, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);
	}

	served_client_write (&second, bytes, size);
	test_check_true (served_wait_count (&served.connected, 2));
	test_check_true (served_wait_count (&served.packets, SERVED_TEST_BUFFERED));
	(void) usleep (test_milliseconds (SERVED_TEST_SETTLE) * SERVED_TEST_MICROSECONDS);

	test_check_unsigned_eq (__atomic_load_n (&served.packets, __ATOMIC_ACQUIRE), SERVED_TEST_BUFFERED, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.joined, __ATOMIC_ACQUIRE), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&served.dropped, __ATOMIC_ACQUIRE), 0, NULL);

	served_client_end (&second);
	served_wait_active (&served, 0);

	free (bytes);
	served_end (&served);

}

static void test_served_token (void) {

	served_token (CERVER_HANDLER_TYPE_POLL, false);
	served_token (CERVER_HANDLER_TYPE_THREADS, false);
	served_token (CERVER_HANDLER_TYPE_POLL, true);

}

#pragma endregion

#pragma region maintenance

static CryptoTlsContext *served_context (const ServedCerver *served) {

	CryptoTlsContext *context = cerver_tls_context_get (cerver_tls_of (served->cerver));
	test_check_ptr (context);

	return context;

}

static struct ssl_session_st *served_session (const ServedCerver *served) {

	CryptoTlsContext *context = served_context (served);
	struct ssl_session_st *session = tls_test_session (context);
	cerver_crypto_provider_tls_context_release (context);

	return session;

}

// the session is released: a client offers one only once
static bool served_resumes (const ServedCerver *served, struct ssl_session_st *session) {

	CryptoTlsContext *context = served_context (served);
	const bool resumed = tls_test_resumes (session, context);
	cerver_crypto_provider_tls_context_release (context);

	return resumed;

}

static void served_wait_reloads (const ServedCerver *served, const u64 reloads) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	while ((served_stats (served).reloads < reloads) && (test_wait_now () < deadline)) served_wait ();

	test_check ((served_stats (served).reloads >= reloads), "the cerver did not reload the file that changed");

}

// a file that is written out of the folders that the cerver watches (the one of its certificate too), so a watch only
// sees it take its place
static void served_renewal_path (char *path) {

	(void) snprintf (path, SERVED_TEST_FILE_PATH_SIZE, "%s/renewals", served_certificates->directory);
	(void) mkdir (path, SERVED_TEST_FOLDER_MODE);

	(void) snprintf (path, SERVED_TEST_FILE_PATH_SIZE, "%s/renewals/file", served_certificates->directory);

}

static void served_authority (const char *path) {

	char written[SERVED_TEST_FILE_PATH_SIZE];
	served_renewal_path (written);
	test_certificates_replace (served_certificates->authority, written);

	test_check_int_eq (rename (written, path), 0, NULL);

}

// keys of tickets whose bytes start at a value, in a file that takes the place of the one of before
static void served_ticket_keys (const char *path, const u8 start) {

	char written[SERVED_TEST_FILE_PATH_SIZE];
	served_renewal_path (written);

	u8 key[SERVED_TEST_TICKET_KEY_SIZE];
	for (size_t index = 0; index < sizeof (key); index++) key[index] = (u8) (index + start);

	FILE *file = fopen (written, "wb");
	test_check_ptr (file);
	test_check_unsigned_eq ((unsigned int) fwrite (key, 1, sizeof (key), file), sizeof (key), NULL);
	(void) fclose (file);

	test_check_int_eq (rename (written, path), 0, NULL);

}

// the authorities and the keys of the tickets of a cerver that serves, each in a folder of its own that has nothing
// else that is watched: a renewal of either one reloads the cerver, and the new keys take no ticket of the old ones
static void test_served_watches (void) {

	char authorities[SERVED_TEST_PATH_SIZE];
	(void) snprintf (authorities, sizeof (authorities), "%s/authorities", served_certificates->directory);
	(void) mkdir (authorities, SERVED_TEST_FOLDER_MODE);

	char tickets[SERVED_TEST_PATH_SIZE];
	(void) snprintf (tickets, sizeof (tickets), "%s/tickets", served_certificates->directory);
	(void) mkdir (tickets, SERVED_TEST_FOLDER_MODE);

	char authority[SERVED_TEST_FILE_PATH_SIZE];
	(void) snprintf (authority, sizeof (authority), "%s/ca.pem", authorities);
	served_authority (authority);

	char keys[SERVED_TEST_FILE_PATH_SIZE];
	(void) snprintf (keys, sizeof (keys), "%s/keys", tickets);
	served_ticket_keys (keys, 1);

	ServedCerver served;
	TlsSettings *settings = served_create (&served, CERVER_HANDLER_TYPE_POLL, false);
	test_check_unsigned_eq (tls_settings_set_ca (settings, authority, NULL), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
	cerver_tls_set_reload_watch (served.cerver, true, test_milliseconds (SERVED_TEST_DEBOUNCE));

	served_start (&served);

	struct ssl_session_st *before = served_session (&served);
	struct ssl_session_st *session = served_session (&served);

	served_authority (authority);
	served_wait_reloads (&served, 1);
	test_check_true (served_resumes (&served, before));

	const u64 reloads = served_stats (&served).reloads;
	served_ticket_keys (keys, 2);
	served_wait_reloads (&served, reloads + 1);
	test_check_false (served_resumes (&served, session));

	served_end (&served);

	(void) unlink (authority);
	(void) unlink (keys);
	(void) rmdir (authorities);
	(void) rmdir (tickets);

	(void) snprintf (authority, sizeof (authority), "%s/renewals", served_certificates->directory);
	(void) rmdir (authority);

}

// a cerver whose files can not be watched does not start: it would never see their renewal
static void test_served_watch_fails (void) {

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);
	cerver_tls_set_reload_watch (served.cerver, true, test_milliseconds (SERVED_TEST_DEBOUNCE));

	served_current = &served;

	__atomic_store_n (&served_watch_fails, true, __ATOMIC_RELEASE);
	test_check_unsigned_eq (cerver_start (served.cerver), 1, "a cerver started without the watch of its files");
	test_check_unsigned_eq (__atomic_load_n (&served_watch_failed, __ATOMIC_ACQUIRE), 1, NULL);
	__atomic_store_n (&served_watch_fails, false, __ATOMIC_RELEASE);

	test_check_int_eq (served_socket (), -1, "a cerver that did not start listens");
	test_check_unsigned_eq (cerver_teardown (served.cerver), 0, NULL);

	served_current = NULL;

	(void) unlink (served.chain);
	(void) unlink (served.key);

}

// the keys of the tickets of a cerver that serves rotate by themselves: a ticket is taken while its key is kept,
// and a new one is made with the new key
static void test_served_rotates (void) {

	if (TLS_TICKET_KEYS_ROTATION_SECONDS > SERVED_TEST_ROTATION_MOST) {
		(void) printf ("\tskipped: the rotation of the keys of the tickets, in a build with its period\n");

		return;
	}

	ServedCerver served;
	(void) served_create (&served, CERVER_HANDLER_TYPE_POLL, false);
	served_start (&served);

	test_check_true (served_resumes (&served, served_session (&served)));

	struct ssl_session_st *session = served_session (&served);

	// one period more than the keys that are kept: the clock of the cerver is of whole seconds
	(void) sleep (TLS_TICKET_KEYS_ROTATION_SECONDS * (SERVED_TEST_ROTATION_KEPT + 1));
	test_check_false (served_resumes (&served, session));

	test_check_true (served_resumes (&served, served_session (&served)));

	served_end (&served);

}

// the key of the cerver in a token of PKCS#11: every handshake is signed there, also after a reload, and a
// connection of before the reload goes on
static void served_store_token (const CerverHandlerType handler_type) {

	ServedCerver served;
	served_make (&served, CERVER_TYPE_CUSTOM, handler_type, false);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	tls_test_token_settings (settings);
	test_check_unsigned_eq (cerver_set_tls (served.cerver, settings), 0, NULL);

	served_start (&served);

	char packet[PACKET_HEADER_SIZE + SERVED_TEST_DATA_SIZE];
	const size_t size = served_packet (packet, PACKET_TYPE_APP, SERVED_TEST_REQUEST, SERVED_TEST_DATA_SIZE);

	ServedClient alive;
	served_client_connect (&alive);
	served_client_handshake (&alive, packet, size);
	test_check_true (served_wait_count (&served.packets, 1));

	test_check_unsigned_eq (cerver_tls_reload (served.cerver), 0, NULL);

	ServedClient after;
	served_client_connect (&after);
	served_client_handshake (&after, packet, size);
	test_check_true (served_wait_count (&served.packets, 2));

	served_client_write (&alive, packet, size);
	test_check_true (served_wait_count (&served.packets, 3));

	served_client_end (&alive);
	served_client_end (&after);
	served_end (&served);

}

static void test_served_store_token (void) {

	if (tls_test_token_available ()) {
		served_store_token (CERVER_HANDLER_TYPE_POLL);
		served_store_token (CERVER_HANDLER_TYPE_THREADS);
	}

}

#pragma endregion

void tls_tests_served (const TestCertificates *certificates) {

	(void) printf ("Testing a cerver that serves with TLS...\n");

	served_certificates = certificates;

	test_run (test_served_registers);
	test_run (test_served_first_packet);
	test_run (test_served_handler_ends);
	test_run (test_served_first_packet_on_hold);
	test_run (test_served_on_hold_buffer);
	test_run (test_served_on_hold_taken);
	test_run (test_served_on_hold_full);
	test_run (test_served_event_once);
	test_run (test_served_updates);
	test_run (test_served_pending_rounds);
	test_run (test_served_poll_max);
	test_run (test_served_poll_max_held);
	test_run (test_served_registers_last);

	test_run (test_served_slow_callback);
	test_run (test_served_end_queued);
	test_run (test_served_delete_alive);
	test_run (test_served_listener);
	test_run (test_served_listener_delete_alive);
	test_run (test_served_stalled);
	test_run (test_served_flooded);
	test_run (test_served_leaves);

	test_run (test_served_first_packet_early);
	test_run (test_served_reloads_alive);
	test_run (test_served_file);
	test_run (test_served_file_drip);
	test_run (test_served_token);
	test_run (test_served_token_again);

	test_run (test_served_watches);
	test_run (test_served_watch_fails);
	test_run (test_served_rotates);
	test_run (test_served_store_token);

	(void) printf ("Done!\n");

}
