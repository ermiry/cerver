#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/ssl.h>

#include <cerver/admin/admin.h>
#include <cerver/admin/cerver.h>
#include <cerver/auth/auth.h>
#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/client/events.h>
#include <cerver/client/requests.h>
#include <cerver/connection/connection.h>
#include <cerver/connection/data.h>
#include <cerver/connection/end.h>
#include <cerver/core/cerver.h>
#include <cerver/core/listener.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/files/cerver.h>
#include <cerver/files/files.h>
#include <cerver/handler/events.h>
#include <cerver/handler/handler.h>
#include <cerver/load/balancer.h>
#include <cerver/load/end.h>
#include <cerver/load/service.h>
#include <cerver/load/start.h>
#include <cerver/network/socket.h>
#include <cerver/packets/packets.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/client.h>
#include <cerver/tls/tls.h>

#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

// the other types of cervers with TLS, with the clients of cerver in the same process:
// - a FILES cerver sends a file to a client (encrypted by cerver, or by the kernel with kTLS and sendfile ())
// and saves the file that a client uploads (file_receive_decrypted ()), with the same bytes, in POLL and THREADS
// - a BALANCER with TLS towards its clients and towards its services routes the packets both ways
// - a CUSTOM cerver with auth_required: the connection is put on hold after its handshake, it authenticates
// and its packets are echoed; a wrong token is dropped, in POLL and THREADS
// - a CUSTOM cerver handles the packet that arrives in the same segment as the end of the handshake,
// also the one that authenticates, and it refuses what is not a handshake

// the ports after the ones of the providers test
#define CERVERS_PORT_BASE				(TLS_TEST_PORT_BASE + (1 << 9))

#define CERVERS_ADDRESS					"127.0.0.1"

#define CERVERS_THREADS					4
#define CERVERS_POLL_TIMEOUT			200
#define CERVERS_JOIN_SECONDS			8

// a deadline for the handshakes, the clients of these tests never leave one in the middle
#define CERVERS_HANDSHAKE_TIMEOUT		(1 << 11)
// of a handshake that arrives in pieces
#define CERVERS_PIECES_TIMEOUT			(1 << 13)
// of the clients that never end theirs, before the timeout of a raw client
#define CERVERS_SHORT_TIMEOUT			(1 << 10)

// the root, a folder of the root and a file of a folder, each one fits in the next one
#define CERVERS_ROOT_SIZE				64
#define CERVERS_FOLDER_SIZE				(CERVERS_ROOT_SIZE * 2)
#define CERVERS_PATH_SIZE				512
#define CERVERS_DIRECTORY_MODE			0700
#define CERVERS_DIRECTORY_TEMPLATE		"/tmp/cerver-tls-cervers-XXXXXX"

#define CERVERS_SERVED_FOLDER			"served"
#define CERVERS_CERVER_UPLOADS_FOLDER	"cerver-uploads"
#define CERVERS_CLIENT_UPLOADS_FOLDER	"client-uploads"
#define CERVERS_SEND_FOLDER				"send"

#define CERVERS_SERVED_NAME				"served.bin"
#define CERVERS_SENT_NAME				"sent.bin"

// more than the records of 2^14 and the mark of 2^16 of a send, and not a multiple of them
#define CERVERS_FILE_SIZE				((1 << 20) + (1 << 10) + 3)
#define CERVERS_BYTE_PATTERN			0xFF
#define CERVERS_SERVED_SEED				0
#define CERVERS_SENT_SEED				7

#define CERVERS_REQUEST_ECHO			1
#define CERVERS_REQUEST_COUNT			2
#define CERVERS_REQUEST_TAKE			3
#define CERVERS_PACKETS					32
#define CERVERS_BODY_SIZE				(1 << 10)
#define CERVERS_MAX_PACKET_SIZE			(1 << 16)

// smaller than the header of a record
#define CERVERS_PIECE_SIZE				3

// the packets that follow the credentials in their record
#define CERVERS_FIRST_PACKETS			3
#define CERVERS_FIRST_SIZE				(1 << 13)

// the seconds that a packet has to be handled before the event of its client ends, that is an error
#define CERVERS_EARLY_SECONDS			1

// what a client that sends records without data has sent before another one sends its packet
#define CERVERS_FLOOD_STARTED			(1 << 16)

// a file for a client that reads slowly: with TLS each piece of 2^16 that is encrypted takes it longer than the limit
#define CERVERS_SLOW_FILE_SIZE			((1 << 18) + 3)
#define CERVERS_SLOW_BLOCK				1000
#define CERVERS_SLOW_LIMIT				600
#define CERVERS_SLOW_TIMEOUT			64
#define CERVERS_SLOW_BUFFER				(1 << 13)
#define CERVERS_SLOW_READ				(1 << 12)
#define CERVERS_SLOW_PAUSE				(1 << 16)
#define CERVERS_SLOW_NAME				"slow.bin"
#define CERVERS_SLOW_END				"after the file"

// what does not fit in the buffers of a client that does not read, and the seconds of the stop
#define CERVERS_STOPPED_SIZE			(1 << 22)
#define CERVERS_STOPPED_TIMEOUT			1

#define CERVERS_SERVICES				2
#define CERVERS_RECONNECT_SECONDS		1

#define CERVERS_AUTH_TOKEN_SIZE			64
#define CERVERS_AUTH_TOKEN				"tls-on-hold-token"
#define CERVERS_AUTH_WRONG_TOKEN		"tls-wrong-token"
#define CERVERS_AUTH_MAX_TRIES			1
// the thread that receives can have the session when an end is asked for, and then it has no close_notify
#define CERVERS_ENDED_TRIES				16

typedef struct CerversCerver {

	Cerver *cerver;
	pthread_t thread;
	u8 start_result;

	unsigned int started;
	unsigned int packets;

} CerversCerver;

typedef struct CerversClient {

	Client *client;
	Connection *connection;

} CerversClient;

typedef struct CerversToken {

	char token[CERVERS_AUTH_TOKEN_SIZE];

} CerversToken;

typedef struct CerversFolders {

	char root[CERVERS_ROOT_SIZE];
	char served[CERVERS_FOLDER_SIZE];
	char cerver_uploads[CERVERS_FOLDER_SIZE];
	char client_uploads[CERVERS_FOLDER_SIZE];
	char send[CERVERS_FOLDER_SIZE];
	char sent_file[CERVERS_PATH_SIZE];

} CerversFolders;

static u16 cervers_port = CERVERS_PORT_BASE;

static CerversFolders folders;

static unsigned int echoes = 0;
static unsigned int bad_echoes = 0;

static unsigned int cerver_uploads = 0;
static unsigned int client_uploads = 0;

static unsigned int on_hold_connections = 0;
static unsigned int success_auths = 0;
static unsigned int connected_admins = 0;
static unsigned int failed_auths = 0;
static unsigned int admin_packets = 0;

// the packets that were handled before the action of the event of their client returned
static unsigned int early_packets = 0;

// the one of the last client that connected
static Client *connected_client = NULL;
static Connection *connected_connection = NULL;
static unsigned int connected_clients = 0;
static size_t connected_connections = 0;

// the event of a client that left can return
static unsigned int left_released = 0;

static char cerver_saved_filename[CERVERS_PATH_SIZE] = { 0 };
static char client_saved_filename[CERVERS_PATH_SIZE] = { 0 };

static void cervers_counters_reset (void) {

	__atomic_store_n (&echoes, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&bad_echoes, 0, __ATOMIC_SEQ_CST);

	__atomic_store_n (&cerver_uploads, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&client_uploads, 0, __ATOMIC_SEQ_CST);

	__atomic_store_n (&on_hold_connections, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&success_auths, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connected_admins, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&failed_auths, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&admin_packets, 0, __ATOMIC_SEQ_CST);

	__atomic_store_n (&early_packets, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connected_clients, 0, __ATOMIC_SEQ_CST);

}

#pragma region bytes

static char cervers_byte (const size_t index, const unsigned int seed) {

	return (char) ((index + seed) & CERVERS_BYTE_PATTERN);

}

static void cervers_body_fill (char *body, const size_t size) {

	for (size_t index = 0; index < size; index++) body[index] = cervers_byte (index, 0);

}

static bool cervers_body_check (const char *body, const size_t size) {

	bool valid = (size == CERVERS_BODY_SIZE);
	for (size_t index = 0; valid && (index < size); index++) valid = (body[index] == cervers_byte (index, 0));

	return valid;

}

static void cervers_file_create (const char *filename, const size_t size, const unsigned int seed) {

	FILE *file = fopen (filename, "wb");
	test_check_ptr (file);

	for (size_t index = 0; index < size; index++) (void) fputc (cervers_byte (index, seed), file);

	(void) fclose (file);

}

static bool cervers_file_check (const char *filename, const size_t size, const unsigned int seed) {

	bool valid = false;

	FILE *file = fopen (filename, "rb");
	if (file) {
		valid = true;

		size_t index = 0;
		int c = 0;
		while (valid && ((c = fgetc (file)) != EOF)) {
			valid = (index < size) && ((char) c == cervers_byte (index, seed));
			index += 1;
		}

		if (index != size) valid = false;

		(void) fclose (file);
	}

	return valid;

}

