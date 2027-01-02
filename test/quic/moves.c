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
#include "quic.h"
#include "side.h"

// a server whose client changes its address: each packet is written here, with the keys of a client that is not asked

#define MOVES_TEST_HOME					1
#define MOVES_TEST_OTHER				2
#define MOVES_TEST_THIRD				3
#define MOVES_TEST_FOURTH				4
#define MOVES_TEST_ROUNDS				50
#define MOVES_TEST_ROUND_TIME			30000

static CryptoTlsContext *moves_server_context = NULL;
static CryptoTlsContext *moves_client_context = NULL;

typedef struct Moves {

	QuicConnection *server;
	QuicConnection *client;
	u64 now;
	u32 made;

	// what the server sent to each address since the last time
	unsigned int count[MOVES_TEST_FOURTH + 1];
	size_t bytes[MOVES_TEST_FOURTH + 1];
	size_t largest[MOVES_TEST_FOURTH + 1];

} Moves;

typedef struct MovesPacket {

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	size_t length;

} MovesPacket;

static struct sockaddr_storage moves_address (const unsigned int host) {

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	struct sockaddr_in *four = (struct sockaddr_in *) &address;
	four->sin_family = AF_INET;
	four->sin_addr.s_addr = htonl (0x0a000000 + host);
	four->sin_port = htons (5000);

	return address;

}

static u8 moves_make_id (void *owner, QuicConnectionId *id, u8 *token) {

	Moves *moves = (Moves *) owner;
	moves->made += 1;

	(void) memset (id, 0, sizeof (QuicConnectionId));
	id->length = QUIC_TEST_ID_LENGTH;
	(void) memset (id->bytes, (int) (0x20 + moves->made), QUIC_TEST_ID_LENGTH);
	(void) memset (token, (int) moves->made, QUIC_RESET_TOKEN_SIZE);

	return 0;

}

#pragma region base

// takes all that the server has to say
static void moves_take (Moves *moves) {

	(void) memset (moves->count, 0, sizeof (moves->count));
	(void) memset (moves->bytes, 0, sizeof (moves->bytes));
	(void) memset (moves->largest, 0, sizeof (moves->largest));

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = bytes;

	unsigned int total = 0;
	while (quic_connection_send (moves->server, &datagram, sizeof (bytes), moves->now)) {
		total += 1;
		test_check_true (total < 100);

		for (unsigned int i = 1; i <= MOVES_TEST_FOURTH; i++) {
			const struct sockaddr_storage address = moves_address (i);
			if (quic_address_equal (&address, &datagram.peer)) {
				moves->count[i] += 1;
				moves->bytes[i] += datagram.length;
				if (datagram.length > moves->largest[i]) moves->largest[i] = datagram.length;
			}
		}
	}

}

static void moves_give (Moves *moves, const unsigned int host, const MovesPacket *packet) {

	MovesPacket copy = *packet;
	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.peer = moves_address (host);
	datagram.local = moves_address (0);
	datagram.data = copy.bytes;
	datagram.length = copy.length;

	quic_connection_receive (moves->server, &datagram, moves->now);

}

// a packet with these frames, for one of the ids of the server; size is 0 for only what they need
static void moves_write (Moves *moves, const size_t id, const QuicFrame *frames, const size_t count, const size_t size, MovesPacket *out) {

	QuicSpace *space = &moves->client->spaces[QUIC_LEVEL_APPLICATION];

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = QUIC_PACKET_TYPE_SHORT;
	test_check_true (moves->server->ids.own[id].active);
	packet.destination = moves->server->ids.own[id].id;

	(void) memset (out, 0, sizeof (MovesPacket));
	const size_t header = quic_packet_header_size (&packet, QUIC_NUMBER_SIZE_MAX);

	QuicWriter payload;
	quic_writer_init (&payload, out->bytes + header, sizeof (out->bytes) - header - QUIC_TAG_SIZE);
	for (size_t i = 0; i < count; i++) test_check_unsigned_eq (quic_frame_write (&payload, &frames[i]), 0, NULL);
	const size_t length = size ? (size - header - QUIC_TAG_SIZE) : payload.length;

	QuicWriter writer;
	quic_writer_init (&writer, out->bytes, header);
	test_check_unsigned_eq (quic_packet_header_write (
		&writer, &packet, space->write.phase, space->next_number, QUIC_NUMBER_SIZE_MAX, length
	), 0, NULL);
	test_check_unsigned_eq (quic_protection_seal (
		&space->write, out->bytes, header - QUIC_NUMBER_SIZE_MAX, QUIC_NUMBER_SIZE_MAX, length, space->next_number
	), 0, NULL);

	space->next_number += 1;
	out->length = header + length + QUIC_TAG_SIZE;

}

