#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <netinet/in.h>
#include <sys/socket.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include "../test.h"
#include "datagram.h"
#include "quic.h"
#include "side.h"

#define ENDPOINT_TEST_LOOP				2
#define ENDPOINT_TEST_LOOPS				4
#define ENDPOINT_TEST_CLIENTS			20
#define ENDPOINT_TEST_HOST				0x0a000100
#define ENDPOINT_TEST_SERVER			0x0a000001
#define ENDPOINT_TEST_SECOND			((u64) 1000000)
#define ENDPOINT_TEST_ROUNDS			2000
#define ENDPOINT_TEST_IDLE				((u64) 5000000)
#define ENDPOINT_TEST_STEP				((u64) 10000)

// the clients of an address that wait at once, more than its part of the turns
#define ENDPOINT_TEST_CLIENTS_SITE				100

#define ENDPOINT_TEST_HANDSHAKE_TYPE	0x20
#define ENDPOINT_TEST_LONG				0xc0

static CryptoTlsContext *endpoint_server_context = NULL;
static CryptoTlsContext *endpoint_client_context = NULL;

typedef struct EndpointClient {

	QuicConnection *connection;
	struct sockaddr_storage address;
	QuicStream *stream;
	size_t received;

} EndpointClient;

typedef struct EndpointTest {

	QuicEndpoint *endpoint;
	QuicSecrets secrets;
	u64 now;

	// what the owner was told
	unsigned int opened;
	unsigned int closed;
	u64 error;
	// the handshakes that did not end, the ones whose time ended, and the state of the last one
	unsigned int failed;
	unsigned int late;
	QuicConnectionState failed_state;
	bool refuses;
	// the bytes that each stream answers
	size_t answer;

	// the last datagram that the server sent, and how many
	u8 last[QUIC_DATAGRAM_SIZE_MIN];
	size_t last_length;
	struct sockaddr_storage last_peer;
	unsigned int sent;
	// the most that go together to one client while another one waits
	unsigned int together;
	unsigned int longest;

} EndpointTest;

typedef struct EndpointWork {

	EndpointTest *test;
	QuicStream *stream;
	size_t left;

} EndpointWork;

// the clients have addresses of version 6: each host is a network, and each port also another address of it
static bool endpoint_six = false;

static struct sockaddr_storage endpoint_address_6 (const u32 host, const u16 port) {

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	const u32 network = htonl (host);
	struct sockaddr_in6 *six = (struct sockaddr_in6 *) &address;
	six->sin6_family = AF_INET6;
	six->sin6_port = htons (port);
	six->sin6_addr.s6_addr[0] = 0x20;
	six->sin6_addr.s6_addr[1] = 0x01;
	(void) memcpy (six->sin6_addr.s6_addr + 4, &network, sizeof (network));
	(void) memcpy (six->sin6_addr.s6_addr + 14, &six->sin6_port, sizeof (six->sin6_port));

	return address;

}

static struct sockaddr_storage endpoint_address (const u32 host, const u16 port) {

	if (endpoint_six) return endpoint_address_6 (host, port);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	struct sockaddr_in *four = (struct sockaddr_in *) &address;
	four->sin_family = AF_INET;
	four->sin_addr.s_addr = htonl (host);
	four->sin_port = htons (port);

	return address;

}

#pragma region owner

static void *endpoint_opened (void *owner, QuicConnection *connection) {

	(void) connection;

	EndpointTest *test = (EndpointTest *) owner;
	EndpointWork *work = NULL;

	if (!test->refuses) {
		work = (EndpointWork *) calloc (1, sizeof (EndpointWork));
		test_check_ptr (work);
		work->test = test;
		work->left = test->answer;
		test->opened += 1;
	}

	return work;

}

static void endpoint_failed (void *owner, const QuicConnection *connection, const bool late) {

	EndpointTest *test = (EndpointTest *) owner;
	test->failed += 1;
	if (late) test->late += 1;
	test->failed_state = connection->state;

}

static void endpoint_write (EndpointWork *work) {

	u8 bytes[4096];
	(void) memset (bytes, 0x5a, sizeof (bytes));

	size_t taken = 1;
	while (work->stream && work->left && taken) {
		const size_t length = (work->left < sizeof (bytes)) ? work->left : sizeof (bytes);
		taken = quic_stream_write (work->stream, bytes, length, length == work->left);
		work->left -= taken;
	}

}

static void endpoint_readable (void *owner, QuicConnection *connection) {

	EndpointWork *work = (EndpointWork *) owner;
	if (!work->stream) work->stream = quic_streams_accept (&connection->streams);

	const u8 *data = NULL;
	size_t ready = 0;
	while (work->stream && (ready = quic_stream_peek (work->stream, &data))) quic_stream_read (work->stream, ready);

	endpoint_write (work);

}

static void endpoint_writable (void *owner, QuicConnection *connection) {

	(void) connection;
	endpoint_write ((EndpointWork *) owner);

}

static void endpoint_closed (void *owner, const u64 error, const bool application) {

	(void) application;

	EndpointWork *work = (EndpointWork *) owner;
	work->test->closed += 1;
	work->test->error = error;
	free (work);

}

#pragma endregion

#pragma region base

static void endpoint_create (EndpointTest *test, const size_t connections_max) {

	(void) memset (test, 0, sizeof (EndpointTest));
	test->now = 1;
	test->answer = 5000;
	test_check_unsigned_eq (quic_secrets_init (&test->secrets), 0, NULL);

	QuicParameters parameters;
	quic_parameters_init (&parameters);
	parameters.data = QUIC_TEST_DATA;
	parameters.stream_data_bidi_local = QUIC_TEST_DATA;
	parameters.stream_data_bidi_remote = QUIC_TEST_DATA;
	parameters.streams_bidi = QUIC_TEST_STREAMS;
	quic_parameters_mark (&parameters, QUIC_PARAMETER_DATA);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_REMOTE);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAMS_BIDI);

	QuicEndpointSettings settings;
	(void) memset (&settings, 0, sizeof (QuicEndpointSettings));
	settings.context = endpoint_server_context;
	settings.parameters = &parameters;
	settings.secrets = &test->secrets;
	settings.owner.opened = endpoint_opened;
	settings.owner.failed = endpoint_failed;
	settings.owner.readable = endpoint_readable;
	settings.owner.writable = endpoint_writable;
	settings.owner.closed = endpoint_closed;
	settings.endpoint_owner = test;
	settings.loop = ENDPOINT_TEST_LOOP;
	settings.n_loops = ENDPOINT_TEST_LOOPS;
	settings.connections_max = connections_max;

	test->endpoint = quic_endpoint_create (&settings);
	test_check_ptr (test->endpoint);

}

static void endpoint_delete (EndpointTest *test) {

	quic_endpoint_delete (test->endpoint);
	test_check_unsigned_eq (test->opened, test->closed, NULL);
	quic_secrets_end (&test->secrets);

}

// a client that moves needs its server to have one more of its ids
static u8 endpoint_client_id (void *owner, QuicConnectionId *id, u8 *token) {

	static u32 counter = 0;
	counter += 1;

	(void) owner;
	(void) memset (id, 0, sizeof (QuicConnectionId));
	id->length = QUIC_TEST_ID_LENGTH;
	id->bytes[0] = 4;
	(void) memcpy (id->bytes + 4, &counter, sizeof (counter));
	(void) memset (token, 0, QUIC_RESET_TOKEN_SIZE);
	(void) memcpy (token, &counter, sizeof (counter));

	return 0;

}

static void endpoint_client (EndpointClient *client, const u32 host, const u16 port) {

	static u32 counter = 0;
	counter += 1;

	(void) memset (client, 0, sizeof (EndpointClient));
	client->address = endpoint_address (host, port);

	QuicParameters parameters;
	quic_parameters_init (&parameters);
	parameters.data = QUIC_TEST_DATA;
	parameters.stream_data_bidi_local = QUIC_TEST_DATA;
	quic_parameters_mark (&parameters, QUIC_PARAMETER_DATA);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL);

	u8 own[QUIC_TEST_ID_LENGTH] = { 3 };
	u8 original[QUIC_TEST_ID_LENGTH + 2] = { 1 };
	(void) memcpy (own + 4, &counter, sizeof (counter));
	(void) memcpy (original + 4, &counter, sizeof (counter));

	QuicConnectionOptions options;
	(void) memset (&options, 0, sizeof (QuicConnectionOptions));
	options.context = endpoint_client_context;
	options.parameters = &parameters;
	options.server_name = QUIC_TEST_SERVER_NAME;
	options.peer = endpoint_address (ENDPOINT_TEST_SERVER, 443);
	options.local = client->address;
	test_check_unsigned_eq (quic_connection_id_set (&options.own_id, own, sizeof (own)), 0, NULL);
	test_check_unsigned_eq (quic_connection_id_set (&options.original_id, original, sizeof (original)), 0, NULL);

	const QuicIdsOwner ids = { NULL, endpoint_client_id, NULL };
	options.ids = &ids;

	client->connection = quic_connection_create (&options);
	test_check_ptr (client->connection);

}

static QuicEndpointResult endpoint_give (EndpointTest *test, const struct sockaddr_storage *peer, const u8 *bytes, const size_t length) {

	u8 *copy = (u8 *) malloc (length ? length : 1);
	test_check_ptr (copy);
	(void) memcpy (copy, bytes, length);

	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.peer = *peer;
	datagram.local = endpoint_address (ENDPOINT_TEST_SERVER, 443);
	datagram.data = copy;
	datagram.length = length;

	const QuicEndpointResult result = quic_endpoint_receive (test->endpoint, &datagram, test->now);
	free (copy);

	return result;

}