static void cervers_folder (char *path, const char *folder) {

	(void) snprintf (path, CERVERS_FOLDER_SIZE, "%s/%s", folders.root, folder);
	test_check_int_eq (mkdir (path, CERVERS_DIRECTORY_MODE), 0, NULL);

}

static void cervers_folders_create (void) {

	(void) snprintf (folders.root, CERVERS_ROOT_SIZE, "%s", CERVERS_DIRECTORY_TEMPLATE);
	test_check_ptr (mkdtemp (folders.root));

	cervers_folder (folders.served, CERVERS_SERVED_FOLDER);
	cervers_folder (folders.cerver_uploads, CERVERS_CERVER_UPLOADS_FOLDER);
	cervers_folder (folders.client_uploads, CERVERS_CLIENT_UPLOADS_FOLDER);
	cervers_folder (folders.send, CERVERS_SEND_FOLDER);

	char served_file[CERVERS_PATH_SIZE];
	(void) snprintf (served_file, sizeof (served_file), "%s/%s", folders.served, CERVERS_SERVED_NAME);
	cervers_file_create (served_file, CERVERS_FILE_SIZE, CERVERS_SERVED_SEED);

	(void) snprintf (folders.sent_file, CERVERS_PATH_SIZE, "%s/%s", folders.send, CERVERS_SENT_NAME);
	cervers_file_create (folders.sent_file, CERVERS_FILE_SIZE, CERVERS_SENT_SEED);

}

static void cervers_folders_delete (void) {

	test_check_unsigned_eq (files_remove_recursive (folders.root), 0, NULL);

}

#pragma endregion

#pragma region cerver

static void *cervers_started (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_counter_add ((unsigned int *) event_data->action_args);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void *cervers_count_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_counter_add ((unsigned int *) event_data->action_args);

	cerver_event_data_delete (event_data);

	return NULL;

}

static TlsSettings *cervers_server_settings (const TestCertificates *certificates) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL
	);

	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (CERVERS_HANDSHAKE_TIMEOUT));

	return settings;

}

// the address of the connection is verified in the IP of the certificate
static TlsSettings *cervers_client_settings (const TestCertificates *certificates) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);

	return settings;

}

static Cerver *cervers_cerver_create (
	const CerverType type, const char *name, const u16 port, const CerverHandlerType handler_type
) {

	Cerver *cerver = cerver_create (type, name, port, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, CERVERS_THREADS);
	cerver_set_handler_type (cerver, handler_type);
	cerver_set_poll_time_out (cerver, CERVERS_POLL_TIMEOUT);
	cerver_set_max_received_packet_size (cerver, CERVERS_MAX_PACKET_SIZE);

	return cerver;

}

static void *cervers_cerver_thread (void *server_ptr) {

	CerversCerver *server = (CerversCerver *) server_ptr;

	server->start_result = cerver_start (server->cerver);

	return NULL;

}

// starts the cerver in its thread and waits for its event
static void cervers_cerver_run (CerversCerver *server, Cerver *cerver) {

	server->cerver = cerver;
	server->start_result = 0;
	server->started = 0;
	server->packets = 0;

	(void) cerver_event_register (
		cerver, CERVER_EVENT_STARTED,
		cervers_started, &server->started, NULL,
		false, false
	);

	test_check_int_eq (pthread_create (&server->thread, NULL, cervers_cerver_thread, server), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&server->started, 1, TEST_WAIT_SECONDS),
		1, "the cerver did not start"
	);

}

static void cervers_cerver_start (CerversCerver *server, Cerver *cerver, TlsSettings *settings) {

	test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);
	test_check_true (cerver_has_tls (cerver));

	cervers_cerver_run (server, cerver);

}

static void cervers_join (const pthread_t thread) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += CERVERS_JOIN_SECONDS;

	test_check_int_eq (pthread_timedjoin_np (thread, NULL, &deadline), 0, "the start did not return");

}

static TlsStats cervers_cerver_stats (const Cerver *cerver) {

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (cerver, &stats), 0, NULL);

	return stats;

}

// the data of a CUSTOM cerver of these tests is its CerversCerver, the one of a FILES cerver is released with it
static void cervers_cerver_stop (CerversCerver *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	cervers_join (server->thread);
	test_check_unsigned_eq (server->start_result, 0, NULL);

	if (server->cerver->type == CERVER_TYPE_CUSTOM) server->cerver->cerver_data = NULL;
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);
	server->cerver = NULL;

}

// the response goes with the route id of the request, so a balancer routes it back
static void cervers_echo (const Packet *packet) {

	Packet *response = packet_generate_request (
		PACKET_TYPE_APP, packet->header.request_type,
		packet->data, packet->data_size
	);

	test_check_ptr (response);

	packet_set_route_id (response, packet->header.route_id);
	packet_set_network_values (response, packet->cerver, packet->client, packet->connection, NULL);

	(void) packet_send (response, 0, NULL, false);

	packet_delete (response);

}

// the thread that receives from the connection keeps it in its client
static void cervers_take (const Packet *packet) {

	test_check_unsigned_eq (client_connection_remove (packet->client, packet->connection), 1, NULL);
	test_check_int_eq (client_connection_unregister (packet->client, packet->connection), 1, NULL);
	test_check_unsigned_eq (packet->client->connections->size, 1, NULL);

}

static void cervers_cerver_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	CerversCerver *server = (CerversCerver *) packet->cerver->cerver_data;

	if (packet->header.request_type == CERVERS_REQUEST_TAKE) cervers_take (packet);

	if (server) test_counter_add (&server->packets);

	if (packet->header.request_type == CERVERS_REQUEST_ECHO) cervers_echo (packet);

}

// a CUSTOM cerver that echoes the requests, it finds its CerversCerver in its data, never deleted by the cerver
static Cerver *cervers_echo_cerver_create (
	CerversCerver *server, const char *name, const u16 port, const CerverHandlerType handler_type
) {

	Cerver *cerver = cervers_cerver_create (CERVER_TYPE_CUSTOM, name, port, handler_type);
	cerver->cerver_data = server;

	Handler *app_handler = handler_create (cervers_cerver_handler);
	handler_set_direct_handle (app_handler, true);
	cerver_set_app_handlers (cerver, app_handler, NULL);

	return cerver;

}

#pragma endregion

#pragma region client

static void cervers_client_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	if (cervers_body_check ((const char *) packet->data, packet->data_size)) test_counter_add (&echoes);
	else test_counter_add (&bad_echoes);

}

// without the certificates the client does not use TLS
static Client *cervers_client_create (const TestCertificates *certificates) {

	Client *client = client_create ();
	test_check_ptr (client);

	client_set_max_received_packet_size (client, CERVERS_MAX_PACKET_SIZE);
	if (certificates) {
		test_check_unsigned_eq (client_set_tls (client, cervers_client_settings (certificates)), 0, NULL);
	}

	Handler *app_handler = handler_create (cervers_client_handler);
	handler_set_direct_handle (app_handler, true);
	client_set_app_handlers (client, app_handler, NULL);

	return client;

}

static Connection *cervers_client_connection (Client *client, const u16 port) {

	Connection *connection = client_connection_create (client, CERVERS_ADDRESS, port, PROTOCOL_TCP, false);
	test_check_ptr (connection);

	return connection;

}

static void cervers_client_start (const CerversClient *client) {

	test_check_int_eq (client_connect_and_start (client->client, client->connection), 0, "failed to connect");

}

static CerversClient cervers_client_connect (const TestCertificates *certificates, const u16 port) {

	CerversClient client = { NULL, NULL };

	client.client = cervers_client_create (certificates);
	client.connection = cervers_client_connection (client.client, port);
	cervers_client_start (&client);

	return client;

}

static void cervers_client_send (const CerversClient *client) {

	char body[CERVERS_BODY_SIZE];
	cervers_body_fill (body, CERVERS_BODY_SIZE);

	Packet *packet = packet_generate_request (PACKET_TYPE_APP, CERVERS_REQUEST_ECHO, body, CERVERS_BODY_SIZE);
	test_check_ptr (packet);

	packet_set_network_values (packet, NULL, client->client, client->connection, NULL);
	test_check_unsigned_eq (packet_send (packet, 0, NULL, false), 0, NULL);

	packet_delete (packet);

}

static void cervers_client_check_echoes (const CerversClient *client, const unsigned int count) {

	const unsigned int expected = __atomic_load_n (&echoes, __ATOMIC_SEQ_CST) + count;

	for (unsigned int index = 0; index < count; index++) cervers_client_send (client);

	test_check_unsigned_eq (
		test_wait_counter (&echoes, expected, TEST_WAIT_SECONDS),
		expected, "the responses did not arrive"
	);

	test_check_unsigned_eq (__atomic_load_n (&bad_echoes, __ATOMIC_SEQ_CST), 0, "a response had other bytes");

}

static TlsStats cervers_client_stats (const CerversClient *client) {

	TlsStats stats;
	test_check_unsigned_eq (client_tls_get_stats (client->client, &stats), 0, NULL);

	return stats;

}

static void cervers_client_end (CerversClient *client) {

	if (client_is_running (client->client)) (void) client_connection_end (client->client, client->connection);

	test_check_unsigned_eq (client_teardown (client->client), 0, NULL);
	client->client = NULL;
	client->connection = NULL;

}