static void moves_send (Moves *moves, const unsigned int host, const size_t id, const QuicFrame *frames, const size_t count) {

	MovesPacket packet;
	moves_write (moves, id, frames, count, QUIC_DATAGRAM_SIZE_MIN, &packet);
	moves_give (moves, host, &packet);

}

static QuicFrame moves_frame (const QuicFrameType type, const u8 *data) {

	QuicFrame frame;
	(void) memset (&frame, 0, sizeof (QuicFrame));
	frame.type = type;
	if (data) (void) memcpy (frame.as.path, data, QUIC_PATH_DATA_SIZE);

	return frame;

}

static QuicPath *moves_path (Moves *moves, const unsigned int host) {

	const struct sockaddr_storage address = moves_address (host);

	QuicPath *path = NULL;
	for (size_t i = 0; (i < QUIC_PATHS_MAX) && !path; i++) {
		if (moves->server->paths[i].used && quic_address_equal (&moves->server->paths[i].peer, &address)) path = &moves->server->paths[i];
	}
	test_check_ptr (path);

	return path;

}

// the answer to the last challenge of an address
static QuicFrame moves_answer (Moves *moves, const unsigned int host) {

	const QuicPath *path = moves_path (moves, host);
	test_check_true (path->challenge_count > 0);

	return moves_frame (
		QUIC_FRAME_TYPE_PATH_RESPONSE, path->challenges[(path->challenge_count - 1) % QUIC_PATH_CHALLENGES_MAX].data
	);

}

static void moves_check_at (Moves *moves, const unsigned int host, const QuicPathState state) {

	const struct sockaddr_storage address = moves_address (host);
	const QuicPath *path = moves->server->path;

	test_check_int_eq (moves->server->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);
	test_check_true (path->used);
	test_check_true (quic_address_equal (&path->peer, &address));
	test_check_int_eq (path->state, state, NULL);

}

// empty: the client has an id without bytes
static void moves_create (Moves *moves, const bool empty) {

	(void) memset (moves, 0, sizeof (Moves));
	moves->now = 1;

	QuicParameters parameters;
	quic_parameters_init (&parameters);

	u8 bytes[QUIC_TEST_ID_LENGTH];
	QuicConnectionOptions options;
	(void) memset (&options, 0, sizeof (QuicConnectionOptions));
	options.context = moves_client_context;
	options.parameters = &parameters;
	options.server_name = QUIC_TEST_SERVER_NAME;
	(void) memset (bytes, 1, sizeof (bytes));
	test_check_unsigned_eq (quic_connection_id_set (&options.own_id, bytes, empty ? 0 : sizeof (bytes)), 0, NULL);
	(void) memset (bytes, 3, sizeof (bytes));
	test_check_unsigned_eq (quic_connection_id_set (&options.original_id, bytes, sizeof (bytes)), 0, NULL);
	options.peer = moves_address (0);
	options.local = moves_address (MOVES_TEST_HOME);
	moves->client = quic_connection_create (&options);
	test_check_ptr (moves->client);

	const QuicIdsOwner ids = { moves, moves_make_id, NULL };
	options.context = moves_server_context;
	options.server = true;
	options.server_name = NULL;
	options.peer_id = options.own_id;
	(void) memset (bytes, 2, sizeof (bytes));
	test_check_unsigned_eq (quic_connection_id_set (&options.own_id, bytes, sizeof (bytes)), 0, NULL);
	options.peer = moves_address (MOVES_TEST_HOME);
	options.local = moves_address (0);
	options.ids = &ids;
	moves->server = quic_connection_create (&options);
	test_check_ptr (moves->server);

	for (unsigned int i = 0; i < MOVES_TEST_ROUNDS; i++) {
		QuicConnection *sides[] = { moves->client, moves->server };
		for (unsigned int from = 0; from < 2; from++) {
			u8 data[QUIC_DATAGRAM_SIZE_MIN];
			Datagram datagram;
			(void) memset (&datagram, 0, sizeof (Datagram));
			datagram.data = data;
			while (quic_connection_send (sides[from], &datagram, sizeof (data), moves->now)) {
				datagram.peer = sides[!from]->path->peer;
				datagram.local = sides[!from]->path->local;
				quic_connection_receive (sides[!from], &datagram, moves->now);
			}
		}
		moves->now += MOVES_TEST_ROUND_TIME;
	}

	test_check_int_eq (moves->client->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);
	moves_check_at (moves, MOVES_TEST_HOME, QUIC_PATH_STATE_VALID);
	test_check_true (moves->server->ids.own[1].active);

}