// takes a datagram of the server
static bool endpoint_take (EndpointTest *test) {

	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = test->last;

	const bool sent = quic_endpoint_send (test->endpoint, &datagram, sizeof (test->last), test->now);
	if (sent) {
		test->together = quic_address_equal (&datagram.peer, &test->last_peer) ? (test->together + 1) : 1;
		if (test->together > test->longest) test->longest = test->together;

		test->last_length = datagram.length;
		test->last_peer = datagram.peer;
		test->sent += 1;
	}

	return sent;

}

static bool endpoint_client_take (EndpointClient *client, EndpointTest *test, u8 *bytes, size_t *length) {

	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = bytes;

	const bool sent = quic_connection_send (client->connection, &datagram, QUIC_DATAGRAM_SIZE_MIN, test->now);
	*length = datagram.length;

	return sent;

}

static void endpoint_client_give (EndpointClient *clients, const size_t count, EndpointTest *test) {

	for (size_t i = 0; i < count; i++) {
		if (quic_address_equal (&clients[i].address, &test->last_peer)) {
			quic_test_receive (clients[i].connection, test->last, test->last_length, test->now);
		}
	}

}

static void client_work (EndpointClient *client) {

	QuicConnection *connection = client->connection;

	if ((connection->state == QUIC_CONNECTION_STATE_CONFIRMED) && !client->stream) {
		client->stream = quic_streams_open (&connection->streams, true);
		test_check_ptr (client->stream);
		test_check_true (quic_stream_write (client->stream, (const u8 *) "GET", 3, true) == 3);
	}

	const u8 *data = NULL;
	size_t ready = 0;
	while (client->stream && (ready = quic_stream_peek (client->stream, &data))) {
		client->received += ready;
		quic_stream_read (client->stream, ready);
	}

}

// moves everything until nobody has more to say, and the time to the next clock, until the clients have what they want
static void endpoint_run (EndpointTest *test, EndpointClient *clients, const size_t count, const size_t wanted) {

	bool done = false;
	for (unsigned int round = 0; (round < ENDPOINT_TEST_ROUNDS) && !done; round++) {
		done = true;

		for (size_t i = 0; i < count; i++) {
			quic_connection_expire (clients[i].connection, test->now);
			client_work (&clients[i]);

			u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
			size_t length = 0;
			while (endpoint_client_take (&clients[i], test, bytes, &length)) (void) endpoint_give (test, &clients[i].address, bytes, length);
		}

		quic_endpoint_expire (test->endpoint, test->now);
		while (endpoint_take (test)) endpoint_client_give (clients, count, test);

		for (size_t i = 0; i < count; i++) {
			client_work (&clients[i]);
			const bool ended = (clients[i].connection->state >= QUIC_CONNECTION_STATE_CLOSING);
			done = done && (ended || (wanted && (clients[i].received >= wanted)));
		}

		test->now += 1000;
	}

	test_check (done, "the clients did not end");

}

static void endpoint_client_delete (EndpointClient *client) {

	quic_connection_delete (client->connection);

}

#pragma endregion

#pragma region tests

static void test_endpoint_clients (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	EndpointClient clients[ENDPOINT_TEST_CLIENTS];
	for (size_t i = 0; i < ENDPOINT_TEST_CLIENTS; i++) endpoint_client (&clients[i], ENDPOINT_TEST_HOST + (u32) i, 4000);

	endpoint_run (&test, clients, ENDPOINT_TEST_CLIENTS, test.answer);
	test_check_unsigned_eq (test.opened, ENDPOINT_TEST_CLIENTS, NULL);
	test_check_unsigned_eq (test.endpoint->live.count, ENDPOINT_TEST_CLIENTS, NULL);
	test_check_unsigned_eq (test.endpoint->half.count, 0, NULL);

	// the ids that each client chose are not in the table anymore, and all of them have the most that they keep
	test_check_unsigned_eq (test.endpoint->table_count, ENDPOINT_TEST_CLIENTS * QUIC_IDS_MAX, NULL);

	for (size_t i = 0; i < ENDPOINT_TEST_CLIENTS; i++) {
		test_check_true (clients[i].received == test.answer);
		quic_connection_close (clients[i].connection, 9);
	}
	endpoint_run (&test, clients, ENDPOINT_TEST_CLIENTS, 0);
	test_check_unsigned_eq (test.closed, ENDPOINT_TEST_CLIENTS, NULL);
	test_check_true (test.error == 9);
	test_check_unsigned_eq (test.endpoint->live.count, 0, NULL);
	test_check_unsigned_eq (test.endpoint->closed.count, ENDPOINT_TEST_CLIENTS, NULL);

	// the client is the one that closed: nothing answers it
	const u8 more[40] = { 0x40, 0 };
	u8 bytes[40];
	(void) memcpy (bytes, more, sizeof (bytes));
	(void) memcpy (bytes + 1, test.endpoint->closed.first->keys[0].id.bytes, QUIC_ENDPOINT_ID_SIZE);
	(void) endpoint_give (&test, &clients[0].address, bytes, sizeof (bytes));
	test_check_false (endpoint_take (&test));

	test.now += ENDPOINT_TEST_SECOND;
	quic_endpoint_expire (test.endpoint, test.now);
	test_check_unsigned_eq (test.endpoint->closed.count, 0, NULL);
	test_check_unsigned_eq (test.endpoint->table_count, 0, NULL);
	test_check_true (quic_endpoint_deadline (test.endpoint) == QUIC_TIME_NEVER);

	for (size_t i = 0; i < ENDPOINT_TEST_CLIENTS; i++) endpoint_client_delete (&clients[i]);
	endpoint_delete (&test);

}

// a connection with much to send leaves its turn to the other ones
static void test_endpoint_turns (void) {

	EndpointTest test;
	endpoint_create (&test, 0);
	test.answer = 600000;

	EndpointClient clients[3];
	for (size_t i = 0; i < 3; i++) endpoint_client (&clients[i], ENDPOINT_TEST_HOST + (u32) i, 4000);

	endpoint_run (&test, clients, 3, 1000);
	test.longest = 0;

	// all of them have data now: what is written goes in turns
	unsigned int turns = 0;
	for (unsigned int i = 0; i < 200; i++) {
		for (size_t c = 0; c < 3; c++) {
			u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
			size_t length = 0;
			client_work (&clients[c]);
			while (endpoint_client_take (&clients[c], &test, bytes, &length)) (void) endpoint_give (&test, &clients[c].address, bytes, length);
		}

		if (test.endpoint->ready.count == 3) {
			const QuicEntry *first = test.endpoint->ready.first;
			const QuicEntry *second = first->ready.next;
			unsigned int count = 0;
			while ((test.endpoint->ready.first == first) && endpoint_take (&test)) {
				endpoint_client_give (clients, 3, &test);
				count += 1;
			}
			test_check_true (count <= QUIC_ENDPOINT_TURN);
			if (count == QUIC_ENDPOINT_TURN) {
				test_check_true (test.endpoint->ready.first == second);
				test_check_true (test.endpoint->ready.last == first);
				turns += 1;
			}
		}

		while (endpoint_take (&test)) endpoint_client_give (clients, 3, &test);
		test.now += 5000;
		quic_endpoint_expire (test.endpoint, test.now);
		for (size_t c = 0; c < 3; c++) quic_connection_expire (clients[c].connection, test.now);
	}
	test_check_true (turns > 0);

	for (size_t i = 0; i < 3; i++) endpoint_client_delete (&clients[i]);
	endpoint_delete (&test);

}

static size_t endpoint_first (EndpointTest *test, EndpointClient *client, u8 *bytes) {

	size_t length = 0;
	test_check_true (endpoint_client_take (client, test, bytes, &length));
	test_check_true (length == QUIC_DATAGRAM_SIZE_MIN);

	return length;

}