#pragma endregion

#pragma region files

static void cervers_files_cerver_upload (
	Cerver *cerver, Client *client, Connection *connection, const char *saved_filename
) {

	(void) cerver;
	(void) client;
	(void) connection;

	(void) snprintf (cerver_saved_filename, CERVERS_PATH_SIZE, "%s", saved_filename);

	test_counter_add (&cerver_uploads);

}

static void cervers_files_client_upload (Client *client, Connection *connection, const char *saved_filename) {

	(void) client;
	(void) connection;

	(void) snprintf (client_saved_filename, CERVERS_PATH_SIZE, "%s", saved_filename);

	test_counter_add (&client_uploads);

}

static void cervers_files_cerver_start (
	CerversCerver *server, const TestCertificates *certificates,
	const u16 port, const CerverHandlerType handler_type, const bool ktls
) {

	Cerver *cerver = cervers_cerver_create (CERVER_TYPE_FILES, "tls-files", port, handler_type);

	FileCerver *file_cerver = (FileCerver *) cerver->cerver_data;
	test_check_ptr (file_cerver);

	test_check_unsigned_eq (file_cerver_add_path (file_cerver, folders.served), 0, NULL);
	file_cerver_set_uploads_path (file_cerver, folders.cerver_uploads);
	file_cerver_set_file_upload_cb (file_cerver, cervers_files_cerver_upload);

	TlsSettings *settings = cervers_server_settings (certificates);
	tls_settings_set_ktls (settings, ktls);

	cervers_cerver_start (server, cerver, settings);

}

static void cervers_files_get (const CerversClient *client) {

	const unsigned int expected = __atomic_load_n (&client_uploads, __ATOMIC_SEQ_CST) + 1;

	test_check_unsigned_eq (client_file_get (client->client, client->connection, CERVERS_SERVED_NAME), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&client_uploads, expected, TEST_WAIT_SECONDS),
		expected, "the file did not arrive"
	);

	test_check (
		cervers_file_check (client_saved_filename, CERVERS_FILE_SIZE, CERVERS_SERVED_SEED),
		"the received file is different"
	);

}

static void cervers_files_send (const CerversClient *client) {

	const unsigned int expected = __atomic_load_n (&cerver_uploads, __ATOMIC_SEQ_CST) + 1;

	test_check_unsigned_eq (client_file_send (client->client, client->connection, folders.sent_file), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&cerver_uploads, expected, TEST_WAIT_SECONDS),
		expected, "the cerver did not save the file"
	);

	test_check (
		cervers_file_check (cerver_saved_filename, CERVERS_FILE_SIZE, CERVERS_SENT_SEED),
		"the saved file is different"
	);

}

static void cervers_files_check (
	const TestCertificates *certificates, const CerverHandlerType handler_type, const bool ktls
) {

	cervers_counters_reset ();

	const u16 port = cervers_port++;

	CerversCerver server;
	cervers_files_cerver_start (&server, certificates, port, handler_type, ktls);

	CerversClient client = { NULL, NULL };
	client.client = cervers_client_create (certificates);
	client_files_set_uploads_path (client.client, folders.client_uploads);
	client_files_set_file_upload_cb (client.client, cervers_files_client_upload);
	client.connection = cervers_client_connection (client.client, port);
	cervers_client_start (&client);

	// twice each way, in the same connection: what follows a file is read as packets again
	cervers_files_get (&client);
	cervers_files_send (&client);
	cervers_files_get (&client);
	cervers_files_send (&client);

	test_check_unsigned_eq ((unsigned int) cervers_client_stats (&client).handshakes, 1, NULL);

	cervers_client_end (&client);

	const TlsStats stats = cervers_cerver_stats (server.cerver);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 1, NULL);

	// the kernel can refuse kTLS (without the module tls), then cerver encrypts and the bytes are the same
	if (!ktls) test_check_unsigned_eq ((unsigned int) stats.ktls_send, 0, NULL);
	else if (test_ktls_check ("the files of a client")) test_check_true (stats.ktls_send > 0);
	(void) printf ("\t\tkTLS %s: %u sends of the kernel\n", ktls ? "on" : "off", (unsigned int) stats.ktls_send);

	cervers_cerver_stop (&server);

}

static void test_cervers_files_poll (const TestCertificates *certificates) {

	cervers_files_check (certificates, CERVER_HANDLER_TYPE_POLL, false);
	cervers_files_check (certificates, CERVER_HANDLER_TYPE_POLL, true);

}

static void test_cervers_files_threads (const TestCertificates *certificates) {

	cervers_files_check (certificates, CERVER_HANDLER_TYPE_THREADS, false);
	cervers_files_check (certificates, CERVER_HANDLER_TYPE_THREADS, true);

}

#pragma endregion

#pragma region balancer

typedef struct CerversBalancer {

	Balancer *balancer;
	u16 port;

	pthread_t thread;
	u8 start_result;

	unsigned int started;

	CerversCerver services[CERVERS_SERVICES];
	u16 service_ports[CERVERS_SERVICES];

} CerversBalancer;

static void *cervers_balancer_thread (void *balancer_ptr) {

	CerversBalancer *balancer = (CerversBalancer *) balancer_ptr;

	balancer->start_result = balancer_start (balancer->balancer);

	return NULL;

}

static void cervers_balancer_service_start (
	CerversBalancer *balancer, const TestCertificates *certificates, const unsigned int index
) {

	CerversCerver *service = &balancer->services[index];
	Cerver *cerver = cervers_echo_cerver_create (
		service, "tls-service", balancer->service_ports[index], CERVER_HANDLER_TYPE_THREADS
	);

	cervers_cerver_start (service, cerver, cervers_server_settings (certificates));

}

static void cervers_balancer_services_start (CerversBalancer *balancer, const TestCertificates *certificates) {

	for (unsigned int index = 0; index < CERVERS_SERVICES; index++) {
		cervers_balancer_service_start (balancer, certificates, index);
	}

}

static void cervers_balancer_create (CerversBalancer *balancer, const TestCertificates *certificates) {

	balancer->port = cervers_port++;
	for (unsigned int index = 0; index < CERVERS_SERVICES; index++) balancer->service_ports[index] = cervers_port++;

	balancer->balancer = balancer_create (
		"tls-balancer", BALANCER_TYPE_ROUND_ROBIN,
		balancer->port, CERVER_DEFAULT_CONNECTION_QUEUE,
		CERVERS_SERVICES
	);

	test_check_ptr (balancer->balancer);

	cerver_set_reusable_address_flags (balancer->balancer->cerver, true);
	cerver_set_max_received_packet_size (balancer->balancer->cerver, CERVERS_MAX_PACKET_SIZE);
	client_set_max_received_packet_size (balancer->balancer->client, CERVERS_MAX_PACKET_SIZE);

	// TLS towards the clients of the balancer and towards its services
	test_check_unsigned_eq (
		cerver_set_tls (balancer->balancer->cerver, cervers_server_settings (certificates)), 0, NULL
	);

	test_check_unsigned_eq (
		balancer_set_services_tls (balancer->balancer, cervers_client_settings (certificates)), 0, NULL
	);

	for (unsigned int index = 0; index < CERVERS_SERVICES; index++) {
		test_check_unsigned_eq (
			balancer_service_register (balancer->balancer, CERVERS_ADDRESS, balancer->service_ports[index]),
			0, NULL
		);

		balancer_service_set_reconnect_wait_time (balancer->balancer->services[index], CERVERS_RECONNECT_SECONDS);
	}

	(void) cerver_event_register (
		balancer->balancer->cerver, CERVER_EVENT_STARTED,
		cervers_started, &balancer->started, NULL,
		false, false
	);

}

static void cervers_balancer_start (CerversBalancer *balancer, const TestCertificates *certificates) {

	cervers_balancer_create (balancer, certificates);
	cervers_balancer_services_start (balancer, certificates);

	balancer->started = 0;
	balancer->start_result = 0;

	test_check_int_eq (pthread_create (&balancer->thread, NULL, cervers_balancer_thread, balancer), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&balancer->started, 1, TEST_WAIT_SECONDS),
		1, "the balancer did not start"
	);

	for (unsigned int index = 0; index < CERVERS_SERVICES; index++) {
		test_check_int_eq (
			balancer_service_get_status (balancer->balancer->services[index]), SERVICE_STATUS_WORKING,
			"a service with TLS is not working"
		);
	}

}

static void cervers_balancer_stop (CerversBalancer *balancer) {

	test_check_unsigned_eq (cerver_shutdown (balancer->balancer->cerver), 0, NULL);
	cervers_join (balancer->thread);
	test_check_unsigned_eq (balancer->start_result, 0, NULL);

	test_check_unsigned_eq (balancer_teardown (balancer->balancer), 0, NULL);
	balancer->balancer = NULL;

	for (unsigned int index = 0; index < CERVERS_SERVICES; index++) cervers_cerver_stop (&balancer->services[index]);

}