static void moves_delete (Moves *moves) {

	quic_connection_delete (moves->server);
	quic_connection_delete (moves->client);

}

// nothing arrives until the server is back in the last address that was proved
static size_t moves_wait_back (Moves *moves, const unsigned int host, const unsigned int back) {

	size_t bytes = 0;
	unsigned int rounds = 0;
	while (!quic_address_equal (&moves->server->path->peer, &moves->server->measured) && (rounds < 1000)) {
		moves_take (moves);
		bytes += moves->bytes[host];

		const u64 time = quic_connection_deadline (moves->server);
		test_check_true (time != QUIC_TIME_NEVER);
		if (time > moves->now) moves->now = time;
		rounds += 1;
	}

	test_check_true (rounds > 1);
	moves_check_at (moves, back, QUIC_PATH_STATE_VALID);

	return bytes;

}

#pragma endregion

#pragma region tests

// to another address and back, where the packet that comes back also answers the challenge of its address
static void test_moves_back (void) {

	Moves moves;
	moves_create (&moves, false);

	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &ping, 1);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_UNKNOWN);
	test_check_true (moves.server->path->validating);
	test_check_ptr (moves.server->proved);
	test_check_true (moves.server->proved == moves_path (&moves, MOVES_TEST_HOME));

	// the two are asked, and the new one has its limit
	moves_take (&moves);
	test_check_true (moves.count[MOVES_TEST_HOME] == 1);
	test_check_true (moves.count[MOVES_TEST_OTHER] >= 1);
	test_check_true (moves.bytes[MOVES_TEST_OTHER] <= (3 * QUIC_DATAGRAM_SIZE_MIN));

	const QuicFrame other = moves_answer (&moves, MOVES_TEST_OTHER);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &other, 1);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_VALID);
	test_check_true (moves.server->proved == moves.server->path);

	const QuicFrame both[] = { moves_answer (&moves, MOVES_TEST_HOME), ping };
	moves_send (&moves, MOVES_TEST_HOME, 0, both, 2);
	moves_check_at (&moves, MOVES_TEST_HOME, QUIC_PATH_STATE_VALID);
	test_check_true (moves.server->path->has_id);
	test_check_true (moves.server->proved == moves.server->path);

	moves_take (&moves);
	test_check_unsigned_eq (quic_connection_ping (moves.server), 0, NULL);
	moves_take (&moves);
	test_check_true (moves.count[MOVES_TEST_HOME] >= 1);

	moves_delete (&moves);

}