// what comes without a connection: each row of the table of the design
static void test_endpoint_unknown (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	EndpointClient client;
	endpoint_client (&client, ENDPOINT_TEST_HOST, 4000);

	u8 first[QUIC_DATAGRAM_SIZE_MIN];
	const size_t length = endpoint_first (&test, &client, first);

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	QuicPacket packet;

	// another version
	(void) memcpy (bytes, first, length);
	bytes[4] = 9;
	(void) endpoint_give (&test, &client.address, bytes, length - 1);
	test_check_false (endpoint_take (&test));
	(void) endpoint_give (&test, &client.address, bytes, length);
	test_check_true (endpoint_take (&test));
	test_check_unsigned_eq (quic_packet_parse (&packet, test.last, test.last_length, 0, QUIC_TEST_ID_LENGTH), 0, NULL);
	test_check_int_eq (packet.type, QUIC_PACKET_TYPE_NEGOTIATION, NULL);
	test_check_true (quic_connection_id_equal (&packet.destination, &client.connection->own_id));
	test_check_true (quic_connection_id_equal (&packet.source, &client.connection->original_id));
	test_check_true (packet.token_length == 8);

	// a version negotiation is never answered
	(void) memset (bytes + 1, 0, 4);
	(void) endpoint_give (&test, &client.address, bytes, length - (length % 4));
	test_check_false (endpoint_take (&test));

	// small, or that does not open: nothing stays
	(void) endpoint_give (&test, &client.address, first, length - 1);

	// one that is whole and small does not get to have a connection
	QuicPacket small;
	(void) memset (&small, 0, sizeof (QuicPacket));
	small.type = QUIC_PACKET_TYPE_INITIAL;
	small.destination = client.connection->original_id;
	small.source = client.connection->own_id;
	(void) memset (bytes, 0, sizeof (bytes));
	QuicWriter header;
	quic_writer_init (&header, bytes, sizeof (bytes));
	test_check_unsigned_eq (quic_packet_header_write (&header, &small, false, 0, 1, 500), 0, NULL);
	(void) endpoint_give (&test, &client.address, bytes, header.length + 500 + QUIC_TAG_SIZE);
	test_check_unsigned_eq (test.endpoint->failed.count, 0, "a small Initial had the cost of a handshake");
	(void) memcpy (bytes, first, length);
	bytes[length - 1] ^= 1;
	(void) endpoint_give (&test, &client.address, bytes, length);
	test_check_false (endpoint_take (&test));
	test_check_unsigned_eq (test.endpoint->half.count, 0, NULL);
	test_check_unsigned_eq (test.endpoint->table_count, 0, NULL);

	// a short header: of this thread, of another one and of one that does not exist
	(void) memset (bytes, 0x33, sizeof (bytes));
	bytes[0] = 0x40;
	bytes[1] = ENDPOINT_TEST_LOOP;
	QuicConnectionId id;
	test_check_unsigned_eq (quic_connection_id_set (&id, bytes + 1, QUIC_ENDPOINT_ID_SIZE), 0, NULL);
	u8 token[QUIC_RESET_TOKEN_SIZE];
	test_check_unsigned_eq (quic_secrets_reset (&test.secrets, &id, token), 0, NULL);

	const size_t sizes[] = { 32, 40, 48, 49, 1200 };
	for (size_t i = 0; i < (sizeof (sizes) / sizeof (sizes[0])); i++) {
		test_check_int_eq (endpoint_give (&test, &client.address, bytes, sizes[i]), QUIC_ENDPOINT_RESULT_TAKEN, NULL);
		test_check_true (endpoint_take (&test));
		test_check_true (test.last_length < sizes[i]);
		test_check_true (test.last_length >= 21);
		test_check_int_eq (test.last[0] & 0xc0, 0x40, NULL);
		test_check_int_eq (memcmp (test.last + test.last_length - sizeof (token), token, sizeof (token)), 0, NULL);
	}
	(void) endpoint_give (&test, &client.address, bytes, 31);
	test_check_false (endpoint_take (&test));

	bytes[1] = ENDPOINT_TEST_LOOP + 1;
	test_check_int_eq (endpoint_give (&test, &client.address, bytes, 100), QUIC_ENDPOINT_RESULT_OTHER, NULL);
	bytes[1] = ENDPOINT_TEST_LOOPS;
	test_check_int_eq (endpoint_give (&test, &client.address, bytes, 100), QUIC_ENDPOINT_RESULT_TAKEN, NULL);
	test_check_false (endpoint_take (&test));

	// a handshake that nobody knows
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));
	(void) quic_writer_byte (&writer, ENDPOINT_TEST_LONG | ENDPOINT_TEST_HANDSHAKE_TYPE);
	(void) quic_writer_put (&writer, (const u8 *) "\0\0\0\1", 4);
	(void) quic_writer_byte (&writer, id.length);
	(void) quic_writer_put (&writer, id.bytes, id.length);
	(void) quic_writer_byte (&writer, 0);
	(void) quic_varint_write (&writer, 40);
	(void) memset (bytes + writer.length, 1, 40);
	test_check_int_eq (endpoint_give (&test, &client.address, bytes, writer.length + 40), QUIC_ENDPOINT_RESULT_TAKEN, NULL);
	bytes[6] = ENDPOINT_TEST_LOOP - 1;
	test_check_int_eq (endpoint_give (&test, &client.address, bytes, writer.length + 40), QUIC_ENDPOINT_RESULT_OTHER, NULL);
	test_check_false (endpoint_take (&test));

	// anything else
	for (size_t i = 0; i < 64; i++) {
		(void) memset (bytes, (int) (i * 37), i);
		(void) endpoint_give (&test, &client.address, bytes, i);
	}
	test_check_unsigned_eq (test.endpoint->half.count, 0, NULL);

	endpoint_client_delete (&client);
	endpoint_delete (&test);

}

// an Initial with only one frame, with or without a token that proves the address of its client
static void endpoint_initial (
	EndpointTest *test, const struct sockaddr_storage *peer, const u32 number, const bool proved,
	const u8 *frame, const size_t frame_length, u8 *bytes
) {

	QuicConnectionId original;
	QuicConnectionId retry;
	QuicConnectionId own;
	(void) memset (&original, 0, sizeof (QuicConnectionId));
	(void) memset (&retry, 0, sizeof (QuicConnectionId));
	(void) memset (&own, 0, sizeof (QuicConnectionId));

	original.length = QUIC_TEST_ID_LENGTH;
	original.bytes[0] = 1;
	(void) memcpy (original.bytes + 4, &number, sizeof (number));
	retry.length = QUIC_ENDPOINT_ID_SIZE;
	retry.bytes[0] = ENDPOINT_TEST_LOOP;
	(void) memcpy (retry.bytes + 1, &number, sizeof (number));
	own.length = QUIC_TEST_ID_LENGTH;
	own.bytes[0] = 3;
	(void) memcpy (own.bytes + 4, &number, sizeof (number));

	u8 token[QUIC_TOKEN_SIZE_MAX];
	size_t token_length = 0;
	if (proved) {
		test_check_unsigned_eq (quic_token_write (&test->secrets, peer, &original, &retry, test->now, token, &token_length), 0, NULL);
	}
	const QuicConnectionId *destination = proved ? &retry : &original;

	u8 client[QUIC_SECRET_SIZE_MAX];
	u8 server[QUIC_SECRET_SIZE_MAX];
	QuicKeys keys;
	(void) memset (&keys, 0, sizeof (QuicKeys));
	test_check_unsigned_eq (quic_secret_initial (destination, client, server), 0, NULL);
	test_check_unsigned_eq (quic_keys_create (&keys, QUIC_CIPHER_AES_128_GCM, client, true, false, NULL), 0, NULL);

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = QUIC_PACKET_TYPE_INITIAL;
	packet.destination = *destination;
	packet.source = own;
	packet.token = token;
	packet.token_length = token_length;

	const size_t header = quic_packet_header_size (&packet, 1);
	const size_t payload = QUIC_DATAGRAM_SIZE_MIN - header - QUIC_TAG_SIZE;

	(void) memset (bytes, 0, QUIC_DATAGRAM_SIZE_MIN);
	(void) memcpy (bytes + header, frame, frame_length);

	QuicWriter writer;
	quic_writer_init (&writer, bytes, header);
	test_check_unsigned_eq (quic_packet_header_write (&writer, &packet, false, 0, 1, payload), 0, NULL);
	test_check_unsigned_eq (quic_protection_seal (&keys, bytes, header - 1, 1, payload, 0), 0, NULL);

	quic_keys_end (&keys);

}

// the Initial of a client that proved its address, with only a PING: it opens, and its handshake never ends
static void endpoint_proved_ping (EndpointTest *test, const struct sockaddr_storage *peer, const u32 number, u8 *bytes) {

	const u8 ping[] = { QUIC_FRAME_TYPE_PING };
	endpoint_initial (test, peer, number, true, ping, sizeof (ping), bytes);

}