static void test_cervers_balancer (const TestCertificates *certificates) {

	cervers_counters_reset ();

	CerversBalancer balancer;
	(void) memset (&balancer, 0, sizeof (CerversBalancer));
	cervers_balancer_start (&balancer, certificates);

	// the connections of the balancer to its services made their handshakes
	TlsStats services_stats;
	test_check_unsigned_eq (client_tls_get_stats (balancer.balancer->client, &services_stats), 0, NULL);
	test_check_true (services_stats.handshakes >= CERVERS_SERVICES);

	CerversClient client = cervers_client_connect (certificates, balancer.port);
	cervers_client_check_echoes (&client, CERVERS_PACKETS);

	// round robin used every service
	for (unsigned int index = 0; index < CERVERS_SERVICES; index++) {
		test_check_unsigned_gt (__atomic_load_n (&balancer.services[index].packets, __ATOMIC_SEQ_CST), 0);
		test_check_true (cervers_cerver_stats (balancer.services[index].cerver).handshakes >= 1);
	}

	test_check_unsigned_eq ((unsigned int) cervers_client_stats (&client).handshakes, 1, NULL);
	test_check_true (cervers_cerver_stats (balancer.balancer->cerver).handshakes >= 1);

	cervers_client_end (&client);

	cervers_balancer_stop (&balancer);

}

// the service can go on to the unavailable status before it is seen as disconnected
static bool cervers_wait_service_lost (const Service *service) {

	const time_t deadline = time (NULL) + TEST_WAIT_SECONDS;
	ServiceStatus status = balancer_service_get_status (service);
	while ((status != SERVICE_STATUS_DISCONNECTED) && (status != SERVICE_STATUS_UNAVAILABLE) && (time (NULL) < deadline)) {
		(void) usleep (1 << 12);
		status = balancer_service_get_status (service);
	}

	return (status == SERVICE_STATUS_DISCONNECTED) || (status == SERVICE_STATUS_UNAVAILABLE);

}

static bool cervers_wait_service (const Service *service, const ServiceStatus status) {

	const time_t deadline = time (NULL) + TEST_WAIT_SECONDS;
	while ((balancer_service_get_status (service) != status) && (time (NULL) < deadline)) (void) usleep (1 << 12);

	return (balancer_service_get_status (service) == status);

}

// a service that comes back has a new handshake before it is working again
static void test_cervers_balancer_reconnect (const TestCertificates *certificates) {

	cervers_counters_reset ();

	CerversBalancer balancer;
	(void) memset (&balancer, 0, sizeof (CerversBalancer));
	cervers_balancer_start (&balancer, certificates);

	TlsStats before;
	test_check_unsigned_eq (client_tls_get_stats (balancer.balancer->client, &before), 0, NULL);

	Service *service = balancer.balancer->services[0];
	cervers_cerver_stop (&balancer.services[0]);
	test_check_true (cervers_wait_service_lost (service));

	cervers_balancer_service_start (&balancer, certificates, 0);
	test_check (cervers_wait_service (service, SERVICE_STATUS_WORKING), "the service is not working again");

	TlsStats after;
	test_check_unsigned_eq (client_tls_get_stats (balancer.balancer->client, &after), 0, NULL);
	test_check_unsigned_eq (
		(unsigned int) after.handshakes, (unsigned int) before.handshakes + 1, "the service connected without a handshake"
	);

	CerversClient client = cervers_client_connect (certificates, balancer.port);
	cervers_client_check_echoes (&client, CERVERS_PACKETS);
	test_check_unsigned_gt (__atomic_load_n (&balancer.services[0].packets, __ATOMIC_SEQ_CST), 0);
	cervers_client_end (&client);

	cervers_balancer_stop (&balancer);

}

#pragma endregion

#pragma region auth

static u8 cervers_auth_method (void *auth_method_ptr) {

	const AuthMethod *auth_method = (const AuthMethod *) auth_method_ptr;
	const AuthData *auth_data = auth_method->auth_data;

	u8 retval = 1;
	if (auth_data && (auth_data->auth_data_size >= sizeof (CerversToken))) {
		const CerversToken *token = (const CerversToken *) auth_data->auth_data;
		retval = strncmp (token->token, CERVERS_AUTH_TOKEN, CERVERS_AUTH_TOKEN_SIZE) ? 1 : 0;
	}

	return retval;

}

static CerversToken *cervers_token_new (const char *value) {

	CerversToken *token = (CerversToken *) calloc (1, sizeof (CerversToken));
	test_check_ptr (token);

	(void) snprintf (token->token, CERVERS_AUTH_TOKEN_SIZE, "%s", value);

	return token;

}

static void cervers_admin_handler (void *packet_ptr) {

	(void) packet_ptr;

	test_counter_add (&admin_packets);

}

// the admins authenticate with the token of the clients
static void cervers_auth_cerver_start (
	CerversCerver *server, const TestCertificates *certificates,
	const u16 port, const CerverHandlerType handler_type, const u32 early_data
) {

	Cerver *cerver = cervers_echo_cerver_create (server, "tls-auth", port, handler_type);

	test_check_unsigned_eq (cerver_set_auth (cerver, CERVERS_AUTH_MAX_TRIES, cervers_auth_method), 0, NULL);

	test_check_unsigned_eq (cerver_set_admin_enable (cerver), 0, NULL);
	admin_cerver_set_authenticate (cerver->admin, cervers_auth_method);

	Handler *admin_handler = handler_create (cervers_admin_handler);
	handler_set_direct_handle (admin_handler, true);
	admin_cerver_set_app_handlers (cerver->admin, admin_handler, NULL);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_ADMIN_CONNECTED, cervers_count_event, &connected_admins, NULL, false, false
	);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_ON_HOLD_CONNECTED, cervers_count_event, &on_hold_connections, NULL, false, false
	);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_SUCCESS_AUTH, cervers_count_event, &success_auths, NULL, false, false
	);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_FAILED_AUTH, cervers_count_event, &failed_auths, NULL, false, false
	);

	TlsSettings *settings = cervers_server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_early_data (settings, early_data), 0, NULL);
	cervers_cerver_start (server, cerver, settings);

}

static CerversClient cervers_auth_client_create (
	const TestCertificates *certificates, const u16 port, const char *token
) {

	CerversClient client = { NULL, NULL };

	client.client = cervers_client_create (certificates);
	client.connection = cervers_client_connection (client.client, port);

	connection_set_auth_data (client.connection, cervers_token_new (token), sizeof (CerversToken), free, false);

	return client;

}

static void cervers_auth_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	cervers_counters_reset ();

	const u16 port = cervers_port++;

	CerversCerver server;
	cervers_auth_cerver_start (&server, certificates, port, handler_type, 0);

	// the token goes encrypted to the on hold poll, and then the packets to the handler of the cerver
	CerversClient client = cervers_auth_client_create (certificates, port, CERVERS_AUTH_TOKEN);
	cervers_client_start (&client);

	test_check_unsigned_eq (test_wait_counter (&success_auths, 1, TEST_WAIT_SECONDS), 1, "the client did not authenticate");
	cervers_client_check_echoes (&client, CERVERS_PACKETS);
	cervers_client_end (&client);

	// a wrong token is dropped after its only try, its packets are never handled
	const unsigned int handled = __atomic_load_n (&server.packets, __ATOMIC_SEQ_CST);
	CerversClient wrong = cervers_auth_client_create (certificates, port, CERVERS_AUTH_WRONG_TOKEN);
	cervers_client_start (&wrong);

	test_check_unsigned_eq (test_wait_counter (&failed_auths, 1, TEST_WAIT_SECONDS), 1, "the wrong token was accepted");
	cervers_client_end (&wrong);

	test_check_unsigned_eq (__atomic_load_n (&server.packets, __ATOMIC_SEQ_CST), handled, NULL);
	test_check_unsigned_eq (__atomic_load_n (&on_hold_connections, __ATOMIC_SEQ_CST), 2, NULL);
	test_check_unsigned_eq (__atomic_load_n (&success_auths, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_true (cervers_cerver_stats (server.cerver).handshakes >= 2);

	cervers_cerver_stop (&server);

}

static void test_cervers_auth_poll (const TestCertificates *certificates) {

	cervers_auth_check (certificates, CERVER_HANDLER_TYPE_POLL);

}

static void test_cervers_auth_threads (const TestCertificates *certificates) {

	cervers_auth_check (certificates, CERVER_HANDLER_TYPE_THREADS);

}

#pragma endregion

#pragma region listeners

// a listener in clear text and two with their own TLS, their clients at the same time
static void cervers_listeners_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	cervers_counters_reset ();

	CerversCerver server;
	Cerver *cerver = cervers_echo_cerver_create (&server, "tls-listeners", cervers_port++, handler_type);

	test_check_unsigned_eq (cerver_listener_add (cerver, CERVERS_ADDRESS, 0, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_listener_add (cerver, CERVERS_ADDRESS, 0, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (cerver, 1, cervers_server_settings (certificates)), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (cerver, 2, cervers_server_settings (certificates)), 0, NULL);

	cervers_cerver_run (&server, cerver);

	CerversClient plain = cervers_client_connect (NULL, cerver_listener_get_port (cerver, CERVER_LISTENER_MAIN));
	CerversClient first = cervers_client_connect (certificates, cerver_listener_get_port (cerver, 1));
	CerversClient second = cervers_client_connect (certificates, cerver_listener_get_port (cerver, 2));

	cervers_client_check_echoes (&plain, CERVERS_PACKETS);
	cervers_client_check_echoes (&first, CERVERS_PACKETS);
	cervers_client_check_echoes (&second, CERVERS_PACKETS);
	cervers_client_check_echoes (&plain, CERVERS_PACKETS);

	// each handshake was counted in its own listener
	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (cerver, &stats), 1, NULL);
	for (u32 id = 1; id <= 2; id++) {
		test_check_unsigned_eq (cerver_listener_tls_get_stats (cerver, id, &stats), 0, NULL);
		test_check_unsigned_eq (stats.handshakes, 1, NULL);
	}

	cervers_client_end (&second);
	cervers_client_end (&first);
	cervers_client_end (&plain);

	cervers_cerver_stop (&server);

}

static void test_cervers_listeners_poll (const TestCertificates *certificates) {

	cervers_listeners_check (certificates, CERVER_HANDLER_TYPE_POLL);

}

static void test_cervers_listeners_threads (const TestCertificates *certificates) {

	cervers_listeners_check (certificates, CERVER_HANDLER_TYPE_THREADS);

}

#pragma endregion

#pragma region first

static RawTlsOptions cervers_first_options (const TestCertificates *certificates) {

	RawTlsOptions options = CERVER_ZERO_INITIALIZER;
	options.authority = certificates->authority;
	options.server_name = "localhost";
	options.min_version = TLS1_3_VERSION;

	return options;

}

// connects, and the packet leaves in the same write as the end of the handshake; returns the session
static SSL_SESSION *cervers_first_send_packet (
	Packet *packet, unsigned int *handled, const u16 port, const RawTlsOptions *base
) {

	test_check_ptr (packet);
	test_check_unsigned_eq (packet_generate (packet), 0, NULL);

	RawTlsOptions options = *base;
	options.first = packet->packet;
	options.first_size = packet->packet_size;

	const unsigned int expected = __atomic_load_n (handled, __ATOMIC_SEQ_CST) + 1;

	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);
	test_check_int_eq (SSL_session_reused (raw->ssl), options.session ? 1 : 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (handled, expected, TEST_WAIT_SECONDS),
		expected, "the packet that came with the end of the handshake was not handled"
	);

	SSL_SESSION *session = SSL_get1_session (raw->ssl);

	raw_tls_close (raw);
	packet_delete (packet);

	return session;

}