// a client that also changed the id, and did not give another one: nothing is sent until it gives it
static void test_moves_no_id (void) {

	Moves moves;
	moves_create (&moves, false);

	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	moves_send (&moves, MOVES_TEST_OTHER, 1, &ping, 1);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_UNKNOWN);
	test_check_false (moves.server->path->has_id);
	test_check_true (moves.server->peer_id.length > 0);
	moves_take (&moves);
	test_check_unsigned_eq (moves.count[MOVES_TEST_OTHER], 0, NULL);

	QuicFrame id = moves_frame (QUIC_FRAME_TYPE_NEW_CONNECTION_ID, NULL);
	id.as.id.sequence = 1;
	id.as.id.id.length = QUIC_TEST_ID_LENGTH;
	(void) memset (id.as.id.id.bytes, 0x77, QUIC_TEST_ID_LENGTH);
	moves_send (&moves, MOVES_TEST_OTHER, 1, &id, 1);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_UNKNOWN);
	test_check_true (moves.server->path->has_id);
	test_check_true (moves.server->peer_id.bytes[0] == 0x77);
	moves_take (&moves);
	test_check_true (moves.count[MOVES_TEST_OTHER] >= 1);

	moves_delete (&moves);

}

static void test_moves_empty_id (void) {

	Moves moves;
	moves_create (&moves, true);

	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	moves_send (&moves, MOVES_TEST_OTHER, 1, &ping, 1);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_UNKNOWN);
	moves_take (&moves);
	test_check_true (moves.count[MOVES_TEST_OTHER] >= 1);

	const QuicFrame answer = moves_answer (&moves, MOVES_TEST_OTHER);
	moves_send (&moves, MOVES_TEST_OTHER, 1, &answer, 1);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_VALID);

	moves_delete (&moves);

}

// a client that only looks whether another address works stays where it was; so does one whose old packet comes late
static void test_moves_probe (void) {

	Moves moves;
	moves_create (&moves, false);

	const u8 data[QUIC_PATH_DATA_SIZE] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	const QuicFrame challenge = moves_frame (QUIC_FRAME_TYPE_PATH_CHALLENGE, data);
	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);

	moves_send (&moves, MOVES_TEST_OTHER, 0, &challenge, 1);
	moves_check_at (&moves, MOVES_TEST_HOME, QUIC_PATH_STATE_VALID);
	moves_take (&moves);
	test_check_unsigned_eq (moves.count[MOVES_TEST_OTHER], 1, NULL);
	test_check_true (moves.largest[MOVES_TEST_OTHER] == QUIC_DATAGRAM_SIZE_MIN);

	MovesPacket old;
	moves_write (&moves, 0, &ping, 1, QUIC_DATAGRAM_SIZE_MIN, &old);
	moves_send (&moves, MOVES_TEST_HOME, 0, &ping, 1);
	moves_give (&moves, MOVES_TEST_OTHER, &old);
	moves_check_at (&moves, MOVES_TEST_HOME, QUIC_PATH_STATE_VALID);

	moves_delete (&moves);

}

// an address that never answers is left, also when it goes on sending nothing, and the last one that was proved is back
static void test_moves_silent (void) {

	Moves moves;
	moves_create (&moves, false);

	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &ping, 1);

	test_check_true (moves_wait_back (&moves, MOVES_TEST_OTHER, MOVES_TEST_HOME) <= (3 * QUIC_DATAGRAM_SIZE_MIN));
	test_check_unsigned_eq (moves.server->recovery.generation, 1, NULL);

	moves_delete (&moves);

}

// all the challenges of a true address are lost: it has the same id when the client is heard there again
static void test_moves_again (void) {

	Moves moves;
	moves_create (&moves, false);

	QuicFrame id = moves_frame (QUIC_FRAME_TYPE_NEW_CONNECTION_ID, NULL);
	id.as.id.sequence = 1;
	id.as.id.id.length = QUIC_TEST_ID_LENGTH;
	(void) memset (id.as.id.id.bytes, 0x77, QUIC_TEST_ID_LENGTH);
	moves_send (&moves, MOVES_TEST_HOME, 0, &id, 1);

	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	moves_send (&moves, MOVES_TEST_OTHER, 1, &ping, 1);
	(void) moves_wait_back (&moves, MOVES_TEST_OTHER, MOVES_TEST_HOME);

	moves_send (&moves, MOVES_TEST_OTHER, 1, &ping, 1);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_UNKNOWN);
	test_check_true (moves.server->path->has_id);
	test_check_true (moves.server->peer_id.bytes[0] == 0x77);
	moves_take (&moves);
	test_check_true (moves.count[MOVES_TEST_OTHER] >= 1);

	const QuicFrame answer = moves_answer (&moves, MOVES_TEST_OTHER);
	moves_send (&moves, MOVES_TEST_OTHER, 1, &answer, 1);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_VALID);

	moves_delete (&moves);

}