// the first packets of a connection of another thread go to it, the ones that never open cost nothing to the next ones, and
// the handshakes that fail make them prove their address
static void test_endpoint_failed (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	EndpointClient client;
	endpoint_client (&client, ENDPOINT_TEST_HOST, 4000);
	u8 first[QUIC_DATAGRAM_SIZE_MIN];
	const size_t length = endpoint_first (&test, &client, first);

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	(void) memset (bytes, 0, sizeof (bytes));
	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = QUIC_PACKET_TYPE_INITIAL;
	packet.destination.length = QUIC_ENDPOINT_ID_SIZE;
	packet.destination.bytes[0] = ENDPOINT_TEST_LOOP + 1;
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));
	test_check_unsigned_eq (quic_packet_header_write (&writer, &packet, false, 0, 1, 1100), 0, NULL);
	test_check_int_eq (endpoint_give (&test, &client.address, bytes, sizeof (bytes)), QUIC_ENDPOINT_RESULT_OTHER, NULL);

	// what does not open is not a handshake, without a token and with a good one
	(void) memcpy (bytes, first, length);
	bytes[length - 1] ^= 1;
	for (unsigned int i = 0; i < QUIC_ENDPOINT_FAILED_RETRY; i++) (void) endpoint_give (&test, &client.address, bytes, length);

	const struct sockaddr_storage copier = endpoint_address (ENDPOINT_TEST_HOST + 2, 4000);
	endpoint_proved_ping (&test, &copier, 1, bytes);
	bytes[sizeof (bytes) - 1] ^= 1;
	for (unsigned int i = 0; i < QUIC_ENDPOINT_FAILED_RETRY; i++) (void) endpoint_give (&test, &copier, bytes, sizeof (bytes));

	test_check_false (endpoint_take (&test));
	test_check_unsigned_eq (test.endpoint->half.count, 0, NULL);
	test_check_unsigned_eq (test.endpoint->failed.count, 0, "what does not open had the cost of a handshake");
	test_check_true (test.endpoint->hellos_unopened == (2 * QUIC_ENDPOINT_FAILED_RETRY));
	test_check_unsigned_eq (test.failed, 0, NULL);

	// what opens is one, also when it fails at once: no Initial has this frame
	const u64 unopened = test.endpoint->hellos_unopened;
	const u8 done[] = { QUIC_FRAME_TYPE_HANDSHAKE_DONE };
	for (u32 i = 0; i < QUIC_ENDPOINT_FAILED_RETRY; i++) {
		endpoint_initial (&test, &copier, 1 + i, false, done, sizeof (done), bytes);
		(void) endpoint_give (&test, &copier, bytes, sizeof (bytes));
		while (endpoint_take (&test));
	}
	test_check_unsigned_eq (test.endpoint->half.count, 0, NULL);
	test_check_unsigned_eq (test.failed, QUIC_ENDPOINT_FAILED_RETRY, NULL);
	test_check_unsigned_eq (test.late, 0, NULL);
	test_check_true (test.endpoint->hellos_unopened == unopened);

	(void) endpoint_give (&test, &client.address, first, length);
	test_check_true (endpoint_take (&test));
	endpoint_client_give (&client, 1, &test);
	test_check_true (client.connection->retried);

	// a second later nobody has to
	EndpointClient other;
	endpoint_client (&other, ENDPOINT_TEST_HOST + 1, 4000);
	test.now += ENDPOINT_TEST_SECOND;
	endpoint_run (&test, &other, 1, test.answer);
	test_check_false (other.connection->retried);
	test_check_unsigned_eq (test.failed, QUIC_ENDPOINT_FAILED_RETRY, "a handshake that ended is not a failure");

	endpoint_client_delete (&client);
	endpoint_client_delete (&other);
	endpoint_delete (&test);

}

// the answers of each type have a limit for each second, and the ones that wait another one
static void test_endpoint_limits (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	const struct sockaddr_storage peer = endpoint_address (ENDPOINT_TEST_HOST, 1);
	u8 bytes[100];
	(void) memset (bytes, 0x44, sizeof (bytes));
	bytes[1] = ENDPOINT_TEST_LOOP;

	unsigned int answers = 0;
	for (unsigned int i = 0; i < (QUIC_ENDPOINT_ANSWERS_SECOND + 50); i++) {
		(void) endpoint_give (&test, &peer, bytes, sizeof (bytes));
		if (endpoint_take (&test)) answers += 1;
	}
	test_check_unsigned_eq (answers, QUIC_ENDPOINT_ANSWERS_SECOND, NULL);

	test.now += ENDPOINT_TEST_SECOND;
	for (unsigned int i = 0; i < (QUIC_ENDPOINT_ANSWERS_MAX + 5); i++) (void) endpoint_give (&test, &peer, bytes, sizeof (bytes));
	answers = 0;
	while (endpoint_take (&test)) answers += 1;
	test_check_unsigned_eq (answers, QUIC_ENDPOINT_ANSWERS_MAX, NULL);

	endpoint_delete (&test);

}

// one address does not use the resets of everybody
static void test_endpoint_limits_shared (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	const struct sockaddr_storage loud = endpoint_address (ENDPOINT_TEST_HOST, 1);
	const struct sockaddr_storage other = endpoint_address (ENDPOINT_TEST_HOST + 1, 1);
	u8 bytes[100];
	(void) memset (bytes, 0x44, sizeof (bytes));
	bytes[1] = ENDPOINT_TEST_LOOP;

	for (unsigned int i = 0; i < (QUIC_ENDPOINT_ANSWERS_SECOND + 50); i++) {
		(void) endpoint_give (&test, &loud, bytes, sizeof (bytes));
		(void) endpoint_take (&test);
	}

	(void) endpoint_give (&test, &other, bytes, sizeof (bytes));
	test_check (endpoint_take (&test), "one address used the resets of the second of everybody");

	endpoint_delete (&test);

}

// a server that is full or that ends says it, and the client believes it
static void test_endpoint_refused (void) {

	EndpointTest test;
	endpoint_create (&test, 1);

	EndpointClient clients[3];
	for (size_t i = 0; i < 3; i++) endpoint_client (&clients[i], ENDPOINT_TEST_HOST + (u32) i, 4000);

	endpoint_run (&test, clients, 1, test.answer);
	endpoint_run (&test, &clients[1], 1, 0);
	test_check_true (clients[1].connection->error == QUIC_ERROR_CONNECTION_REFUSED);
	test_check_true (clients[1].connection->closed_by_peer);

	// the end, after a long silence: the client that was there knows it, and another one is not taken
	test.now += 5 * ENDPOINT_TEST_SECOND;
	quic_endpoint_close (test.endpoint);
	test_check_true (endpoint_take (&test));
	endpoint_client_give (clients, 1, &test);
	test_check_int_eq (clients[0].connection->state, QUIC_CONNECTION_STATE_DRAINING, NULL);
	test_check_true (clients[0].connection->error == 0);
	test_check_false (endpoint_take (&test));
	test_check_unsigned_eq (test.closed, 1, NULL);
	test_check_unsigned_eq (test.endpoint->live.count, 0, NULL);

	endpoint_run (&test, &clients[2], 1, 0);
	test_check_true (clients[2].connection->error == QUIC_ERROR_CONNECTION_REFUSED);

	for (size_t i = 0; i < 3; i++) endpoint_client_delete (&clients[i]);
	endpoint_delete (&test);

	// the end in the middle of a handshake
	endpoint_create (&test, 0);
	endpoint_client (&clients[0], ENDPOINT_TEST_HOST, 4000);
	u8 first[QUIC_DATAGRAM_SIZE_MIN];
	const size_t length = endpoint_first (&test, &clients[0], first);
	(void) endpoint_give (&test, &clients[0].address, first, length);
	test_check_unsigned_eq (test.endpoint->half.count, 1, NULL);
	test_check_unsigned_eq (test.failed, 0, NULL);
	quic_endpoint_close (test.endpoint);
	while (endpoint_take (&test));
	test_check_unsigned_eq (test.failed, 1, NULL);
	test_check_unsigned_eq (test.late, 0, NULL);
	test_check_int_eq (test.failed_state, QUIC_CONNECTION_STATE_CLOSING, NULL);
	endpoint_client_delete (&clients[0]);
	endpoint_delete (&test);

	// an owner that does not want it
	endpoint_create (&test, 0);
	test.refuses = true;
	endpoint_client (&clients[0], ENDPOINT_TEST_HOST, 4000);
	endpoint_run (&test, clients, 1, 0);
	test_check_true (clients[0].connection->closed_by_peer);
	test_check_unsigned_eq (test.closed, 0, NULL);
	endpoint_client_delete (&clients[0]);
	endpoint_delete (&test);

}

// who writes the address of a victim reads nothing, but it has the keys of the first packets and can acknowledge without
// seeing: the victim never gets more than three times what came in its name
static void test_endpoint_blind (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	EndpointClient client;
	endpoint_client (&client, ENDPOINT_TEST_HOST, 4000);

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	size_t heard = endpoint_first (&test, &client, bytes);
	(void) endpoint_give (&test, &client.address, bytes, heard);

	size_t sent = 0;
	for (unsigned int round = 0; round < 400; round++) {
		while (endpoint_take (&test)) sent += test.last_length;
		test_check_true (sent <= (3 * heard));

		// one datagram that acknowledges the first numbers, and after it only the time goes on
		if (!round && test.endpoint->half.first) {
			const QuicConnection *server = test.endpoint->half.first->connection;
			QuicSpace *space = &client.connection->spaces[QUIC_LEVEL_INITIAL];

			QuicPacket packet;
			(void) memset (&packet, 0, sizeof (QuicPacket));
			packet.type = QUIC_PACKET_TYPE_INITIAL;
			packet.destination = client.connection->original_id;
			packet.source = client.connection->own_id;

			// an ACK of the number 0, without a delay or other ranges
			const u8 ack[] = { 0x02, 0x00, 0x00, 0x00, 0x00 };
			const size_t header = quic_packet_header_size (&packet, 1);
			const size_t payload = sizeof (bytes) - header - QUIC_TAG_SIZE;

			(void) memset (bytes, 0, sizeof (bytes));
			(void) memcpy (bytes + header, ack, sizeof (ack));
			QuicWriter writer;
			quic_writer_init (&writer, bytes, header);
			test_check_unsigned_eq (quic_packet_header_write (&writer, &packet, false, space->next_number, 1, payload), 0, NULL);
			test_check_unsigned_eq (
				quic_protection_seal (&space->write, bytes, header - 1, 1, payload, space->next_number), 0, NULL
			);

			const u64 opened = server->opened;
			(void) endpoint_give (&test, &client.address, bytes, sizeof (bytes));
			test_check_true (server->opened == (opened + 1));
			heard += sizeof (bytes);
		}

		test.now += 30000;
		quic_endpoint_expire (test.endpoint, test.now);
	}

	test_check_true (sent > 0);
	test_check_unsigned_eq (test.endpoint->half.count, 0, NULL);

	endpoint_client_delete (&client);
	endpoint_delete (&test);

}