static SSL_SESSION *cervers_first_send (CerversCerver *server, const u16 port, const RawTlsOptions *options) {

	char body[CERVERS_BODY_SIZE];
	cervers_body_fill (body, CERVERS_BODY_SIZE);

	return cervers_first_send_packet (
		packet_create (PACKET_TYPE_APP, CERVERS_REQUEST_ECHO, body, CERVERS_BODY_SIZE),
		&server->packets, port, options
	);

}

// with whole flights and with pieces smaller than the header of a record
static void cervers_first_check_pieces (CerversCerver *server, const u16 port, const RawTlsOptions *base) {

	RawTlsOptions options = *base;
	SSL_SESSION_free (cervers_first_send (server, port, &options));

	options.piece_size = CERVERS_PIECE_SIZE;
	SSL_SESSION_free (cervers_first_send (server, port, &options));

}

static void cervers_first_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	const u16 port = cervers_port++;

	CerversCerver server;
	Cerver *cerver = cervers_echo_cerver_create (&server, "tls-first", port, handler_type);

	// the certificate of the client adds records to its last flight
	TlsSettings *settings = cervers_server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_OPTIONAL);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (CERVERS_PIECES_TIMEOUT));
	cervers_cerver_start (&server, cerver, settings);

	RawTlsOptions options = cervers_first_options (certificates);
	cervers_first_check_pieces (&server, port, &options);

	options.client_chain = certificates->client_chain;
	options.client_key = certificates->client_key;
	cervers_first_check_pieces (&server, port, &options);

	// in TLS 1.2 the client sends the last flight only when it resumes a session
	options.client_chain = NULL;
	options.client_key = NULL;
	options.min_version = TLS1_2_VERSION;
	options.max_version = TLS1_2_VERSION;
	SSL_SESSION *session = cervers_first_send (&server, port, &options);
	options.session = session;
	cervers_first_check_pieces (&server, port, &options);
	SSL_SESSION_free (session);

	cervers_cerver_stop (&server);

}

static void test_cervers_first_poll (const TestCertificates *certificates) {

	cervers_first_check (certificates, CERVER_HANDLER_TYPE_POLL);

}

static void test_cervers_first_threads (const TestCertificates *certificates) {

	cervers_first_check (certificates, CERVER_HANDLER_TYPE_THREADS);

}

// the port of the cerver is in clear text, the one of its listener has its own TLS
static void test_cervers_first_listener (const TestCertificates *certificates) {

	CerversCerver server;
	Cerver *cerver = cervers_echo_cerver_create (
		&server, "tls-first-listener", cervers_port++, CERVER_HANDLER_TYPE_POLL
	);

	u32 listener_id = 0;
	test_check_unsigned_eq (cerver_listener_add (cerver, CERVERS_ADDRESS, 0, &listener_id), 0, NULL);

	TlsSettings *settings = cervers_server_settings (certificates);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (CERVERS_PIECES_TIMEOUT));
	test_check_unsigned_eq (cerver_listener_set_tls (cerver, listener_id, settings), 0, NULL);

	cervers_cerver_run (&server, cerver);

	const RawTlsOptions options = cervers_first_options (certificates);
	cervers_first_check_pieces (&server, cerver_listener_get_port (cerver, listener_id), &options);

	cervers_cerver_stop (&server);

}

// the credentials are the packet that comes with the end of the handshake
static void cervers_first_auth_send (
	const TestCertificates *certificates, const u16 port, const AuthPacketType type, unsigned int *authenticated
) {

	CerversToken *token = cervers_token_new (CERVERS_AUTH_TOKEN);
	Packet *packet = packet_create (PACKET_TYPE_AUTH, type, token, sizeof (CerversToken));

	RawTlsOptions options = cervers_first_options (certificates);
	SSL_SESSION_free (cervers_first_send_packet (packet, authenticated, port, &options));

	free (token);

}

// the on hold poll takes the connection after its handshake with any handler, the ones of the admins too
static void cervers_first_auth_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	cervers_counters_reset ();

	const u16 port = cervers_port++;

	CerversCerver server;
	cervers_auth_cerver_start (&server, certificates, port, handler_type, 0);

	cervers_first_auth_send (certificates, port, AUTH_PACKET_TYPE_CLIENT_AUTH, &success_auths);
	cervers_first_auth_send (certificates, port, AUTH_PACKET_TYPE_ADMIN_AUTH, &connected_admins);

	cervers_cerver_stop (&server);

}

static void test_cervers_first_auth (const TestCertificates *certificates) {

	cervers_first_auth_check (certificates, CERVER_HANDLER_TYPE_POLL);
	cervers_first_auth_check (certificates, CERVER_HANDLER_TYPE_THREADS);

}

// the credentials and the packets that follow them, returns their size
static size_t cervers_first_packets_create (char *first, const AuthPacketType type) {

	CerversToken *token = cervers_token_new (CERVERS_AUTH_TOKEN);

	Packet *packets[CERVERS_FIRST_PACKETS + 1] = { NULL };
	packets[0] = packet_create (PACKET_TYPE_AUTH, type, token, sizeof (CerversToken));

	char body[CERVERS_BODY_SIZE];
	cervers_body_fill (body, CERVERS_BODY_SIZE);
	for (unsigned int i = 1; i <= CERVERS_FIRST_PACKETS; i++) {
		packets[i] = packet_create (PACKET_TYPE_APP, CERVERS_REQUEST_COUNT, body, CERVERS_BODY_SIZE);
	}

	size_t first_size = 0;
	for (unsigned int i = 0; i <= CERVERS_FIRST_PACKETS; i++) {
		test_check_ptr (packets[i]);
		test_check_unsigned_eq (packet_generate (packets[i]), 0, NULL);
		test_check_true (first_size + packets[i]->packet_size <= CERVERS_FIRST_SIZE);

		(void) memcpy (first + first_size, packets[i]->packet, packets[i]->packet_size);
		first_size += packets[i]->packet_size;

		packet_delete (packets[i]);
	}

	free (token);

	return first_size;

}

static RawTls *cervers_first_packets_connect (const u16 port, const RawTlsOptions *options, unsigned int *handled) {

	const unsigned int expected = __atomic_load_n (handled, __ATOMIC_SEQ_CST) + CERVERS_FIRST_PACKETS;

	RawTls *raw = raw_tls_connect (port, options);
	test_check_true (raw->connected);
	test_check_unsigned_eq (
		test_wait_counter (handled, expected, TEST_WAIT_SECONDS),
		expected, "the packets that came with the credentials were not handled"
	);

	return raw;

}

// the credentials and the packets that follow them are in the same record: the on hold thread takes only
// the first ones, and nothing else arrives to wake up the poll of the others
static void cervers_first_packets_send (
	const TestCertificates *certificates, const u16 port, const AuthPacketType type, unsigned int *handled
) {

	char first[CERVERS_FIRST_SIZE];

	RawTlsOptions options = cervers_first_options (certificates);
	options.first = first;
	options.first_size = cervers_first_packets_create (first, type);

	raw_tls_close (cervers_first_packets_connect (port, &options, handled));

}