// false addresses that never answer have all the places: they do not stop the true one, & leave when it is proved
static void test_moves_false (void) {

	Moves moves;
	moves_create (&moves, false);

	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &ping, 1);
	(void) moves_wait_back (&moves, MOVES_TEST_OTHER, MOVES_TEST_HOME);
	moves_send (&moves, MOVES_TEST_THIRD, 0, &ping, 1);
	(void) moves_wait_back (&moves, MOVES_TEST_THIRD, MOVES_TEST_HOME);
	for (size_t i = 0; i < QUIC_PATHS_MAX; i++) test_check_true (moves.server->paths[i].used);

	moves_send (&moves, MOVES_TEST_FOURTH, 0, &ping, 1);
	moves_check_at (&moves, MOVES_TEST_FOURTH, QUIC_PATH_STATE_UNKNOWN);
	moves_take (&moves);

	const QuicFrame answer = moves_answer (&moves, MOVES_TEST_FOURTH);
	moves_send (&moves, MOVES_TEST_FOURTH, 0, &answer, 1);
	moves_check_at (&moves, MOVES_TEST_FOURTH, QUIC_PATH_STATE_VALID);
	for (size_t i = 0; i < QUIC_PATHS_MAX; i++) {
		test_check_true (!moves.server->paths[i].used || (moves.server->paths[i].state == QUIC_PATH_STATE_VALID));
	}

	moves_delete (&moves);

}

// the client moved and answers, but a copy of a newer packet came first from an address that nobody reads: when that one
// does not answer, the connection is back in the last one that did
static void test_moves_overtaken (void) {

	Moves moves;
	moves_create (&moves, false);

	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &ping, 1);
	moves_take (&moves);
	const QuicFrame answer = moves_answer (&moves, MOVES_TEST_OTHER);

	moves_send (&moves, MOVES_TEST_THIRD, 0, &ping, 1);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &answer, 1);
	moves_check_at (&moves, MOVES_TEST_THIRD, QUIC_PATH_STATE_UNKNOWN);
	test_check_true (moves.server->proved == moves_path (&moves, MOVES_TEST_OTHER));

	(void) moves_wait_back (&moves, MOVES_TEST_THIRD, MOVES_TEST_OTHER);

	moves_delete (&moves);

}

// an address that the client only asked about is not where it goes back
static void test_moves_asked (void) {

	Moves moves;
	moves_create (&moves, false);

	const u8 data[QUIC_PATH_DATA_SIZE] = { 5 };
	const QuicFrame challenge = moves_frame (QUIC_FRAME_TYPE_PATH_CHALLENGE, data);
	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &challenge, 1);
	moves_take (&moves);

	const QuicFrame answer = moves_answer (&moves, MOVES_TEST_OTHER);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &answer, 1);
	moves_check_at (&moves, MOVES_TEST_HOME, QUIC_PATH_STATE_VALID);
	test_check_true (moves.server->proved == moves.server->path);

	moves_send (&moves, MOVES_TEST_THIRD, 0, &ping, 1);
	(void) moves_wait_back (&moves, MOVES_TEST_THIRD, MOVES_TEST_HOME);

	moves_delete (&moves);

}

// a copy of a packet is not a sign that the client is there, and one that comes late does not change the id of its address
static void test_moves_copies (void) {

	Moves moves;
	moves_create (&moves, false);

	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	MovesPacket packet;
	MovesPacket late;
	moves_write (&moves, 0, &ping, 1, QUIC_DATAGRAM_SIZE_MIN, &late);
	moves_write (&moves, 1, &ping, 1, QUIC_DATAGRAM_SIZE_MIN, &packet);

	moves_give (&moves, MOVES_TEST_HOME, &packet);
	const u64 start = moves.server->idle_start;
	test_check_true (start == moves.now);
	test_check_true (moves.server->path->own_sequence == 1);

	moves.now += 1000;
	moves_give (&moves, MOVES_TEST_HOME, &packet);
	test_check_true (moves.server->idle_start == start);

	moves_give (&moves, MOVES_TEST_HOME, &late);
	test_check_true (moves.server->idle_start == moves.now);
	test_check_true (moves.server->path->own_sequence == 1);

	moves_delete (&moves);

}