// fills the handshakes that do not end; the clients are of the caller
static EndpointClient *endpoint_fill (EndpointTest *test, const size_t count) {

	EndpointClient *clients = (EndpointClient *) calloc (count, sizeof (EndpointClient));
	test_check_ptr (clients);

	for (size_t i = 0; i < count; i++) {
		u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
		endpoint_client (&clients[i], ENDPOINT_TEST_HOST + 0x1000 + (u32) i, 4000);
		const size_t length = endpoint_first (test, &clients[i], bytes);
		(void) endpoint_give (test, &clients[i].address, bytes, length);
	}

	while (endpoint_take (test));
	test_check_unsigned_eq (test->endpoint->half.count, count, NULL);

	return clients;

}

// with many handshakes that wait a client proves its address: it gets in, and the ones that wait have an end
static void test_endpoint_retry (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	EndpointClient *waiting = endpoint_fill (&test, QUIC_ENDPOINT_HALF_RETRY);

	EndpointClient client;
	endpoint_client (&client, ENDPOINT_TEST_HOST, 4000);
	endpoint_run (&test, &client, 1, test.answer);
	test_check_true (client.connection->retried);
	test_check_unsigned_eq (test.opened, 1, NULL);

	// its token is still good: a copy goes to its connection, and does not start another one
	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	QuicPacket again;
	(void) memset (&again, 0, sizeof (QuicPacket));
	again.type = QUIC_PACKET_TYPE_INITIAL;
	again.destination = client.connection->retry_id;
	again.source = client.connection->own_id;
	again.token = client.connection->token;
	again.token_length = client.connection->token_length;
	test_check_true (again.token_length > 0);
	(void) memset (bytes, 0, sizeof (bytes));
	QuicWriter header;
	quic_writer_init (&header, bytes, sizeof (bytes));
	test_check_unsigned_eq (quic_packet_header_write (&header, &again, false, 0, 1, 900), 0, NULL);
	const unsigned int failed = test.endpoint->failed.count;
	(void) endpoint_give (&test, &client.address, bytes, sizeof (bytes));
	test_check_unsigned_eq (test.endpoint->failed.count, failed, "the token of a connection was used again");

	// the token of one that comes late, or of another address
	EndpointClient late;
	endpoint_client (&late, ENDPOINT_TEST_HOST + 1, 4000);
	size_t length = endpoint_first (&test, &late, bytes);
	(void) endpoint_give (&test, &late.address, bytes, length);
	test_check_unsigned_eq (test.endpoint->half.count, QUIC_ENDPOINT_HALF_RETRY, NULL);
	test_check_true (endpoint_take (&test));
	test_check_true (test.last_length < (length / 4));
	endpoint_client_give (&late, 1, &test);
	test_check_true (late.connection->retried);

	length = endpoint_first (&test, &late, bytes);
	const struct sockaddr_storage other = endpoint_address (ENDPOINT_TEST_HOST + 1, 4001);
	(void) endpoint_give (&test, &other, bytes, length);
	test_check_unsigned_eq (test.endpoint->half_proved, 0, NULL);
	test_check_true (endpoint_take (&test));
	endpoint_client_give (&late, 1, &test);
	test_check_int_eq (late.connection->state, QUIC_CONNECTION_STATE_HANDSHAKE, NULL);
	quic_test_receive (late.connection, test.last, test.last_length, test.now);
	test_check_true (late.connection->error == QUIC_ERROR_INVALID_TOKEN);

	// all the ones that wait leave after their time, without a word
	test_check_true (quic_endpoint_deadline (test.endpoint) != QUIC_TIME_NEVER);
	const u64 end = test.now + QUIC_ENDPOINT_HALF_TIME;
	while (test.now < end) {
		test.now += 100000;
		quic_endpoint_expire (test.endpoint, test.now);
		while (endpoint_take (&test));
	}
	test_check_unsigned_eq (test.endpoint->half.count, 0, NULL);
	test_check_true (test.late && (test.late == test.failed));

	for (size_t i = 0; i < QUIC_ENDPOINT_HALF_RETRY; i++) endpoint_client_delete (&waiting[i]);
	free (waiting);
	endpoint_client_delete (&client);
	endpoint_client_delete (&late);
	endpoint_delete (&test);

}

// the hellos wait until they are asked for: the ones that proved their address go first, and one without a place is lost
static void test_endpoint_hellos (void) {

	EndpointTest test;
	endpoint_create (&test, 0);
	test.endpoint->settings.greets = true;

	EndpointClient clients[3];
	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	for (u8 i = 0; i < 3; i++) endpoint_client (&clients[i], ENDPOINT_TEST_HOST + i, 4000);

	// the last one has to prove its address
	size_t length = endpoint_first (&test, &clients[2], bytes);
	test.endpoint->settings.retries = true;
	(void) endpoint_give (&test, &clients[2].address, bytes, length);
	test_check_unsigned_eq (test.endpoint->hellos_count, 0, NULL);
	test_check_true (endpoint_take (&test));
	endpoint_client_give (&clients[2], 1, &test);
	test_check_true (clients[2].connection->retried);
	test.endpoint->settings.retries = false;

	for (u8 i = 0; i < 3; i++) {
		length = endpoint_first (&test, &clients[i], bytes);
		(void) endpoint_give (&test, &clients[i].address, bytes, length);
		test_check_unsigned_eq (test.endpoint->hellos_count, (size_t) i + 1, NULL);
	}
	test_check_unsigned_eq (test.opened + test.endpoint->half.count, 0, "a hello did not wait");
	test_check_false (endpoint_take (&test));

	// without a place for its answer it waits, and nobody has to come back until they are sent
	test_check_true (quic_endpoint_can_greet (test.endpoint));
	test.endpoint->answers_count = QUIC_ENDPOINT_ANSWERS_MAX;
	test_check_false (quic_endpoint_can_greet (test.endpoint));
	test_check_false (quic_endpoint_greet (test.endpoint, test.now));
	test_check_unsigned_eq (test.endpoint->hellos_count, 3, NULL);
	test.endpoint->answers_count = 0;

	test_check_true (quic_endpoint_greet (test.endpoint, test.now));
	test_check_unsigned_eq (test.endpoint->half.count, 1, NULL);
	test_check_unsigned_eq (test.endpoint->half_proved, 1, "the one that proved its address was not the first one");

	// without a place: a client that already proved its address
	EndpointClient late;
	endpoint_client (&late, ENDPOINT_TEST_HOST + 9, 4000);
	length = endpoint_first (&test, &late, bytes);
	const size_t waiting = test.endpoint->hellos_count;
	test.endpoint->hellos_count = QUIC_ENDPOINT_HELLOS_MAX;
	(void) endpoint_give (&test, &late.address, bytes, length);
	test_check_true (endpoint_take (&test));
	endpoint_client_give (&late, 1, &test);
	test_check_true (late.connection->retried);
	length = endpoint_first (&test, &late, bytes);
	(void) endpoint_give (&test, &late.address, bytes, length);

	// it takes the place of the oldest one that did not prove its address
	test_check_true (test.endpoint->hellos_dropped == 1);
	test_check_unsigned_eq (test.endpoint->hellos_count, QUIC_ENDPOINT_HELLOS_MAX, NULL);
	test_check_ptr (test.endpoint->hellos_proved.first);

	// among the ones that proved it there is no other place
	QuicHello *others = test.endpoint->hellos.first;
	test.endpoint->hellos.first = NULL;
	(void) endpoint_give (&test, &late.address, bytes, length);
	test_check_true (test.endpoint->hellos_dropped == 2);
	test.endpoint->hellos.first = others;
	test.endpoint->hellos_count = waiting;

	test_check_true (quic_endpoint_greet (test.endpoint, test.now));
	test_check_true (quic_endpoint_greet (test.endpoint, test.now));
	test_check_false (quic_endpoint_can_greet (test.endpoint));
	test_check_false (quic_endpoint_greet (test.endpoint, test.now));
	test_check_unsigned_eq (test.endpoint->half.count, 3, NULL);

	test.endpoint->settings.greets = false;
	// the one that lost its hello says it again
	endpoint_run (&test, clients, 3, test.answer);
	test_check_unsigned_eq (test.opened, 3, NULL);

	// the ones that wait are released with the end
	EndpointClient last;
	endpoint_client (&last, ENDPOINT_TEST_HOST + 10, 4000);
	length = endpoint_first (&test, &last, bytes);
	test.endpoint->settings.greets = true;
	(void) endpoint_give (&test, &last.address, bytes, length);
	test_check_unsigned_eq (test.endpoint->hellos_count, 1, NULL);
	quic_endpoint_close (test.endpoint);
	test_check_unsigned_eq (test.endpoint->hellos_count, 0, NULL);

	for (u8 i = 0; i < 3; i++) endpoint_client_delete (&clients[i]);
	endpoint_client_delete (&late);
	endpoint_client_delete (&last);
	endpoint_delete (&test);

}