static void cervers_first_packets_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	cervers_counters_reset ();

	const u16 port = cervers_port++;

	CerversCerver server;
	cervers_auth_cerver_start (&server, certificates, port, handler_type, 0);

	cervers_first_packets_send (certificates, port, AUTH_PACKET_TYPE_CLIENT_AUTH, &server.packets);
	test_check_unsigned_eq (__atomic_load_n (&success_auths, __ATOMIC_SEQ_CST), 1, NULL);

	cervers_first_packets_send (certificates, port, AUTH_PACKET_TYPE_ADMIN_AUTH, &admin_packets);
	test_check_unsigned_eq (__atomic_load_n (&connected_admins, __ATOMIC_SEQ_CST), 1, NULL);

	cervers_cerver_stop (&server);

}

static void test_cervers_first_packets (const TestCertificates *certificates) {

	cervers_first_packets_check (certificates, CERVER_HANDLER_TYPE_POLL);
	cervers_first_packets_check (certificates, CERVER_HANDLER_TYPE_THREADS);

}

// the packet already came with the handshake: it has this time to be handled where it must not
static void *cervers_connected_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	const CerversCerver *server = (const CerversCerver *) event_data->action_args;
	__atomic_store_n (&early_packets, test_wait_counter (&server->packets, 1, CERVERS_EARLY_SECONDS), __ATOMIC_SEQ_CST);

	connected_connections = event_data->client->connections->size;
	connected_client = (Client *) event_data->client;
	connected_connection = (Connection *) event_data->connection;
	test_counter_add (&connected_clients);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void cervers_connected_start (
	CerversCerver *server, const TestCertificates *certificates, const u16 port, const CerverHandlerType handler_type
) {

	cervers_counters_reset ();

	Cerver *cerver = cervers_echo_cerver_create (server, "tls-connected", port, handler_type);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED, cervers_connected_event, server, NULL, false, false
	), 0, NULL);

	cervers_cerver_start (server, cerver, cervers_server_settings (certificates));

}

// the handshakes run out of the thread of the poll: nothing is received from a client before its event ends
static void cervers_connected_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	const u16 port = cervers_port++;

	CerversCerver server;
	cervers_connected_start (&server, certificates, port, handler_type);

	const RawTlsOptions options = cervers_first_options (certificates);
	SSL_SESSION_free (cervers_first_send (&server, port, &options));

	test_check_unsigned_eq (__atomic_load_n (&connected_clients, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (
		__atomic_load_n (&early_packets, __ATOMIC_SEQ_CST), 0, "a packet was handled before the event of its client"
	);

	cervers_cerver_stop (&server);

}

// the client that left before its event ended is still whole for the event, and it is removed after it
static void cervers_connected_gone_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	const u16 port = cervers_port++;

	CerversCerver server;
	cervers_connected_start (&server, certificates, port, handler_type);

	const RawTlsOptions options = cervers_first_options (certificates);
	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);
	raw_tls_close (raw);

	test_check_unsigned_eq (test_wait_counter (&connected_clients, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (connected_connections, 1, "the connection left its client before the event ended");

	cervers_cerver_stop (&server);

}

static void test_cervers_connected (const TestCertificates *certificates) {

	cervers_connected_check (certificates, CERVER_HANDLER_TYPE_POLL);
	cervers_connected_check (certificates, CERVER_HANDLER_TYPE_THREADS);

	cervers_connected_gone_check (certificates, CERVER_HANDLER_TYPE_POLL);
	cervers_connected_gone_check (certificates, CERVER_HANDLER_TYPE_THREADS);

}

// reads to the end of the connection, returns whether it came with its close_notify
static bool cervers_reads_close (const RawTls *raw) {

	char buffer[CERVERS_BODY_SIZE];
	int received = 0;
	do {
		received = SSL_read (raw->ssl, buffer, sizeof (buffer));
	} while (received > 0);

	return (SSL_get_error (raw->ssl, received) == SSL_ERROR_ZERO_RETURN);

}

// the application takes the first connection in its event, that runs in a thread of the handshakes, and deletes it
static void *cervers_take_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	if (!__atomic_load_n (&connected_clients, __ATOMIC_SEQ_CST)) {
		Connection *connection = (Connection *) event_data->connection;
		test_check_unsigned_eq (client_connection_remove ((Client *) event_data->client, connection), 0, NULL);
		connection_delete (connection);
	}

	test_counter_add (&connected_clients);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void cervers_taken_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	const u16 port = cervers_port++;

	cervers_counters_reset ();

	CerversCerver server;
	Cerver *cerver = cervers_echo_cerver_create (&server, "tls-taken", port, handler_type);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED, cervers_take_event, NULL, NULL, false, false
	), 0, NULL);
	cervers_cerver_start (&server, cerver, cervers_server_settings (certificates));

	const RawTlsOptions options = cervers_first_options (certificates);
	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);
	(void) cervers_reads_close (raw);
	raw_tls_close (raw);
	test_check_unsigned_eq (test_wait_counter (&connected_clients, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the next connection stays in its client, also when the handler of its packet asks for it
	CerversClient client = cervers_client_connect (certificates, port);
	cervers_client_check_echoes (&client, 1);

	const unsigned int expected = __atomic_load_n (&server.packets, __ATOMIC_SEQ_CST) + 1;
	Packet *packet = packet_create_request (PACKET_TYPE_APP, CERVERS_REQUEST_TAKE);
	test_check_ptr (packet);
	packet_set_network_values (packet, NULL, client.client, client.connection, NULL);
	test_check_unsigned_eq (packet_send (packet, 0, NULL, false), 0, NULL);
	packet_delete (packet);
	test_check_unsigned_eq (test_wait_counter (&server.packets, expected, TEST_WAIT_SECONDS), expected, NULL);

	cervers_client_check_echoes (&client, 1);
	cervers_client_end (&client);

	cervers_cerver_stop (&server);

}

static void test_cervers_taken (const TestCertificates *certificates) {

	cervers_taken_check (certificates, CERVER_HANDLER_TYPE_POLL);
	cervers_taken_check (certificates, CERVER_HANDLER_TYPE_THREADS);

}

// the application ends its connection in the event, that goes on until another client was served
static void *cervers_leave_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	const bool first = (__atomic_add_fetch (&connected_clients, 1, __ATOMIC_SEQ_CST) == 1);
	if (first) {
		Client *client = (Client *) event_data->client;
		Connection *connection = (Connection *) event_data->connection;

		if (*((const bool *) event_data->action_args)) {
			test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
		}

		else {
			test_check_unsigned_eq (client_connection_remove (client, connection), 0, NULL);
			connection_delete (connection);
		}

		test_check_unsigned_eq (test_wait_counter (&left_released, 1, TEST_WAIT_SECONDS), 1, NULL);
	}

	cerver_event_data_delete (event_data);

	return NULL;

}

// the fd of a connection that ended in its event is of the next one, also while the event runs
static void cervers_left_check (const TestCertificates *certificates, const CerverHandlerType handler_type, bool stops) {

	const u16 port = cervers_port++;

	cervers_counters_reset ();
	__atomic_store_n (&left_released, 0, __ATOMIC_SEQ_CST);

	CerversCerver server;
	Cerver *cerver = cervers_echo_cerver_create (&server, "tls-left", port, handler_type);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED, cervers_leave_event, &stops, NULL, false, false
	), 0, NULL);
	cervers_cerver_start (&server, cerver, cervers_server_settings (certificates));

	const RawTlsOptions options = cervers_first_options (certificates);
	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);
	(void) cervers_reads_close (raw);
	raw_tls_close (raw);

	CerversClient client = cervers_client_connect (certificates, port);
	cervers_client_check_echoes (&client, 1);

	test_counter_add (&left_released);

	cervers_client_check_echoes (&client, 1);
	cervers_client_end (&client);

	cervers_cerver_stop (&server);

}

static void test_cervers_left (const TestCertificates *certificates) {

	for (unsigned int stops = 0; stops < 2; stops++) {
		cervers_left_check (certificates, CERVER_HANDLER_TYPE_POLL, (stops == 1));
		cervers_left_check (certificates, CERVER_HANDLER_TYPE_THREADS, (stops == 1));
	}

}

// returns whether the end of a connection that another thread ends came with its close_notify
static bool cervers_ended_try (
	const TestCertificates *certificates, const CerverHandlerType handler_type, const bool drop
) {

	const u16 port = cervers_port++;

	CerversCerver server;
	cervers_connected_start (&server, certificates, port, handler_type);

	const RawTlsOptions options = cervers_first_options (certificates);
	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);
	test_check_unsigned_eq (test_wait_counter (&connected_clients, 1, TEST_WAIT_SECONDS), 1, NULL);

	if (drop) client_drop (server.cerver, connected_client);
	else connection_end (connected_connection);

	const bool closed = cervers_reads_close (raw);

	raw_tls_close (raw);
	cervers_cerver_stop (&server);

	return closed;

}

static void cervers_ended_check (
	const TestCertificates *certificates, const CerverHandlerType handler_type, const bool drop
) {

	bool closed = false;
	for (unsigned int i = 0; (i < CERVERS_ENDED_TRIES) && !closed; i++) {
		closed = cervers_ended_try (certificates, handler_type, drop);
	}

	test_check (closed, "the end of the connection had no close_notify");

}