// a small datagram only has a small challenge: its answer proves the address, and a full one asks for the size
static void test_moves_small (void) {

	Moves moves;
	moves_create (&moves, false);

	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	MovesPacket small;
	moves_write (&moves, 0, &ping, 1, 60, &small);
	moves_give (&moves, MOVES_TEST_OTHER, &small);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_UNKNOWN);

	moves_take (&moves);
	test_check_unsigned_eq (moves.count[MOVES_TEST_OTHER], 1, NULL);
	test_check_true (moves.bytes[MOVES_TEST_OTHER] <= 180);

	QuicFrame answer = moves_answer (&moves, MOVES_TEST_OTHER);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &answer, 1);
	moves_check_at (&moves, MOVES_TEST_OTHER, QUIC_PATH_STATE_VALID);
	test_check_true (moves.server->path->validating);

	moves_take (&moves);
	test_check_true (moves.largest[MOVES_TEST_OTHER] == QUIC_DATAGRAM_SIZE_MIN);
	answer = moves_answer (&moves, MOVES_TEST_OTHER);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &answer, 1);
	test_check_false (moves.server->path->validating);

	moves_delete (&moves);

}

// a packet that has no place for its address, and that is the first one of the next keys: this side also changes its own
static void test_moves_refused (void) {

	Moves moves;
	moves_create (&moves, false);

	const u8 data[QUIC_PATH_DATA_SIZE] = { 9 };
	const QuicFrame challenge = moves_frame (QUIC_FRAME_TYPE_PATH_CHALLENGE, data);
	const QuicFrame ping = moves_frame (QUIC_FRAME_TYPE_PING, NULL);
	moves_send (&moves, MOVES_TEST_OTHER, 0, &challenge, 1);
	moves_send (&moves, MOVES_TEST_THIRD, 0, &challenge, 1);

	test_check_unsigned_eq (quic_keys_update (
		&moves.client->spaces[QUIC_LEVEL_APPLICATION].write, moves.client->spaces[QUIC_LEVEL_APPLICATION].next_number
	), 0, NULL);
	const QuicSpace *space = &moves.server->spaces[QUIC_LEVEL_APPLICATION];
	const bool phase = space->write.phase;

	moves_send (&moves, MOVES_TEST_FOURTH, 0, &ping, 1);
	moves_check_at (&moves, MOVES_TEST_HOME, QUIC_PATH_STATE_VALID);
	test_check_true (space->write.phase != phase);

	// after some time the oldest one that is not needed leaves its place
	moves.now += 1000000;
	moves_send (&moves, MOVES_TEST_FOURTH, 0, &ping, 1);
	moves_check_at (&moves, MOVES_TEST_FOURTH, QUIC_PATH_STATE_UNKNOWN);

	moves_delete (&moves);

}

#pragma endregion

void quic_tests_moves (const TestCertificates *certificates) {

	(void) printf ("Testing QUIC moves...\n");

	if (quic_provider_available ()) {
		TlsSettings *server = quic_test_server_settings (certificates);
		TlsSettings *client = quic_test_client_settings (certificates);
		moves_server_context = quic_test_context (server, true);
		moves_client_context = quic_test_context (client, false);
		tls_settings_delete (server);
		tls_settings_delete (client);

		test_run (test_moves_back);
		test_run (test_moves_no_id);
		test_run (test_moves_empty_id);
		test_run (test_moves_probe);
		test_run (test_moves_silent);
		test_run (test_moves_again);
		test_run (test_moves_false);
		test_run (test_moves_overtaken);
		test_run (test_moves_asked);
		test_run (test_moves_copies);
		test_run (test_moves_small);
		test_run (test_moves_refused);

		cerver_crypto_provider_tls_context_release (moves_server_context);
		cerver_crypto_provider_tls_context_release (moves_client_context);
	}

}