// the copies of one hello with its token do not take the places of the clients that wait
static void test_endpoint_hello_copies (void) {

	EndpointTest test;
	endpoint_create (&test, 0);
	test.endpoint->settings.greets = true;

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];

	// one client proves its address
	EndpointClient copier;
	endpoint_client (&copier, ENDPOINT_TEST_HOST + 50, 4000);
	size_t length = endpoint_first (&test, &copier, bytes);
	test.endpoint->settings.retries = true;
	(void) endpoint_give (&test, &copier.address, bytes, length);
	test_check_true (endpoint_take (&test));
	endpoint_client_give (&copier, 1, &test);
	test_check_true (copier.connection->retried);
	test.endpoint->settings.retries = false;

	// the others wait for their turn
	EndpointClient clients[4];
	for (u8 i = 0; i < 4; i++) {
		u8 hello[QUIC_DATAGRAM_SIZE_MIN];
		endpoint_client (&clients[i], ENDPOINT_TEST_HOST + i, 4000);
		const size_t size = endpoint_first (&test, &clients[i], hello);
		(void) endpoint_give (&test, &clients[i].address, hello, size);
	}
	test_check_unsigned_eq (test.endpoint->hellos_count, 4, NULL);

	// the same datagram, as many times as there are places
	length = endpoint_first (&test, &copier, bytes);
	for (unsigned int i = 0; i < QUIC_ENDPOINT_HELLOS_MAX; i++) (void) endpoint_give (&test, &copier.address, bytes, length);

	size_t waiting = 0;
	for (const QuicHello *hello = test.endpoint->hellos.first; hello; hello = hello->next) waiting += 1;
	test_check_unsigned_eq (waiting, 4, "the copies of one hello took the places of the clients that waited");

	for (u8 i = 0; i < 4; i++) endpoint_client_delete (&clients[i]);
	endpoint_client_delete (&copier);
	endpoint_delete (&test);

}

// the datagrams of a hello are of one client: with one place it is not asked to prove its address, nor refused
static void test_endpoint_hello_parts (void) {

	EndpointTest test;
	endpoint_create (&test, 2);
	test.endpoint->settings.greets = true;

	EndpointClient clients[2];
	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	for (u8 i = 0; i < 2; i++) endpoint_client (&clients[i], ENDPOINT_TEST_HOST, (u16) (4000 + i));

	const size_t length = endpoint_first (&test, &clients[0], bytes);
	for (size_t i = 1; i <= 3; i++) {
		(void) endpoint_give (&test, &clients[0].address, bytes, length);
		test_check_unsigned_eq (test.endpoint->hellos_count, i, NULL);
	}
	test_check_false (endpoint_take (&test));

	// another client is another one, also with the same id
	(void) endpoint_give (&test, &clients[1].address, bytes, length);
	test_check_unsigned_eq (test.endpoint->hellos_count, 3, NULL);
	test_check_true (endpoint_take (&test));

	// nothing was sent for it yet but the Retry of the other one
	while (endpoint_take (&test));
	test_check_true (quic_endpoint_greet (test.endpoint, test.now));
	test_check_unsigned_eq (test.endpoint->half.count, 1, "its own rest made it prove its address");
	while (quic_endpoint_greet (test.endpoint, test.now));
	test_check_unsigned_eq (test.endpoint->half.count, 1, NULL);

	test.endpoint->settings.greets = false;
	endpoint_run (&test, clients, 1, test.answer);
	test_check_unsigned_eq (test.opened, 1, NULL);
	test_check_false (clients[0].connection->retried);

	for (u8 i = 0; i < 2; i++) endpoint_client_delete (&clients[i]);
	endpoint_delete (&test);

}

// an address that proved itself can not have all the places; the ones that did not prove it do not count against it
static void endpoint_check_address (const bool six) {

	endpoint_six = six;

	EndpointTest test;
	endpoint_create (&test, 0);

	EndpointClient *waiting = endpoint_fill (&test, QUIC_ENDPOINT_HALF_RETRY);

	const size_t count = QUIC_ENDPOINT_HALF_ADDRESS + 1;
	EndpointClient *clients = (EndpointClient *) calloc (count + 1, sizeof (EndpointClient));
	test_check_ptr (clients);

	for (size_t i = 0; i <= count; i++) {
		const bool other = (i == count);
		endpoint_client (&clients[i], ENDPOINT_TEST_HOST + (other ? 1 : 0), (u16) (4000 + i));

		u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
		size_t length = endpoint_first (&test, &clients[i], bytes);
		(void) endpoint_give (&test, &clients[i].address, bytes, length);
		test_check_true (endpoint_take (&test));
		endpoint_client_give (&clients[i], 1, &test);
		test_check_true (clients[i].connection->retried);

		length = endpoint_first (&test, &clients[i], bytes);
		(void) endpoint_give (&test, &clients[i].address, bytes, length);
		while (endpoint_take (&test)) endpoint_client_give (&clients[i], 1, &test);

		const bool refused = (i == QUIC_ENDPOINT_HALF_ADDRESS);
		test_check_true ((clients[i].connection->error == QUIC_ERROR_CONNECTION_REFUSED) == refused);
	}
	test_check_unsigned_eq (test.endpoint->half_proved, count, NULL);

	for (size_t i = 0; i < QUIC_ENDPOINT_HALF_RETRY; i++) endpoint_client_delete (&waiting[i]);
	for (size_t i = 0; i <= count; i++) endpoint_client_delete (&clients[i]);
	free (waiting);
	free (clients);
	endpoint_delete (&test);
	endpoint_six = false;

}

static void test_endpoint_address (void) {

	endpoint_check_address (false);
	endpoint_check_address (true);

}

// moves what the clients and the server have to say during some time; the network can lose the first datagrams of the server
static void endpoint_pass_lost (EndpointTest *test, EndpointClient *client, const u64 time, const unsigned int lost) {

	unsigned int left = lost;

	const u64 end = test->now + time;
	while (test->now < end) {
		if (client) {
			quic_connection_expire (client->connection, test->now);

			u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
			size_t length = 0;
			while (endpoint_client_take (client, test, bytes, &length)) (void) endpoint_give (test, &client->address, bytes, length);
		}

		quic_endpoint_expire (test->endpoint, test->now);
		while (endpoint_take (test)) {
			if (left) left -= 1;
			else if (client) endpoint_client_give (client, 1, test);
		}

		test->now += ENDPOINT_TEST_STEP;
	}

	test_check_unsigned_eq (left, 0, "the server said nothing");

}

static void endpoint_pass (EndpointTest *test, EndpointClient *client, const u64 time) {

	endpoint_pass_lost (test, client, time, 0);

}

// a client that waits for its response is asked if it is there, and it does not lose its connection; one that left does,
// in the same time as always, and so does one without requests
static void test_endpoint_keeps (void) {

	EndpointTest test;
	endpoint_create (&test, 0);
	test.endpoint->parameters.idle_timeout = ENDPOINT_TEST_IDLE / QUIC_TIME_GRANULARITY;
	quic_parameters_mark (&test.endpoint->parameters, QUIC_PARAMETER_IDLE_TIMEOUT);
	EndpointClient client;

	for (unsigned int asks = 0; asks < 2; asks++) {
		endpoint_client (&client, ENDPOINT_TEST_HOST, (u16) (4000 + asks));
		endpoint_run (&test, &client, 1, test.answer);
		endpoint_pass (&test, &client, ENDPOINT_TEST_SECOND);
		test_check_unsigned_eq (test.endpoint->live.count, 1, NULL);

		const QuicConnection *server = test.endpoint->live.first->connection;

		// a request without its end: it has no response yet
		if (asks) {
			QuicStream *stream = quic_streams_open (&client.connection->streams, true);
			test_check_ptr (stream);
			test_check_true (quic_stream_write (stream, (const u8 *) "GET", 3, false) == 3);

			endpoint_pass (&test, &client, ENDPOINT_TEST_IDLE * 4);
			test_check_unsigned_eq (test.endpoint->live.count, 1, "a client that waits for its response lost its connection");

			// the question can be lost
			endpoint_pass_lost (&test, &client, ENDPOINT_TEST_IDLE * 2, 1);
			test_check_unsigned_eq (test.endpoint->live.count, 1, "a question that was lost ended a connection");
		}

		// from here on nothing comes from the client
		const u64 start = server->idle_start;
		endpoint_pass (&test, NULL, (start + ENDPOINT_TEST_IDLE - ENDPOINT_TEST_STEP) - test.now);
		test_check_unsigned_eq (test.endpoint->live.count, 1, "it left before its time");
		endpoint_pass (&test, NULL, ENDPOINT_TEST_STEP * 3);
		test_check_unsigned_eq (test.endpoint->live.count, 0, "a client that is not there has more time");

		endpoint_client_delete (&client);
	}

	endpoint_delete (&test);

}

// false addresses do not take all the places of an endpoint that has few
static void test_endpoint_places (void) {

	EndpointTest test;
	endpoint_create (&test, 10);
	EndpointClient *waiting = endpoint_fill (&test, 5);

	EndpointClient clients[2];
	for (size_t i = 0; i < 2; i++) endpoint_client (&clients[i], ENDPOINT_TEST_HOST, (u16) (4000 + i));

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	const size_t length = endpoint_first (&test, &clients[0], bytes);
	(void) endpoint_give (&test, &clients[0].address, bytes, length);
	test_check_unsigned_eq (test.endpoint->half.count, 5, NULL);
	while (endpoint_take (&test));

	endpoint_run (&test, &clients[1], 1, test.answer);
	test_check_true (clients[1].connection->retried);
	test_check_unsigned_eq (test.endpoint->live.count, 1, NULL);

	for (size_t i = 0; i < 5; i++) endpoint_client_delete (&waiting[i]);
	for (size_t i = 0; i < 2; i++) endpoint_client_delete (&clients[i]);
	free (waiting);
	endpoint_delete (&test);

}