static void *cervers_end_thread (void *connection_ptr) {

	connection_end ((Connection *) connection_ptr);

	return NULL;

}

// a thread that sends keeps the session of the connection: its end is asked for without waiting for it
static void cervers_ended_busy_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	const u16 port = cervers_port++;

	CerversCerver server;
	cervers_connected_start (&server, certificates, port, handler_type);

	const RawTlsOptions options = cervers_first_options (certificates);
	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);
	test_check_unsigned_eq (test_wait_counter (&connected_clients, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the thread that receives from the connection waits for the mutex too, so nobody releases it meanwhile
	Socket *socket = socket_reference (connected_connection->socket);
	(void) pthread_mutex_lock (&socket->tls->mutex);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, cervers_end_thread, connected_connection), 0, NULL);
	cervers_join (thread);

	(void) pthread_mutex_unlock (&socket->tls->mutex);
	socket_delete (socket);

	(void) cervers_reads_close (raw);

	raw_tls_close (raw);
	cervers_cerver_stop (&server);

}

static void test_cervers_ended (const TestCertificates *certificates) {

	cervers_ended_check (certificates, CERVER_HANDLER_TYPE_POLL, false);
	cervers_ended_check (certificates, CERVER_HANDLER_TYPE_POLL, true);
	cervers_ended_check (certificates, CERVER_HANDLER_TYPE_THREADS, false);
	cervers_ended_check (certificates, CERVER_HANDLER_TYPE_THREADS, true);

	cervers_ended_busy_check (certificates, CERVER_HANDLER_TYPE_POLL);
	cervers_ended_busy_check (certificates, CERVER_HANDLER_TYPE_THREADS);

}

// the credentials and their packets are read by the handshake, the poll of the connections on hold never reports them
static void cervers_early_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	cervers_counters_reset ();

	const u16 port = cervers_port++;

	CerversCerver server;
	cervers_auth_cerver_start (&server, certificates, port, handler_type, TLS_EARLY_DATA_MAX_SIZE);

	// the ticket comes before the info packet
	RawTlsOptions options = cervers_first_options (certificates);
	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);
	char info[CERVERS_BODY_SIZE];
	test_check_int_gt (SSL_read (raw->ssl, info, sizeof (info)), 0);
	SSL_SESSION *session = SSL_get1_session (raw->ssl);
	raw_tls_close (raw);

	char early[CERVERS_FIRST_SIZE];
	options.session = session;
	options.early_data = early;
	options.early_size = cervers_first_packets_create (early, AUTH_PACKET_TYPE_CLIENT_AUTH);

	raw = cervers_first_packets_connect (port, &options, &server.packets);
	test_check_true (raw->early_accepted);
	raw_tls_close (raw);

	SSL_SESSION_free (session);
	cervers_cerver_stop (&server);

}

static void test_cervers_early (const TestCertificates *certificates) {

	cervers_early_check (certificates, CERVER_HANDLER_TYPE_POLL);
	cervers_early_check (certificates, CERVER_HANDLER_TYPE_THREADS);

}

typedef struct CerversFlood {

	const RawTls *raw;
	BIO *records;
	size_t sent;
	bool succeeded;

} CerversFlood;

static void *cervers_flood_thread (void *flood_ptr) {

	CerversFlood *flood = (CerversFlood *) flood_ptr;

	char *bytes = NULL;
	const size_t size = (size_t) BIO_get_mem_data (flood->records, &bytes);

	bool sending = true;
	while (sending && (flood->sent < size)) {
		const ssize_t sent = send (flood->raw->fd, bytes + flood->sent, size - flood->sent, 0);
		if (sent > 0) (void) __atomic_add_fetch (&flood->sent, (size_t) sent, __ATOMIC_SEQ_CST);
		else sending = false;
	}

	flood->succeeded = (flood->sent == size);

	return NULL;

}

// one thread polls every client: the packet of another one is handled before the packet whose bytes come between
// records without data
static void test_cervers_flood (const TestCertificates *certificates) {

	const u16 port = cervers_port++;

	CerversCerver server;
	Cerver *cerver = cervers_echo_cerver_create (&server, "tls-flood", port, CERVER_HANDLER_TYPE_POLL);
	cervers_cerver_start (&server, cerver, cervers_server_settings (certificates));

	CerversClient client = cervers_client_connect (certificates, port);

	const RawTlsOptions options = cervers_first_options (certificates);
	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);

	BIO *records = BIO_new (BIO_s_mem ());
	test_check_ptr (records);
	SSL_set0_wbio (raw->ssl, records);

	char body[CERVERS_BODY_SIZE];
	cervers_body_fill (body, CERVERS_BODY_SIZE);
	Packet *packet = packet_create (PACKET_TYPE_APP, CERVERS_REQUEST_ECHO, body, CERVERS_BODY_SIZE);
	test_check_ptr (packet);
	test_check_unsigned_eq (packet_generate (packet), 0, NULL);

	const unsigned int n_records = tls_test_flood_records (test_time_scale ());
	const size_t share = (n_records / packet->packet_size) + 1;
	const size_t every = (share < TLS_CONTROL_MESSAGES_MAX) ? share : TLS_CONTROL_MESSAGES_MAX;
	for (size_t index = 0; index < packet->packet_size; index++) {
		for (size_t record = 0; record < every; record++) {
			test_check_int_eq (SSL_key_update (raw->ssl, SSL_KEY_UPDATE_NOT_REQUESTED), 1, NULL);
			test_check_int_eq (SSL_do_handshake (raw->ssl), 1, NULL);
		}

		size_t written = 0;
		test_check_int_eq (SSL_write_ex (raw->ssl, (const char *) packet->packet + index, 1, &written), 1, NULL);
	}

	CerversFlood flood = { raw, records, 0, false };
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, cervers_flood_thread, &flood), 0, NULL);

	// its first bytes are already in the cerver
	const double limit = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while ((__atomic_load_n (&flood.sent, __ATOMIC_SEQ_CST) < CERVERS_FLOOD_STARTED) && (test_wait_now () < limit)) {
		(void) usleep (1 << 10);
	}
	test_check_true (__atomic_load_n (&flood.sent, __ATOMIC_SEQ_CST) >= CERVERS_FLOOD_STARTED);

	cervers_client_check_echoes (&client, 1);
	if (!tls_test_under_valgrind ()) test_check_unsigned_eq (__atomic_load_n (&server.packets, __ATOMIC_SEQ_CST), 1, NULL);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_true (flood.succeeded);
	test_check_unsigned_eq (test_wait_counter (&server.packets, 2, TEST_WAIT_SECONDS * test_time_scale ()), 2, NULL);

	packet_delete (packet);
	raw_tls_close (raw);
	cervers_client_end (&client);
	cervers_cerver_stop (&server);

}

// what is not a handshake is refused with its reason, and a silent client only takes the time of a handshake
static void cervers_refused_check (const TestCertificates *certificates, const CerverHandlerType handler_type) {

	static const u8 long_record[] = { 0x16, 0x03, 0x01, 0xff, 0xff, 0x01, 0x00 };
	static const u8 half_header[] = { 0x16, 0x03 };
	static const u8 half_body[] = { 0x16, 0x03, 0x01, 0x02, 0x00, 0x01, 0x00 };
	static const char plain[] = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";

	const u16 port = cervers_port++;

	CerversCerver server;
	Cerver *cerver = cervers_echo_cerver_create (&server, "tls-refused", port, handler_type);
	TlsSettings *settings = cervers_server_settings (certificates);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (CERVERS_SHORT_TIMEOUT));
	cervers_cerver_start (&server, cerver, settings);

	test_check_true (raw_tls_is_refused (port, long_record, sizeof (long_record), false));
	test_check_true (raw_tls_is_refused (port, plain, sizeof (plain) - 1, false));
	test_check_true (raw_tls_is_refused (port, half_header, sizeof (half_header), true));
	test_check_true (raw_tls_is_refused (port, half_body, sizeof (half_body), true));

	const TlsStats stats = cervers_cerver_stats (cerver);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_PROTOCOL], 2, NULL);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_CLOSED], 2, NULL);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_TIMEOUT], 0, NULL);

	test_check_true (raw_tls_is_refused (port, half_header, sizeof (half_header), false));
	test_check_true (raw_tls_is_refused (port, half_body, sizeof (half_body), false));
	test_check_unsigned_eq ((unsigned int) cervers_cerver_stats (cerver).failures[TLS_FAILURE_TIMEOUT], 2, NULL);

	RawTlsOptions options = cervers_first_options (certificates);
	SSL_SESSION_free (cervers_first_send (&server, port, &options));

	cervers_cerver_stop (&server);

}

static void test_cervers_refused (const TestCertificates *certificates) {

	cervers_refused_check (certificates, CERVER_HANDLER_TYPE_THREADS);
	cervers_refused_check (certificates, CERVER_HANDLER_TYPE_POLL);

}

#pragma endregion

typedef struct CerversSlowReader {

	RawTls *raw;
	char *data;
	size_t expected;
	size_t received;

} CerversSlowReader;