static bool endpoint_waits (const EndpointTest *test, const struct sockaddr_storage *peer) {

	bool found = false;
	for (const QuicEntry *entry = test->endpoint->half.first; entry && !found; entry = entry->group.next) {
		found = quic_address_equal (&entry->peer, peer);
	}

	return found;

}

static void endpoint_ping (EndpointTest *test, const u32 host, const u16 port, const u32 number) {

	const struct sockaddr_storage peer = endpoint_address (host, port);

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	endpoint_proved_ping (test, &peer, number, bytes);
	(void) endpoint_give (test, &peer, bytes, sizeof (bytes));
	while (endpoint_take (test));

}

// the ones that wait for nothing leave their places, once they had their time: the oldest one of the address that has too
// many, and never the ones of another one
static void test_endpoint_sites (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	// a client that is alone in its address is the oldest one of all
	const struct sockaddr_storage alone = endpoint_address (ENDPOINT_TEST_HOST + 0x4000, 4000);
	u32 number = 1;
	endpoint_ping (&test, ENDPOINT_TEST_HOST + 0x4000, 4000, number);

	const u32 sites = QUIC_ENDPOINT_HALF_MAX / QUIC_ENDPOINT_HALF_ADDRESS;
	for (u32 site = 0; site < sites; site++) {
		for (u16 i = 0; (i < QUIC_ENDPOINT_HALF_ADDRESS) && (number < QUIC_ENDPOINT_HALF_MAX); i++) {
			number += 1;
			endpoint_ping (&test, ENDPOINT_TEST_HOST + 0x2000 + site, (u16) (4000 + i), number);
		}
	}
	test_check_unsigned_eq (test.endpoint->half.count, QUIC_ENDPOINT_HALF_MAX, NULL);

	// all of them are new: nobody takes the place of who just arrived
	const struct sockaddr_storage last = endpoint_address (ENDPOINT_TEST_HOST + 0x3000, 4000);
	endpoint_ping (&test, ENDPOINT_TEST_HOST + 0x3000, 4000, number + 1);
	test_check_false (endpoint_waits (&test, &last));

	test.now += QUIC_ENDPOINT_HALF_AGE;
	endpoint_ping (&test, ENDPOINT_TEST_HOST + 0x3000, 4000, number + 2);
	test_check (endpoint_waits (&test, &last), "a few addresses took every handshake of the endpoint");
	test_check_unsigned_eq (test.endpoint->half.count, QUIC_ENDPOINT_HALF_MAX, NULL);

	const struct sockaddr_storage first = endpoint_address (ENDPOINT_TEST_HOST + 0x2000, 4000);
	test_check_false (endpoint_waits (&test, &first));
	test_check (endpoint_waits (&test, &alone), "the only one of an address left for one that had many");

	// one that did not prove its address has to, and nobody leaves for it
	EndpointClient client;
	endpoint_client (&client, ENDPOINT_TEST_HOST, 4000);
	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	const size_t length = endpoint_first (&test, &client, bytes);
	(void) endpoint_give (&test, &client.address, bytes, length);
	test_check_true (endpoint_take (&test));
	endpoint_client_give (&client, 1, &test);
	test_check_true (client.connection->retried);
	test_check_unsigned_eq (test.endpoint->half.count, QUIC_ENDPOINT_HALF_MAX, NULL);

	endpoint_client_delete (&client);
	endpoint_delete (&test);

}

// an address that has all its places gives the one of its oldest one, and not the ones of others
static void test_endpoint_site (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	const struct sockaddr_storage other = endpoint_address (ENDPOINT_TEST_HOST + 1, 4000);
	endpoint_ping (&test, ENDPOINT_TEST_HOST + 1, 4000, 1);
	for (u16 i = 0; i < QUIC_ENDPOINT_HALF_ADDRESS; i++) endpoint_ping (&test, ENDPOINT_TEST_HOST, (u16) (4000 + i), 2 + (u32) i);

	const u32 number = 2 + QUIC_ENDPOINT_HALF_ADDRESS;
	const struct sockaddr_storage last = endpoint_address (ENDPOINT_TEST_HOST, 3000);
	endpoint_ping (&test, ENDPOINT_TEST_HOST, 3000, number);
	test_check_false (endpoint_waits (&test, &last));

	test.now += QUIC_ENDPOINT_HALF_AGE;
	endpoint_ping (&test, ENDPOINT_TEST_HOST, 3000, number + 1);
	test_check_true (endpoint_waits (&test, &last));
	test_check_true (endpoint_waits (&test, &other));

	const struct sockaddr_storage first = endpoint_address (ENDPOINT_TEST_HOST, 4000);
	test_check_false (endpoint_waits (&test, &first));
	test_check_unsigned_eq (test.endpoint->half.count, 1 + QUIC_ENDPOINT_HALF_ADDRESS, NULL);

	endpoint_delete (&test);

}

// a hello with a good token arrives, and how many answers it has
static unsigned int endpoint_hello (EndpointTest *test, const u32 host, const u16 port, const u32 number) {

	const struct sockaddr_storage peer = endpoint_address (host, port);

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	endpoint_proved_ping (test, &peer, number, bytes);
	(void) endpoint_give (test, &peer, bytes, sizeof (bytes));

	unsigned int answers = 0;
	while (endpoint_take (test)) answers += 1;

	return answers;

}

// an address asks for all the turns: half of them are for the other ones
static void endpoint_crowd (EndpointTest *test, const u32 number) {

	test->endpoint->settings.greets = true;

	for (u16 i = 0; i < ((QUIC_ENDPOINT_HELLOS_MAX / 2) - 1); i++) {
		(void) endpoint_hello (test, ENDPOINT_TEST_HOST, (u16) (6000 + i), number + 1 + i);
	}

	// one of two datagrams: the second one is lost and not refused, its client would leave with the first one waiting
	const u32 last = number + QUIC_ENDPOINT_HELLOS_MAX;
	for (unsigned int i = 0; i < 2; i++) {
		test_check_unsigned_eq (endpoint_hello (test, ENDPOINT_TEST_HOST, 7000, last), 0, "a client that waits was refused");
	}
	test_check_unsigned_eq (test->endpoint->hellos_count, QUIC_ENDPOINT_HELLOS_MAX / 2, "an address took the turns of all");
	test_check_true (test->endpoint->hellos_dropped == 1);

	for (u16 i = 0; i < (QUIC_ENDPOINT_HELLOS_MAX / 2); i++) {
		(void) endpoint_hello (test, ENDPOINT_TEST_HOST, (u16) (8000 + i), last + 1 + i);
	}
	test_check_unsigned_eq (test->endpoint->hellos_count, QUIC_ENDPOINT_HELLOS_MAX / 2, "an address took the turns of all");
	test_check_true (test->endpoint->hellos_dropped == (1 + (QUIC_ENDPOINT_HELLOS_MAX / 2)));

	(void) endpoint_hello (test, ENDPOINT_TEST_HOST + 1, 4001, number + (QUIC_ENDPOINT_HELLOS_MAX * 2));
	test_check_unsigned_eq (test->endpoint->hellos_count, (QUIC_ENDPOINT_HELLOS_MAX / 2) + 1, NULL);
	test_check_true (test->endpoint->hellos_dropped == (1 + (QUIC_ENDPOINT_HELLOS_MAX / 2)));

}

// the turns of the ones that did not prove their address, that anyone can take, are not counted against the ones that did
static void test_endpoint_hellos_unproved (void) {

	EndpointTest test;
	endpoint_create (&test, 0);
	test.endpoint->settings.greets = true;

	for (u16 i = 0; i < (QUIC_ENDPOINT_HELLOS_MAX / 2); i++) {
		u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
		EndpointClient client;
		endpoint_client (&client, ENDPOINT_TEST_HOST + 2 + i, 4000);
		const size_t length = endpoint_first (&test, &client, bytes);
		(void) endpoint_give (&test, &client.address, bytes, length);
		endpoint_client_delete (&client);
	}
	test_check_unsigned_eq (test.endpoint->hellos_count, QUIC_ENDPOINT_HELLOS_MAX / 2, NULL);

	for (u16 i = 0; i < ENDPOINT_TEST_CLIENTS_SITE; i++) {
		(void) endpoint_hello (&test, ENDPOINT_TEST_HOST, (u16) (6000 + i), 1 + (u32) i);
	}
	test_check_unsigned_eq (test.endpoint->hellos_count, (QUIC_ENDPOINT_HELLOS_MAX / 2) + ENDPOINT_TEST_CLIENTS_SITE, NULL);
	test_check_true (!test.endpoint->hellos_dropped);

	endpoint_delete (&test);

}

// an address that has all its places does not take the ones of the hellos that wait for their turn, and a packet that does
// not open does not make a handshake leave
static void test_endpoint_site_waits (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	for (u16 i = 0; i < QUIC_ENDPOINT_HALF_ADDRESS; i++) endpoint_ping (&test, ENDPOINT_TEST_HOST, (u16) (4000 + i), 1 + (u32) i);
	test_check_unsigned_eq (test.endpoint->half.count, QUIC_ENDPOINT_HALF_ADDRESS, NULL);

	test.endpoint->settings.greets = true;
	u32 number = 1 + QUIC_ENDPOINT_HALF_ADDRESS;
	for (u16 i = 0; i < QUIC_ENDPOINT_HELLOS_MAX; i++) {
		endpoint_ping (&test, ENDPOINT_TEST_HOST, (u16) (6000 + i), number);
		number += 1;
	}
	test_check_unsigned_eq (test.endpoint->hellos_count, 0, "an address without places waits for one");

	const struct sockaddr_storage other = endpoint_address (ENDPOINT_TEST_HOST + 1, 4000);
	endpoint_ping (&test, ENDPOINT_TEST_HOST + 1, 4000, number);
	test_check_unsigned_eq (test.endpoint->hellos_count, 1, NULL);
	test_check_true (!test.endpoint->hellos_dropped);
	test_check_true (quic_endpoint_greet (test.endpoint, test.now));
	while (endpoint_take (&test));
	test_check_true (endpoint_waits (&test, &other));
	test.endpoint->settings.greets = false;

	// its token is good and the rest is not
	test.now += QUIC_ENDPOINT_HALF_AGE;
	const struct sockaddr_storage first = endpoint_address (ENDPOINT_TEST_HOST, 4000);
	const struct sockaddr_storage last = endpoint_address (ENDPOINT_TEST_HOST, 3000);
	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	endpoint_proved_ping (&test, &last, number + 1, bytes);
	bytes[sizeof (bytes) - 1] ^= 1;
	(void) endpoint_give (&test, &last, bytes, sizeof (bytes));
	test_check_false (endpoint_waits (&test, &last));
	test_check (endpoint_waits (&test, &first), "a handshake left for a packet that does not open");

	// once its handshakes can leave their places it can wait
	number += 1;
	endpoint_crowd (&test, number);

	endpoint_delete (&test);

	// the same without any handshake
	endpoint_create (&test, 0);
	endpoint_crowd (&test, 1);
	endpoint_delete (&test);

}

// a piece far from the start of a hello does not make the server keep the room of all that is before it
static void test_endpoint_hello_room (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	EndpointClient client;
	endpoint_client (&client, ENDPOINT_TEST_HOST, 4000);

	QuicSpace *space = &client.connection->spaces[QUIC_LEVEL_INITIAL];

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = QUIC_PACKET_TYPE_INITIAL;
	packet.destination = client.connection->original_id;
	packet.source = client.connection->own_id;

	// a CRYPTO of 16 bytes at the offset 60000
	const u8 crypto[] = { 0x06, 0x80, 0x00, 0xea, 0x60, 0x10 };

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	const size_t header = quic_packet_header_size (&packet, 1);
	const size_t payload = sizeof (bytes) - header - QUIC_TAG_SIZE;

	(void) memset (bytes, 0, sizeof (bytes));
	(void) memcpy (bytes + header, crypto, sizeof (crypto));
	(void) memset (bytes + header + sizeof (crypto), 0x5a, 16);

	QuicWriter writer;
	quic_writer_init (&writer, bytes, header);
	test_check_unsigned_eq (quic_packet_header_write (&writer, &packet, false, space->next_number, 1, payload), 0, NULL);
	test_check_unsigned_eq (quic_protection_seal (&space->write, bytes, header - 1, 1, payload, space->next_number), 0, NULL);

	(void) endpoint_give (&test, &client.address, bytes, sizeof (bytes));

	// it knows why
	test_check_true (endpoint_take (&test));
	endpoint_client_give (&client, 1, &test);
	test_check_true (client.connection->closed_by_peer);
	test_check_true (client.connection->error == QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED);

	endpoint_client_delete (&client);
	endpoint_delete (&test);

}

// what is left of a connection that the server closed answers less each time, and only to its address
static void test_endpoint_closed (void) {

	EndpointTest test;
	endpoint_create (&test, 0);

	EndpointClient clients[2];
	for (size_t i = 0; i < 2; i++) endpoint_client (&clients[i], ENDPOINT_TEST_HOST + (u32) i, 4000);
	endpoint_run (&test, clients, 2, test.answer);

	QuicEntry *entry = test.endpoint->live.first;
	const QuicEntry *second = test.endpoint->live.last;
	const struct sockaddr_storage peer = entry->connection->path->peer;
	test.now += 5 * ENDPOINT_TEST_SECOND;
	quic_connection_close (entry->connection, 5);
	quic_endpoint_wake (test.endpoint, entry->connection);
	test_check_true (endpoint_take (&test));
	test_check_true (entry->connection == NULL);
	test_check_true (entry->close_length == test.last_length);
	test_check_unsigned_eq (test.closed, 1, NULL);

	u8 bytes[200];
	(void) memset (bytes, 0x40, sizeof (bytes));
	size_t key = 0;
	while (!entry->keys[key].used) key += 1;
	(void) memcpy (bytes + 1, entry->keys[key].id.bytes, QUIC_ENDPOINT_ID_SIZE);

	unsigned int answers = 0;
	for (unsigned int i = 0; i < 16; i++) {
		(void) endpoint_give (&test, &peer, bytes, sizeof (bytes));
		if (endpoint_take (&test)) answers += 1;
	}
	test_check_unsigned_eq (answers, 5, NULL);

	// small ones do not get more than three times what they are
	entry->close_count = 0;
	entry->close_received = 0;
	entry->close_sent = 0;
	(void) endpoint_give (&test, &peer, bytes, 40);
	test_check_true (endpoint_take (&test) == (entry->close_length <= 120));
	entry->close_count = 0;
	entry->close_received = 0;
	entry->close_sent = entry->close_length * 600;
	(void) endpoint_give (&test, &peer, bytes, sizeof (bytes));
	test_check_false (endpoint_take (&test));

	entry->close_count = 0;
	entry->close_sent = 0;
	const struct sockaddr_storage other = endpoint_address (ENDPOINT_TEST_HOST, 9999);
	(void) endpoint_give (&test, &other, bytes, sizeof (bytes));
	test_check_false (endpoint_take (&test));

	// with too many of them the oldest one leaves
	test.endpoint->closed.count += QUIC_ENDPOINT_CLOSED_MAX - 1;
	quic_connection_close (second->connection, 5);
	quic_endpoint_wake (test.endpoint, second->connection);
	test_check_true (endpoint_take (&test));
	test.endpoint->closed.count -= QUIC_ENDPOINT_CLOSED_MAX - 1;
	test_check_unsigned_eq (test.endpoint->closed.count, 1, NULL);
	test_check_true (test.endpoint->closed.first == second);

	for (size_t i = 0; i < 2; i++) endpoint_client_delete (&clients[i]);
	endpoint_delete (&test);

}

// a client that changes its address and its id is still the same connection
static void test_endpoint_moves (void) {

	EndpointTest test;
	endpoint_create (&test, 0);
	test.answer = 100000;

	EndpointClient client;
	endpoint_client (&client, ENDPOINT_TEST_HOST, 4000);
	endpoint_run (&test, &client, 1, 20000);

	client.address = endpoint_address (ENDPOINT_TEST_HOST + 5, 4100);
	QuicConnection *connection = client.connection;
	const u64 last = connection->path->id_sequence;
	test_check_true (quic_ids_take (&connection->ids, &connection->path->id, &connection->path->id_sequence));
	connection->peer_id = connection->path->id;
	connection->peer_sequence = connection->path->id_sequence;
	test_check_unsigned_eq (quic_ids_leave (&connection->ids, last), 0, NULL);
	test_check_unsigned_eq (quic_connection_ping (connection), 0, NULL);

	endpoint_run (&test, &client, 1, test.answer);
	test_check_unsigned_eq (test.opened, 1, NULL);
	test_check_unsigned_eq (test.closed, 0, NULL);

	// inside from outside is not followed
	client.address = endpoint_address (0x7f000001, 4100);
	const QuicEntry *entry = test.endpoint->live.first;
	const u64 opened = entry->connection->opened;
	test_check_unsigned_eq (quic_connection_ping (connection), 0, NULL);
	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	size_t length = 0;
	while (endpoint_client_take (&client, &test, bytes, &length)) (void) endpoint_give (&test, &client.address, bytes, length);
	test_check_true (entry->connection->opened == opened);

	endpoint_client_delete (&client);
	endpoint_delete (&test);

}

#pragma endregion

void quic_tests_endpoint (const TestCertificates *certificates) {

	(void) printf ("Testing QUIC endpoint...\n");

	if (quic_provider_available ()) {
		TlsSettings *server = quic_test_server_settings (certificates);
		TlsSettings *client = quic_test_client_settings (certificates);
		endpoint_server_context = quic_test_context (server, true);
		endpoint_client_context = quic_test_context (client, false);
		tls_settings_delete (server);
		tls_settings_delete (client);

		test_run (test_endpoint_clients);
		test_run (test_endpoint_turns);
		test_run (test_endpoint_unknown);
		test_run (test_endpoint_failed);
		test_run (test_endpoint_limits);
		test_run (test_endpoint_limits_shared);
		test_run (test_endpoint_refused);
		test_run (test_endpoint_blind);
		test_run (test_endpoint_retry);
		test_run (test_endpoint_hellos);
		test_run (test_endpoint_hello_copies);
		test_run (test_endpoint_hello_parts);
		test_run (test_endpoint_address);
		test_run (test_endpoint_places);
		test_run (test_endpoint_keeps);
		test_run (test_endpoint_sites);
		test_run (test_endpoint_site);
		test_run (test_endpoint_site_waits);
		test_run (test_endpoint_hellos_unproved);
		test_run (test_endpoint_hello_room);
		test_run (test_endpoint_closed);
		test_run (test_endpoint_moves);

		cerver_crypto_provider_tls_context_release (endpoint_server_context);
		cerver_crypto_provider_tls_context_release (endpoint_client_context);
	}

}