static void *cervers_slow_thread (void *reader_ptr) {

	CerversSlowReader *reader = (CerversSlowReader *) reader_ptr;

	bool reading = true;
	while (reading && (reader->received < reader->expected)) {
		(void) usleep (CERVERS_SLOW_PAUSE);

		const size_t left = reader->expected - reader->received;
		const int result = SSL_read (
			reader->raw->ssl, reader->data + reader->received,
			(int) ((left < CERVERS_SLOW_READ) ? left : CERVERS_SLOW_READ)
		);

		reading = (result > 0);
		if (reading) reader->received += (size_t) result;
	}

	return NULL;

}

// a piece of the file that is lost or sent twice changes what comes after it: each block is different
static char cervers_slow_byte (const size_t index) {

	return cervers_byte (index + (index / CERVERS_SLOW_BLOCK), 0);

}

static void cervers_slow_file_create (const char *filename) {

	FILE *file = fopen (filename, "wb");
	test_check_ptr (file);

	for (size_t index = 0; index < CERVERS_SLOW_FILE_SIZE; index++) (void) fputc (cervers_slow_byte (index), file);

	(void) fclose (file);

}

static void cervers_slow_received_check (const CerversSlowReader *reader) {

	size_t same = 0;
	while (
		(same < reader->received) && (same < CERVERS_SLOW_FILE_SIZE)
		&& (reader->data[same] == cervers_slow_byte (same))
	) {
		same += 1;
	}

	test_check_unsigned_eq (same, CERVERS_SLOW_FILE_SIZE, "the file of a slow client has other bytes");
	test_check_unsigned_eq (reader->received, reader->expected, NULL);
	test_check (!memcmp (reader->data + CERVERS_SLOW_FILE_SIZE, CERVERS_SLOW_END, strlen (CERVERS_SLOW_END)), NULL);

}

// a client that already read the first packet of the cerver, with small buffers in both sides
// returns the socket of its connection, the caller releases it
static Socket *cervers_slow_connect (
	CerversCerver *server, const TestCertificates *certificates, const bool ktls, RawTls **raw
) {

	const u16 port = cervers_port++;

	cervers_counters_reset ();

	Cerver *cerver = cervers_echo_cerver_create (server, "tls-slow", port, CERVER_HANDLER_TYPE_THREADS);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED, cervers_connected_event, server, NULL, false, false
	), 0, NULL);

	TlsSettings *settings = cervers_server_settings (certificates);
	tls_settings_set_ktls (settings, ktls);
	cervers_cerver_start (server, cerver, settings);

	// a small window: what the client reads reaches the cerver soon
	const int size = CERVERS_SLOW_BUFFER;
	RawTlsOptions options = cervers_first_options (certificates);
	options.receive_buffer = size;

	*raw = raw_tls_connect (port, &options);
	test_check_true ((*raw)->connected);

	char info[CERVERS_BODY_SIZE];
	test_check_int_gt (SSL_read ((*raw)->ssl, info, sizeof (info)), 0);
	test_check_unsigned_eq (test_wait_counter (&connected_clients, 1, TEST_WAIT_SECONDS), 1, NULL);

	Socket *socket = socket_reference (connected_connection->socket);
	test_check_int_eq (setsockopt (socket->sock_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (size)), 0, NULL);

	return socket;

}

// with a limit for the clients that do not read, one that reads slowly gets the same file, and what is sent after it
static void cervers_slow_check (const TestCertificates *certificates, const bool ktls) {

	CerversCerver server;
	RawTls *raw = NULL;
	Socket *socket = cervers_slow_connect (&server, certificates, ktls, &raw);

	char path[CERVERS_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "%s/%s", folders.send, CERVERS_SLOW_NAME);
	cervers_slow_file_create (path);
	const int file_fd = open (path, O_RDONLY);
	test_check (file_fd >= 0, NULL);

	CerversSlowReader reader = { raw, NULL, CERVERS_SLOW_FILE_SIZE + strlen (CERVERS_SLOW_END), 0 };
	reader.data = (char *) calloc (1, reader.expected);
	test_check_ptr (reader.data);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, cervers_slow_thread, &reader), 0, NULL);

	(void) pthread_mutex_lock (socket->write_mutex);
	socket_send_set_limit (CERVERS_SLOW_LIMIT);

	size_t sent = 0;
	int error = 0;
	const u8 result = socket_send_file (
		socket, file_fd, CERVERS_SLOW_FILE_SIZE, CERVERS_SLOW_TIMEOUT, &sent, &error
	);

	socket_send_set_limit (0);

	const u8 end_result = socket_send_buffer (
		socket, CERVERS_SLOW_END, strlen (CERVERS_SLOW_END), 0, CERVERS_SLOW_TIMEOUT, NULL, NULL
	);
	(void) pthread_mutex_unlock (socket->write_mutex);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	cervers_slow_received_check (&reader);
	test_check_unsigned_eq (result, 0, "a client that reads lost its file");
	test_check_unsigned_eq (sent, CERVERS_SLOW_FILE_SIZE, NULL);
	test_check_int_eq (error, 0, NULL);
	test_check_unsigned_eq (end_result, 0, NULL);

	if (ktls && test_ktls_check ("a file for a slow client")) {
		test_check_true (cervers_cerver_stats (server.cerver).ktls_send > 0);
	}

	free (reader.data);
	(void) close (file_fd);
	(void) unlink (path);

	socket_delete (socket);
	raw_tls_close (raw);
	cervers_cerver_stop (&server);

}

// the stop of a cerver ends the sends of its poll to a client that does not read, before their deadline
static void cervers_stopped_check (const TestCertificates *certificates, const bool ktls) {

	CerversCerver server;
	RawTls *raw = NULL;
	Socket *socket = cervers_slow_connect (&server, certificates, ktls, &raw);

	char *data = (char *) calloc (1, CERVERS_STOPPED_SIZE);
	test_check_ptr (data);

	const bool stopped = true;
	(void) pthread_mutex_lock (socket->write_mutex);
	socket_send_set_stop (&stopped, CERVERS_STOPPED_TIMEOUT);

	const double start = test_wait_now ();

	int error = 0;
	const u8 result = socket_send_buffer (
		socket, data, CERVERS_STOPPED_SIZE, 0, CERVERS_SLOW_TIMEOUT, NULL, &error
	);
	const double elapsed = test_wait_now () - start;

	socket_send_set_stop (NULL, 0);
	(void) pthread_mutex_unlock (socket->write_mutex);

	test_check_unsigned_eq (result, 1, NULL);
	test_check_int_eq (error, EAGAIN, NULL);
	test_check (elapsed < (double) (CERVERS_SLOW_TIMEOUT / 2), "the stop did not end the send");

	free (data);

	socket_delete (socket);
	raw_tls_close (raw);
	cervers_cerver_stop (&server);

}

static void test_cervers_slow (const TestCertificates *certificates) {

	cervers_slow_check (certificates, false);
	cervers_slow_check (certificates, true);

	cervers_stopped_check (certificates, false);
	cervers_stopped_check (certificates, true);

}

void tls_tests_cervers (const TestCertificates *certificates) {

	(void) printf ("Testing TLS cervers...\n");

	cervers_folders_create ();

	(void) printf ("\ttest_cervers_files_poll\n");
	test_cervers_files_poll (certificates);
	(void) printf ("\ttest_cervers_files_threads\n");
	test_cervers_files_threads (certificates);

	(void) printf ("\ttest_cervers_slow\n");
	test_cervers_slow (certificates);

	(void) printf ("\ttest_cervers_first_threads\n");
	test_cervers_first_threads (certificates);
	(void) printf ("\ttest_cervers_first_poll\n");
	test_cervers_first_poll (certificates);

	(void) printf ("\ttest_cervers_first_listener\n");
	test_cervers_first_listener (certificates);
	(void) printf ("\ttest_cervers_first_auth\n");
	test_cervers_first_auth (certificates);
	(void) printf ("\ttest_cervers_first_packets\n");
	test_cervers_first_packets (certificates);
	(void) printf ("\ttest_cervers_early\n");
	test_cervers_early (certificates);
	(void) printf ("\ttest_cervers_connected\n");
	test_cervers_connected (certificates);
	(void) printf ("\ttest_cervers_taken\n");
	test_cervers_taken (certificates);
	(void) printf ("\ttest_cervers_left\n");
	test_cervers_left (certificates);
	(void) printf ("\ttest_cervers_ended\n");
	test_cervers_ended (certificates);
	(void) printf ("\ttest_cervers_refused\n");
	test_cervers_refused (certificates);

	(void) printf ("\ttest_cervers_flood\n");
	test_cervers_flood (certificates);

	(void) printf ("\ttest_cervers_balancer\n");
	test_cervers_balancer (certificates);
	test_cervers_balancer_reconnect (certificates);

	(void) printf ("\ttest_cervers_auth_poll\n");
	test_cervers_auth_poll (certificates);
	(void) printf ("\ttest_cervers_auth_threads\n");
	test_cervers_auth_threads (certificates);

	(void) printf ("\ttest_cervers_listeners_poll\n");
	test_cervers_listeners_poll (certificates);
	(void) printf ("\ttest_cervers_listeners_threads\n");
	test_cervers_listeners_threads (certificates);

	cervers_folders_delete ();

	(void) printf ("Done!\n");

}
