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

#define NETWORK_TEST_STREAMS			4
#define NETWORK_TEST_STREAM_SIZE		50000
#define NETWORK_TEST_WINDOW				65536
#define NETWORK_TEST_DATA				131072

#define NETWORK_TEST_SECOND				((u64) 1000000)
#define NETWORK_TEST_DELAY				20000
#define NETWORK_TEST_BYTE_TIME			1
#define NETWORK_TEST_QUEUE_TIME			60000
#define NETWORK_TEST_AMPLIFICATION		3
#define NETWORK_TEST_ADDRESSES			64
#define NETWORK_TEST_SERVER				0x0a000001
#define NETWORK_TEST_CLIENT				0x0a000100
#define NETWORK_TEST_VICTIM				0x0a00ff00
#define NETWORK_TEST_PORT				5000
#define NETWORK_TEST_PING_TIME			5000000
// where the counter of an id is
#define NETWORK_TEST_ID_COUNTER			4
#define NETWORK_TEST_FLIGHTS			2048
#define NETWORK_TEST_TURNS				2000000
#define NETWORK_TEST_SAME_TIME			10000
// the seconds after which a seed is said, without a failure
#define NETWORK_TEST_SLOW				60

#define NETWORK_TEST_CERTIFICATE_SIZE	160000
#define NETWORK_TEST_NEVER				((unsigned int) -1)

// the seeds of each loss, or the ones of QUIC_SEEDS
#define NETWORK_TEST_SEEDS				12

static CryptoTlsContext *network_server_context = NULL;
static CryptoTlsContext *network_client_context = NULL;

// the bytes of the certificates that a side sends, when they are not small: the tickets of a server have the one of its client
static u64 network_certificates_size = 0;

typedef struct NetworkOptions {

	u32 seed;
	// of each 100 datagrams
	u32 loss;
	u32 repeated;
	// the most that a datagram waits more than the others: they change their order
	u32 jitter;
	// the datagrams that are lost, by their number from the first one
	unsigned int first_lost;
	unsigned int second_lost;
	// nothing arrives between these times
	u64 dark_start;
	u64 dark_end;
	// only what the client sends
	bool dark_client;

	size_t stream_size;
	u64 time_limit;
	// what the two say that they can wait to acknowledge, in milliseconds, 0 for the default
	u64 ack_delay;

	// the client changes its address this many times, and each how long; the port alone, or also the address
	unsigned int moves;
	u64 move_time;
	bool move_network;
	// it also changes the id of its server, as the ones that move on purpose
	bool move_id;
	// each so many datagrams of the client, a copy gets to the server first from an address that nobody reads
	unsigned int forged;
	// of each 100 datagrams with a mark of ECN, the ones that find a congestion
	u32 congested;
	// the network takes the marks away: of all the datagrams, or of each so many
	bool unmarked;
	unsigned int unmarked_each;
	// it loses all the datagrams with a mark
	bool marked_lost;

} NetworkOptions;

typedef struct NetworkFlight {

	u64 time;
	unsigned int to;
	// the address of the client: the one that sent it, or the one that gets it
	struct sockaddr_storage client;
	u8 ecn;
	// the addresses where the client already read something when it sent it, a bit for each one: an answer can leave from
	// another address, and it also proves the one that it read in (RFC 9000 section 8.2.3)
	u64 proves;
	size_t length;
	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];

} NetworkFlight;

typedef struct NetworkSide {

	QuicConnection *connection;

	QuicStream *streams[NETWORK_TEST_STREAMS];
	u64 written[NETWORK_TEST_STREAMS];
	size_t count;
	size_t ended;

	// when the link of what this side sends is free again
	u64 link_time;
	u64 bytes;
	unsigned int probes;
	// the most packets that it remembered, and its smallest window
	size_t most_sent;
	u64 least_window;

} NetworkSide;

// what went between the server and an address of its client, by the network and not by the count of the server
typedef struct NetworkAddress {

	struct sockaddr_storage address;
	u64 heard;
	u64 sent;
	// the client read something in it
	bool read;
	// what the client sent after that got to the server: it could answer
	bool proved;

} NetworkAddress;

typedef struct Network {

	const NetworkOptions *options;

	u32 random;
	u64 now;
	NetworkSide sides[2];

	NetworkFlight *flights;
	size_t n_flights;

	unsigned int datagrams;
	unsigned int queue_lost;

	NetworkAddress addresses[NETWORK_TEST_ADDRESSES];
	size_t n_addresses;
	// the one of the client, and the one that nobody reads
	size_t address;
	size_t victim;
	unsigned int moved;
	u64 next_move;
	// a client that moved & waits says that it is there from time to time, 0 before it moves
	u64 next_ping;
	unsigned int client_sent;
	unsigned int marked;
	unsigned int congested;
	// when the two sides ended the handshake
	u64 confirmed;

} Network;

static u32 network_random (Network *network, const u32 limit) {

	network->random = (network->random * 1664525) + 1013904223;

	return (network->random >> 8) % limit;

}

static u8 network_byte (const u64 id, const u64 offset, const unsigned int side) {

	return (u8) ((id * 31) + (offset * 7) + (offset >> 8) + (side * 101));

}

static struct sockaddr_storage network_make_address (const u32 host, const u16 port) {

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	struct sockaddr_in *four = (struct sockaddr_in *) &address;
	four->sin_family = AF_INET;
	four->sin_addr.s_addr = htonl (host);
	four->sin_port = htons (port);

	return address;

}

// the ids of a side are a counter: the same seed always has the same run
static u8 network_make_id (void *owner, QuicConnectionId *id, u8 *token) {

	u32 *counter = (u32 *) owner;
	*counter += 1;

	id->length = QUIC_TEST_ID_LENGTH;
	(void) memset (id->bytes, 9, QUIC_TEST_ID_LENGTH);
	(void) memcpy (id->bytes + NETWORK_TEST_ID_COUNTER, counter, sizeof (u32));
	(void) memset (token, 0, QUIC_RESET_TOKEN_SIZE);
	(void) memcpy (token, counter, sizeof (u32));

	return 0;

}

static u32 network_ids[2] = { 0, 0 };

static QuicConnection *network_side (
	CryptoTlsContext *context, const QuicConnection *client, const u32 seed, const u64 ack_delay
) {

	QuicParameters parameters;
	quic_parameters_init (&parameters);
	parameters.data = NETWORK_TEST_DATA;
	parameters.stream_data_bidi_local = NETWORK_TEST_WINDOW;
	parameters.stream_data_bidi_remote = NETWORK_TEST_WINDOW;
	parameters.streams_bidi = NETWORK_TEST_STREAMS;
	quic_parameters_mark (&parameters, QUIC_PARAMETER_DATA);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_REMOTE);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAMS_BIDI);

	if (ack_delay) {
		parameters.ack_delay = ack_delay;
		quic_parameters_mark (&parameters, QUIC_PARAMETER_ACK_DELAY);
	}

	QuicConnectionOptions options;
	(void) memset (&options, 0, sizeof (QuicConnectionOptions));
	options.context = context;
	options.parameters = &parameters;
	options.skip_seed = seed;

	u32 *counter = &network_ids[client ? 1 : 0];
	*counter = client ? 0x80000000 : 0;
	const QuicIdsOwner ids = { counter, network_make_id, NULL };
	options.ids = &ids;

	options.peer = client ? network_make_address (NETWORK_TEST_CLIENT, NETWORK_TEST_PORT) : network_make_address (NETWORK_TEST_SERVER, 443);
	options.local = client ? network_make_address (NETWORK_TEST_SERVER, 443) : network_make_address (NETWORK_TEST_CLIENT, NETWORK_TEST_PORT);

	const u8 own[] = { 5, 5, 5, 5, 5, 5, 5, 5 };
	const u8 other[] = { 3, 3, 3, 3, 3, 3, 3, 3 };
	const u8 original[] = { 1, 1, 1, 1, 1, 1, 1, 1 };
	test_check_unsigned_eq (quic_connection_id_set (&options.own_id, client ? own : other, sizeof (own)), 0, NULL);
	test_check_unsigned_eq (quic_connection_id_set (&options.original_id, original, sizeof (original)), 0, NULL);

	if (client) {
		options.server = true;
		options.peer_id = client->own_id;
	}

	else options.server_name = QUIC_TEST_SERVER_NAME;

	QuicConnection *connection = quic_connection_create (&options);
	test_check_ptr (connection);

	return connection;

}

// what a side has in the network, by its packets and not by its own count
static u64 network_level_in_flight (const QuicConnection *connection, const int level, const bool eliciting) {

	u64 bytes = 0;
	const QuicSent *sent = &connection->spaces[level].sent;
	for (size_t i = 0; i < sent->count; i++) {
		const QuicSentPacket *packet = &sent->packets[(sent->start + i) & (sent->size - 1)];
		const bool counts = (packet->generation == connection->recovery.generation);
		if (counts && (packet->state == QUIC_SENT_STATE_SENT) && (packet->eliciting || !eliciting)) bytes += packet->size;
	}

	return bytes;

}

static u64 network_in_flight (const QuicConnection *connection, const bool eliciting) {

	u64 bytes = 0;
	for (int level = 0; level < QUIC_LEVEL_COUNT; level++) bytes += network_level_in_flight (connection, level, eliciting);

	return bytes;

}

static void network_put (Network *network, const unsigned int to, const NetworkFlight *sent, const u64 time) {

	test_check_true (network->n_flights < NETWORK_TEST_FLIGHTS);

	NetworkFlight *flight = &network->flights[network->n_flights];
	*flight = *sent;
	flight->time = time;
	flight->to = to;
	network->n_flights += 1;

}

static NetworkAddress *network_address_of (Network *network, const struct sockaddr_storage *address) {

	NetworkAddress *found = NULL;
	for (size_t i = 0; (i < network->n_addresses) && !found; i++) {
		if (quic_address_equal (&network->addresses[i].address, address)) found = &network->addresses[i];
	}

	return found;

}

static size_t network_add_address (Network *network, const u32 host, const u16 port) {

	test_check_true (network->n_addresses < NETWORK_TEST_ADDRESSES);

	NetworkAddress *address = &network->addresses[network->n_addresses];
	(void) memset (address, 0, sizeof (NetworkAddress));
	address->address = network_make_address (host, port);
	network->n_addresses += 1;

	return network->n_addresses - 1;

}

static void network_say (const Network *network) {

	(void) fprintf (
		stderr, "seed %u, loss %u, lost %u and %u: time %llu, %u datagrams\n",
		network->options->seed, network->options->loss, network->options->first_lost, network->options->second_lost,
		(unsigned long long) network->now, network->datagrams
	);

	for (unsigned int i = 0; i < 2; i++) {
		const NetworkSide *side = &network->sides[i];
		const QuicConnection *connection = side->connection;
		(void) fprintf (
			stderr, "side %u: state %d, %u ended, window %llu, in flight %llu, probes %u, deadline %llu\n",
			i, (int) connection->state, (unsigned int) side->ended,
			(unsigned long long) connection->recovery.congestion.window,
			(unsigned long long) connection->recovery.congestion.in_flight,
			connection->recovery.probes, (unsigned long long) quic_connection_deadline (connection)
		);

		for (int level = 0; level < QUIC_LEVEL_COUNT; level++) {
			const QuicSpace *space = &connection->spaces[level];
			(void) fprintf (
				stderr, "\tlevel %d: read %d, write %d, ended %d, next %llu, waiting %u, remembered %u, crypto %llu of %llu, lost %u\n",
				level, space->read.ready, space->write.ready, space->discarded, (unsigned long long) space->next_number,
				(unsigned int) space->sent.waiting, (unsigned int) space->sent.count,
				(unsigned long long) space->crypto.output.sent, (unsigned long long) space->crypto.output.end,
				(unsigned int) space->crypto.output.lost.count
			);
		}

		for (size_t place = 0; place < QUIC_PATHS_MAX; place++) {
			const QuicPath *path = &connection->paths[place];
			if (path->used) (void) fprintf (
				stderr, "\tpath to port %u%s%s: state %d, id %d %llu, left %d, asking %d, received %llu, sent %llu\n",
				ntohs (((const struct sockaddr_in *) &path->peer)->sin_port), (path == connection->path) ? ", in use" : "",
				(path == connection->proved) ? ", proved" : "", (int) path->state, path->has_id,
				(unsigned long long) path->id_sequence, path->left, path->validating,
				(unsigned long long) path->received, (unsigned long long) path->sent
			);
		}

		for (size_t place = 0; place < QUIC_IDS_MAX; place++) (void) fprintf (
			stderr, "\tid %zu: own %llu (active %d, waits %d), of the peer %llu (active %d, used %d), retired %llu (active %d, waits %d)\n",
			place, (unsigned long long) connection->ids.own[place].sequence, connection->ids.own[place].active,
			connection->ids.own[place].due, (unsigned long long) connection->ids.peer[place].sequence,
			connection->ids.peer[place].active, connection->ids.peer[place].used,
			(unsigned long long) connection->ids.retired[place].sequence, connection->ids.retired[place].active,
			connection->ids.retired[place].due
		);
	}

	(void) fprintf (
		stderr, "the client is at port %u, after %u moves\n",
		ntohs (((const struct sockaddr_in *) &network->addresses[network->address].address)->sin_port), network->moved
	);

}

// a datagram enters its link: it can be lost, wait in the queue, or arrive twice
static void network_send (Network *network, const unsigned int from, NetworkFlight *sent) {

	const NetworkOptions *options = network->options;
	NetworkSide *side = &network->sides[from];
	const size_t length = sent->length;

	const unsigned int number = network->datagrams;
	network->datagrams += 1;
	side->bytes += length;

	bool gone = false;
	if (from) {
		// the server does not know who is in an address until it answers (RFC 9000 sections 8.1 and 9.3.1)
		NetworkAddress *address = network_address_of (network, &sent->client);
		test_check_ptr (address);
		address->sent += length;

		const bool within = address->proved || (address->sent <= (address->heard * NETWORK_TEST_AMPLIFICATION));
		if (!within) {
			network_say (network);
			(void) fprintf (
				stderr, "address %zu of %zu (in use %zu): heard %llu, sent %llu, state %d\n", (size_t) (address - network->addresses),
				network->n_addresses, network->address, (unsigned long long) address->heard, (unsigned long long) address->sent,
				(int) side->connection->path->state
			);
		}
		test_check (within, "the server sent more than three times what came from an address");

		gone = (address != &network->addresses[network->address]);
	}

	else {
		sent->client = network->addresses[network->address].address;
		sent->proves = 0;
		for (size_t i = 0; i < network->n_addresses; i++) {
			if (network->addresses[i].read) sent->proves |= ((u64) 1) << i;
		}
		network->client_sent += 1;
	}

	if (sent->ecn) {
		network->marked += 1;
		if (options->unmarked || (options->unmarked_each && !(network->marked % options->unmarked_each))) sent->ecn = 0;
		else if (network_random (network, 100) < options->congested) {
			sent->ecn = 3;
			network->congested += 1;
		}
	}

	const bool dark = (network->now >= options->dark_start) && (network->now < options->dark_end)
		&& (!options->dark_client || !from);
	const bool lost = dark || (options->marked_lost && sent->ecn) || (network_random (network, 100) < options->loss)
		|| (number == options->first_lost) || (number == options->second_lost);

	if (side->link_time < network->now) side->link_time = network->now;

	if ((side->link_time - network->now) > NETWORK_TEST_QUEUE_TIME) network->queue_lost += 1;

	else {
		side->link_time += length * NETWORK_TEST_BYTE_TIME;

		if (!lost && !gone) {
			u64 time = side->link_time + NETWORK_TEST_DELAY;
			if (options->jitter) time += network_random (network, options->jitter);
			network_put (network, !from, sent, time);

			if (network_random (network, 100) < options->repeated) network_put (network, !from, sent, time + NETWORK_TEST_DELAY);

			if (!from && options->forged && !(network->client_sent % options->forged)) {
				NetworkFlight copy = *sent;
				copy.client = network->addresses[network->victim].address;
				network_put (network, 1, &copy, network->now + 1);
			}
		}
	}

}

// the bytes that the streams of a connection keep
static u64 network_held (const QuicStreams *streams) {

	u64 held = 0;
	for (size_t i = 0; i < streams->size; i++) {
		for (const QuicStream *stream = streams->table[i]; stream; stream = stream->next) {
			if (!stream->reset) held += stream->output.end - stream->output.base;
		}
	}

	return held;

}

static void network_check_side (NetworkSide *side) {

	const QuicConnection *connection = side->connection;

	const size_t count = connection->spaces[QUIC_LEVEL_APPLICATION].sent.count;
	if (count > side->most_sent) side->most_sent = count;

	const u64 window = connection->recovery.congestion.window;
	if (!side->least_window || (window < side->least_window)) side->least_window = window;

	if (connection->error) (void) fprintf (
		stderr, "error 0x%llx, frame 0x%llx\n",
		(unsigned long long) connection->error, (unsigned long long) connection->error_frame
	);

	test_check_true (connection->error == 0);
	test_check_true (connection->state < QUIC_CONNECTION_STATE_CLOSING);
	test_check_true (network_in_flight (connection, false) == connection->recovery.congestion.in_flight);
	test_check_true (network_held (&connection->streams) == connection->streams.held);

}

// the clock of a side: every probe that it starts counts
static void network_expire (const Network *network, NetworkSide *side) {

	const unsigned int probes = side->connection->recovery.probes;
	quic_connection_expire (side->connection, network->now);
	if (side->connection->recovery.probes > probes) side->probes += 1;

}

static void network_flush (Network *network, const unsigned int from) {

	NetworkSide *side = &network->sides[from];
	QuicConnection *connection = side->connection;

	bool more = true;
	while (more) {
		NetworkFlight flight;
		(void) memset (&flight, 0, sizeof (NetworkFlight));
		Datagram datagram;
		(void) memset (&datagram, 0, sizeof (Datagram));
		datagram.data = flight.bytes;

		// the clock of the side can start a probe: it moves before the check
		network_expire (network, side);

		bool probing = false;
		for (int level = 0; level < QUIC_LEVEL_COUNT; level++) probing = probing || connection->spaces[level].probes_due;

		u64 levels[QUIC_LEVEL_COUNT];
		for (int level = 0; level < QUIC_LEVEL_COUNT; level++) levels[level] = network_level_in_flight (connection, level, false);
		const u64 asked = network_in_flight (connection, true);
		const u64 window = connection->recovery.congestion.window;
		const size_t length = quic_connection_send (connection, &datagram, sizeof (flight.bytes), network->now) ? datagram.length : 0;
		flight.length = length;
		flight.ecn = datagram.ecn;
		if (from) flight.client = datagram.peer;

		network_check_side (side);

		// only a probe passes the window, or an ACK of a client that has to fill its first datagrams
		if ((network_in_flight (connection, true) > asked) && !probing) {
			// the first packet of a level can end the one before it, whose packets do not count anymore
			u64 before = 0;
			for (int level = 0; level < QUIC_LEVEL_COUNT; level++) {
				if (!connection->spaces[level].discarded) before += levels[level];
			}

			const bool fits = ((before + QUIC_DATAGRAM_SIZE_MIN) <= window);
			if (!fits) {
				network_say (network);
				(void) fprintf (
					stderr, "side %u passed its window of %llu with %llu\n",
					from, (unsigned long long) window, (unsigned long long) before
				);
			}
			test_check_true (fits);
		}

		if (length) network_send (network, from, &flight);
		more = (length > 0);
	}

}

static void network_work (Network *network, const unsigned int index) {

	NetworkSide *side = &network->sides[index];
	const size_t size = network->options->stream_size;

	if (side->connection->state >= QUIC_CONNECTION_STATE_COMPLETE) {
		while (!index && (side->count < NETWORK_TEST_STREAMS)) {
			side->streams[side->count] = quic_streams_open (&side->connection->streams, true);
			test_check_ptr (side->streams[side->count]);
			side->count += 1;
		}

		QuicStream *accepted = NULL;
		while ((accepted = quic_streams_accept (&side->connection->streams))) {
			side->streams[side->count] = accepted;
			side->count += 1;
		}
	}

	for (size_t i = 0; i < side->count; i++) {
		QuicStream *stream = side->streams[i];
		if (stream) {
			size_t taken = 1;
			while (taken && (side->written[i] < size)) {
				u8 bytes[4096];
				size_t length = sizeof (bytes);
				if (length > (size - side->written[i])) length = (size_t) (size - side->written[i]);
				for (size_t at = 0; at < length; at++) bytes[at] = network_byte (stream->id, side->written[i] + at, index);

				taken = quic_stream_write (stream, bytes, length, (side->written[i] + length) == size);
				side->written[i] += taken;
			}

			const u8 *data = NULL;
			size_t ready = 0;
			while ((ready = quic_stream_peek (stream, &data))) {
				bool same = true;
				for (size_t at = 0; at < ready; at++) {
					same = same && (data[at] == network_byte (stream->id, stream->input.read + at, !index));
				}
				test_check (same, "the bytes of a stream are other ones");
				quic_stream_read (stream, ready);
			}

			if ((quic_stream_state (stream, NULL) == QUIC_STREAM_STATE_ENDED) && (side->written[i] == size)) {
				test_check_true (stream->input.read == size);
				quic_stream_release (stream);
				side->streams[i] = NULL;
				side->ended += 1;
			}
		}
	}

}

static bool network_is_done (const Network *network) {

	bool done = true;
	for (unsigned int i = 0; i < 2; i++) {
		const NetworkSide *side = &network->sides[i];
		done = done && (side->connection->state == QUIC_CONNECTION_STATE_CONFIRMED)
			&& (side->ended == NETWORK_TEST_STREAMS) && !side->connection->streams.count;
	}

	return done;

}

// the client is in another address: what goes to the last one is lost
static void network_move (Network *network) {

	const NetworkOptions *options = network->options;
	QuicConnection *client = network->sides[0].connection;

	const bool ready = (client->state == QUIC_CONNECTION_STATE_CONFIRMED)
		&& (network->sides[1].connection->state == QUIC_CONNECTION_STATE_CONFIRMED);
	if (ready && !network->confirmed) network->confirmed = network->now;

	if ((network->moved < options->moves) && ready) {
		if (!network->next_move) network->next_move = network->now + options->move_time;

		else if (network->now >= network->next_move) {
			network->moved += 1;
			network->next_move = network->now + options->move_time;
			network->address = network_add_address (
				network, NETWORK_TEST_CLIENT + (options->move_network ? network->moved : 0), (u16) (NETWORK_TEST_PORT + network->moved)
			);

			// its server can only know it by what comes from there, and goes back if its challenges are lost
			network->next_ping = network->now;

			// a client that moves on purpose uses another id, and does not use the last one again: only when its server has
			// one more of its own, or it could not answer (RFC 9000 section 5.1.1)
			const QuicIds *held = &network->sides[1].connection->ids;
			bool spare = false;
			for (size_t i = 0; i < QUIC_IDS_MAX; i++) spare = spare || (held->peer[i].active && !held->peer[i].used);

			if (options->move_id && spare) {
				const u64 last = client->path->id_sequence;
				if (quic_ids_take (&client->ids, &client->path->id, &client->path->id_sequence)) {
					client->peer_id = client->path->id;
					client->peer_sequence = client->path->id_sequence;
					test_check_unsigned_eq (quic_ids_leave (&client->ids, last), 0, NULL);
				}
			}
		}
	}

	if (network->next_ping && (network->now >= network->next_ping) && quic_connection_is_open (client)) {
		test_check_unsigned_eq (quic_connection_ping (client), 0, NULL);
		network->next_ping = network->now + NETWORK_TEST_PING_TIME;
	}

}

// moves the time to the next thing that happens
static void network_step (Network *network) {

	size_t next = network->n_flights;
	u64 time = QUIC_TIME_NEVER;

	for (size_t i = 0; i < network->n_flights; i++) {
		if (network->flights[i].time < time) {
			time = network->flights[i].time;
			next = i;
		}
	}

	for (unsigned int i = 0; i < 2; i++) {
		const u64 deadline = quic_connection_deadline (network->sides[i].connection);
		if (deadline < time) {
			time = deadline;
			next = network->n_flights;
		}
	}

	if (network->next_ping && (network->next_ping < time)) {
		time = network->next_ping;
		next = network->n_flights;
	}

	// only the end of a connection that waits is so far
	const bool stopped = (time > network->options->time_limit);
	if (stopped) network_say (network);
	test_check (!stopped, "the two sides stopped");
	if (time > network->now) network->now = time;

	if (next < network->n_flights) {
		NetworkFlight *flight = &network->flights[next];
		QuicConnection *to = network->sides[flight->to].connection;

		NetworkAddress *address = network_address_of (network, &flight->client);
		if (flight->to) {
			address->heard += flight->length;
			for (size_t i = 0; i < network->n_addresses; i++) {
				if (flight->proves & (((u64) 1) << i)) network->addresses[i].proved = true;
			}
		}
		else address->read = true;

		Datagram datagram;
		(void) memset (&datagram, 0, sizeof (Datagram));
		datagram.peer = flight->to ? flight->client : network_make_address (NETWORK_TEST_SERVER, 443);
		datagram.local = flight->to ? network_make_address (NETWORK_TEST_SERVER, 443) : network->addresses[0].address;
		datagram.data = flight->bytes;
		datagram.length = flight->length;
		datagram.ecn = flight->ecn;
		quic_connection_receive (to, &datagram, network->now);

		network->n_flights -= 1;
		if (next != network->n_flights) *flight = network->flights[network->n_flights];
	}

	network_move (network);

	for (unsigned int i = 0; i < 2; i++) {
		network_expire (network, &network->sides[i]);
		if (network->sides[i].connection->state >= QUIC_CONNECTION_STATE_CLOSING) network_say (network);
		network_check_side (&network->sides[i]);
		network_work (network, i);
		network_flush (network, i);
	}

}

static void network_start (Network *network, const NetworkOptions *options) {

	(void) memset (network, 0, sizeof (Network));
	network->options = options;
	network->random = options->seed;
	network->now = 1;

	network->flights = (NetworkFlight *) malloc (NETWORK_TEST_FLIGHTS * sizeof (NetworkFlight));
	test_check_ptr (network->flights);

	network->sides[0].connection = network_side (network_client_context, NULL, options->seed, options->ack_delay);
	network->sides[1].connection = network_side (
		network_server_context, network->sides[0].connection, options->seed + 1, options->ack_delay
	);

	network->address = network_add_address (network, NETWORK_TEST_CLIENT, NETWORK_TEST_PORT);
	network->victim = network_add_address (network, NETWORK_TEST_VICTIM, NETWORK_TEST_PORT);

	network_flush (network, 0);

}

static void network_end (Network *network) {

	quic_connection_delete (network->sides[0].connection);
	quic_connection_delete (network->sides[1].connection);
	free (network->flights);

}

// everything arrives before the limit of simulated time; the answers are of the caller
static void network_run (Network *network, const NetworkOptions *options) {

	network_start (network, options);

	unsigned int turns = 0;
	unsigned int same = 0;
	while (!network_is_done (network)) {
		const u64 before = network->now;
		network_step (network);

		turns += 1;
		same = (network->now == before) ? (same + 1) : 0;

		const bool right = (turns < NETWORK_TEST_TURNS) && (same < NETWORK_TEST_SAME_TIME) && (network->now < options->time_limit);
		if (!right) network_say (network);
		test_check (right, "the two sides did not end");
	}

}

static unsigned int network_seeds (void) {

	const char *value = getenv ("QUIC_SEEDS");

	return value ? (unsigned int) strtoul (value, NULL, 10) : NETWORK_TEST_SEEDS;

}

static void network_options (NetworkOptions *options, const u32 seed) {

	(void) memset (options, 0, sizeof (NetworkOptions));
	options->seed = seed;
	options->first_lost = NETWORK_TEST_NEVER;
	options->second_lost = NETWORK_TEST_NEVER;
	options->stream_size = NETWORK_TEST_STREAM_SIZE;
	// the time between two probes gets to 22 s, and a side that stops only has the end at 600 s
	options->time_limit = 300 * NETWORK_TEST_SECOND;

}

// a network that loses nothing: nothing is sent twice, and no clock fires a probe
static void test_network_clean (void) {

	NetworkOptions options;
	network_options (&options, 1);
	options.time_limit = 2 * NETWORK_TEST_SECOND;

	Network network;
	network_run (&network, &options);

	const u64 size = NETWORK_TEST_STREAMS * NETWORK_TEST_STREAM_SIZE;
	for (unsigned int i = 0; i < 2; i++) {
		test_check_unsigned_eq (network.sides[i].probes, 0, NULL);
		test_check_true (network.sides[i].connection->streams.sent == size);
		test_check_true (network.sides[i].bytes < ((size * 11) / 10) + 10000);
	}
	test_check_unsigned_eq (network.queue_lost, 0, NULL);

	network_end (&network);

}

static void network_losses (void) {

	const u32 losses[] = { 0, 1, 5, 20 };
	const unsigned int seeds = network_seeds ();

	// only one of them with QUIC_LOSS, so all of them can run at the same time
	const char *only = getenv ("QUIC_LOSS");
	const char *start = getenv ("QUIC_SEED_FIRST");
	const u32 first = start ? (u32) strtoul (start, NULL, 10) : 1;

	for (size_t i = 0; i < (sizeof (losses) / sizeof (losses[0])); i++) {
		if (only && (losses[i] != strtoul (only, NULL, 10))) continue;

		for (u32 seed = first; seed < (first + seeds); seed++) {
			NetworkOptions options;
			network_options (&options, seed);
			options.loss = losses[i];
			options.repeated = seed % 4;
			options.jitter = (seed % 3) * 4000;

			Network network;
			network_run (&network, &options);

			if (network.now > (NETWORK_TEST_SLOW * NETWORK_TEST_SECOND)) (void) fprintf (
				stderr, "slow seed %u, loss %u: %u s\n", seed, losses[i], (unsigned int) (network.now / NETWORK_TEST_SECOND)
			);

			// what is sent again has a relation with what is lost
			const u64 size = NETWORK_TEST_STREAMS * NETWORK_TEST_STREAM_SIZE;
			for (unsigned int side = 0; side < 2; side++) test_check_true (network.sides[side].bytes < ((size + network_certificates_size) * 2));

			network_end (&network);
		}
	}

}

// each datagram of a handshake, and each two of them
static void test_network_handshake (void) {

	// the ones of a handshake and of its first data
	const unsigned int count = 14;

	for (unsigned int first = 0; first < count; first++) {
		for (unsigned int second = first; second < count; second++) {
			NetworkOptions options;
			network_options (&options, 1);
			options.first_lost = first;
			options.second_lost = second;
			options.stream_size = 100;
			options.time_limit = 10 * NETWORK_TEST_SECOND;

			Network network;
			network_run (&network, &options);
			network_end (&network);
		}
	}

}

// nothing arrives for some time in the middle of a transfer, and it goes on. The window goes back to its minimum when what
// was lost passes three timeouts (RFC 9002 section 7.6): the probes go after 1, 3 and 7 of them, and the last one of a dark
// of one second is not enough
static void test_network_dark (void) {

	for (u32 seed = 1; seed <= 4; seed++) {
		NetworkOptions options;
		network_options (&options, seed);
		options.stream_size = NETWORK_TEST_STREAM_SIZE * 4;
		options.dark_start = NETWORK_TEST_SECOND / 4;
		options.dark_end = options.dark_start + (seed * NETWORK_TEST_SECOND);

		Network network;
		network_run (&network, &options);
		test_check_true (network.now > options.dark_end);
		test_check_true ((network.sides[0].probes + network.sides[1].probes) > 0);

		const u64 least = QUIC_WINDOW_PACKETS_MIN * QUIC_DATAGRAM_SIZE_MIN;
		if (seed > 1) {
			for (unsigned int i = 0; i < 2; i++) {
				test_check (network.sides[i].least_window == least, "a long loss did not leave the smallest window");
			}
		}

		network_end (&network);
	}

}

// only the client is not heard: the same, while what comes from the server still does
static void test_network_dark_client (void) {

	for (u32 seed = 1; seed <= 4; seed++) {
		NetworkOptions options;
		network_options (&options, seed);
		options.stream_size = NETWORK_TEST_STREAM_SIZE * 4;
		options.dark_start = NETWORK_TEST_SECOND / 4;
		options.dark_end = options.dark_start + (seed * NETWORK_TEST_SECOND);
		options.dark_client = true;

		Network network;
		network_run (&network, &options);
		test_check_true (network.now > options.dark_end);
		test_check_true (network.sides[0].probes > 0);

		const bool collapsed = (network.sides[0].least_window == (QUIC_WINDOW_PACKETS_MIN * QUIC_DATAGRAM_SIZE_MIN));
		if (!collapsed) {
			network_say (&network);
			(void) fprintf (
				stderr, "smallest window %llu, %u probes, timeout %llu\n", (unsigned long long) network.sides[0].least_window,
				network.sides[0].probes, (unsigned long long) quic_rtt_timeout (
					&network.sides[0].connection->recovery.rtt, network.sides[0].connection->recovery.max_delay
				)
			);
		}
		test_check (collapsed || (seed == 1), "a long loss did not leave the smallest window");

		network_end (&network);
	}

}

// a transfer that the link can not take at once: the window finds how much, most of it is not lost in the queue
static void test_network_queue (void) {

	NetworkOptions options;
	network_options (&options, 1);
	options.stream_size = NETWORK_TEST_STREAM_SIZE * 20;

	Network network;
	network_run (&network, &options);
	test_check_true (network.queue_lost < (network.datagrams / 20));
	for (unsigned int i = 0; i < 2; i++) test_check_true (network.sides[i].connection->streams.held_max > 0);
	network_end (&network);

}

// more packets than the ones that can be remembered, while one that was lost at the start still is
static void test_network_long (void) {

	NetworkOptions options;
	network_options (&options, 1);
	options.first_lost = 200;
	options.ack_delay = 16383;
	options.stream_size = NETWORK_TEST_STREAM_SIZE * 110;

	Network network;
	network_run (&network, &options);

	for (unsigned int i = 0; i < 2; i++) {
		test_check_true (network.sides[i].connection->spaces[QUIC_LEVEL_APPLICATION].next_number > (QUIC_SENT_PACKETS_MAX + 1000));
		test_check_true (network.sides[i].most_sent < 1000);
	}

	network_end (&network);

}

// a peer that is gone: a side stops, and does not send without end
static void test_network_gone (void) {

	NetworkOptions options;
	network_options (&options, 1);
	options.dark_start = NETWORK_TEST_SECOND / 4;
	options.dark_end = QUIC_TIME_NEVER;
	options.stream_size = NETWORK_TEST_STREAM_SIZE * 4;

	Network network;
	network_start (&network, &options);

	while (network.now < options.dark_start) network_step (&network);
	const unsigned int before = network.datagrams;

	QuicConnection *client = network.sides[0].connection;
	u64 now = network.now;
	unsigned int sent = 0;
	while (client->state != QUIC_CONNECTION_STATE_CLOSED) {
		const u64 deadline = quic_connection_deadline (client);
		test_check_true (deadline != QUIC_TIME_NEVER);
		if (deadline > now) now = deadline;
		quic_connection_expire (client, now);

		u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
		while (quic_test_send (client, bytes, sizeof (bytes), now)) sent += 1;
		test_check_true (sent < 200);
	}

	test_check_true (before > 0);
	test_check_true (client->error == 0);
	test_check_true ((now - network.now) <= (QUIC_IDLE_TIME_MAX + NETWORK_TEST_SECOND));

	network_end (&network);

}

// the end of a connection: it is said once more for some of the packets that still come, and it has an end
static void test_network_close (void) {

	NetworkOptions options;
	network_options (&options, 1);
	options.stream_size = 100;

	Network network;
	network_run (&network, &options);

	QuicConnection *client = network.sides[0].connection;
	QuicConnection *server = network.sides[1].connection;

	quic_connection_close (client, 77);
	test_check_int_eq (client->state, QUIC_CONNECTION_STATE_CLOSING, NULL);

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	size_t length = quic_test_send (client, bytes, sizeof (bytes), network.now);
	test_check_true (length > 0);
	test_check_true (quic_test_send (client, bytes, sizeof (bytes), network.now) == 0);

	unsigned int answers = 0;
	for (unsigned int i = 0; i < 16; i++) {
		u8 other[] = { 0x40, 0, 0, 0 };
		quic_test_receive (client, other, sizeof (other), network.now);
		length = quic_test_send (client, bytes, sizeof (bytes), network.now);
		if (length) {
			answers += 1;
			quic_test_receive (server, bytes, length, network.now);
		}
	}

	// after 1, 2, 4, 8 and 16 of them
	test_check_unsigned_eq (answers, 5, NULL);
	test_check_int_eq (server->state, QUIC_CONNECTION_STATE_DRAINING, NULL);
	test_check_true (server->error == 77);
	test_check_true (server->error_application);
	test_check_true (quic_test_send (server, bytes, sizeof (bytes), network.now) == 0);

	QuicConnection *both[] = { client, server };
	for (unsigned int i = 0; i < 2; i++) {
		const u64 deadline = quic_connection_deadline (both[i]);
		test_check_true (deadline > network.now);
		test_check_true (deadline < (network.now + NETWORK_TEST_SECOND));
		quic_connection_expire (both[i], deadline - 1);
		test_check_true (both[i]->state != QUIC_CONNECTION_STATE_CLOSED);
		quic_connection_expire (both[i], deadline);
		test_check_int_eq (both[i]->state, QUIC_CONNECTION_STATE_CLOSED, NULL);
		test_check_true (quic_connection_deadline (both[i]) == QUIC_TIME_NEVER);
	}

	network_end (&network);

}

// the client changes its address in the middle of a transfer: everything arrives, and nobody is told more than its limit
static void test_network_moves (void) {

	const u32 losses[] = { 0, 5, 20 };

	for (unsigned int way = 0; way < 4; way++) {
		unsigned int checked = 0;

		for (size_t i = 0; i < (sizeof (losses) / sizeof (losses[0])); i++) {
			for (u32 seed = 1; seed <= network_seeds (); seed++) {
				NetworkOptions options;
				network_options (&options, seed);
				options.loss = losses[i];
				options.stream_size = NETWORK_TEST_STREAM_SIZE * 2;
				options.moves = 3;
				options.move_time = 80000 + ((seed % 5) * 30000);
				options.move_network = (way & 1) != 0;
				options.move_id = (way & 2) != 0;

				Network network;
				network_run (&network, &options);
				test_check_true (network.moved > 0);

				const QuicConnection *server = network.sides[1].connection;
				if (!losses[i] && (network.moved == options.moves)) {
					test_check_true (quic_address_equal (&server->path->peer, &network.addresses[network.address].address));
					test_check_true (server->path->used && server->path->has_id);
					test_check_int_eq (server->path->state, QUIC_PATH_STATE_VALID, NULL);

					checked += 1;
				}

				network_end (&network);
			}
		}

		test_check_unsigned_gt (checked, 0);
	}

}

// what was measured in a network is not used in another one, and it is when only the port changed (RFC 9000 section 9.4)
static void test_network_moves_window (void) {

	for (unsigned int other = 0; other < 2; other++) {
		NetworkOptions options;
		network_options (&options, 1);
		options.stream_size = NETWORK_TEST_STREAM_SIZE * 4;
		options.moves = 1;
		options.move_time = 150000;
		options.move_network = (other != 0);

		Network network;
		network_run (&network, &options);

		const QuicConnection *server = network.sides[1].connection;
		test_check_unsigned_eq (network.moved, 1, NULL);
		test_check_unsigned_eq (server->recovery.generation, other ? 2 : 1, NULL);
		test_check_int_eq (server->path->state, QUIC_PATH_STATE_VALID, NULL);

		network_end (&network);
	}

}

// copies of the packets of the client get to the server before them, from an address that nobody reads: the connection
// goes on, and the address never gets more than three times what came from it
static void test_network_forged (void) {

	const unsigned int each[] = { 1, 2, 7, 30 };

	for (size_t i = 0; i < (sizeof (each) / sizeof (each[0])); i++) {
		for (u32 seed = 1; seed <= network_seeds (); seed++) {
			NetworkOptions options;
			network_options (&options, seed);
			options.forged = each[i];
			options.loss = (seed % 3) * 3;

			// each time that it is moved it waits to come back, so it is slow, and it does not stop
			if (each[i] < 3) options.stream_size = NETWORK_TEST_STREAM_SIZE / 10;

			Network network;
			network_run (&network, &options);
			test_check_true (network.addresses[network.victim].heard > 0);
			test_check_false (network.addresses[network.victim].proved);

			// it ends in the true one, or it waits for the one that was copied to answer
			const QuicConnection *server = network.sides[1].connection;
			if (server->path->state == QUIC_PATH_STATE_VALID) {
				test_check_true (quic_address_equal (&server->path->peer, &network.addresses[network.address].address));
			}
			else test_check_true (server->path->validating && server->proved);
			network_end (&network);
		}
	}

}

// a client that moves while another one copies its packets
static void test_network_moves_forged (void) {

	for (u32 seed = 1; seed <= network_seeds (); seed++) {
		NetworkOptions options;
		network_options (&options, seed);
		options.loss = (seed % 3) * 5;
		options.moves = 3;
		options.move_time = 80000 + ((seed % 5) * 30000);
		options.move_network = (seed & 1) != 0;
		options.move_id = (seed & 2) != 0;
		options.forged = 3 + (seed % 7);

		Network network;
		network_run (&network, &options);
		network_end (&network);
	}

}

// the marks of ECN: a network that has a congestion says it without losses, and one that takes them away is found
static void test_network_ecn (void) {

	NetworkOptions options;
	network_options (&options, 1);
	options.stream_size = NETWORK_TEST_STREAM_SIZE * 4;

	Network network;
	network_run (&network, &options);
	for (unsigned int i = 0; i < 2; i++) {
		test_check_int_eq (network.sides[i].connection->path->ecn, QUIC_PATH_ECN_CAPABLE, NULL);
		test_check_false (network.sides[i].connection->recovery.congestion.recovering);
	}
	test_check_true (network.marked > (network.datagrams / 2));
	network_end (&network);

	options.congested = 3;
	network_run (&network, &options);
	test_check_true (network.congested > 0);
	test_check_unsigned_eq (network.queue_lost, 0, NULL);
	for (unsigned int i = 0; i < 2; i++) {
		test_check_int_eq (network.sides[i].connection->path->ecn, QUIC_PATH_ECN_CAPABLE, NULL);
		test_check_true (network.sides[i].connection->recovery.congestion.recovering);
	}
	network_end (&network);

	options.congested = 0;
	options.unmarked = true;
	network_run (&network, &options);
	for (unsigned int i = 0; i < 2; i++) {
		test_check_int_eq (network.sides[i].connection->path->ecn, QUIC_PATH_ECN_FAILED, NULL);
		test_check_true (network.sides[i].connection->path->marked < 40);
	}
	network_end (&network);

	// one that takes only some of them is also found: the counts say less than what arrived
	options.unmarked = false;
	options.unmarked_each = 5;
	network_run (&network, &options);
	for (unsigned int i = 0; i < 2; i++) test_check_int_eq (network.sides[i].connection->path->ecn, QUIC_PATH_ECN_FAILED, NULL);
	network_end (&network);

	// one that loses the marked ones does not stop the handshake
	options.unmarked_each = 0;
	options.marked_lost = true;
	network_run (&network, &options);
	for (unsigned int i = 0; i < 2; i++) {
		test_check_true (network.sides[i].connection->path->ecn != QUIC_PATH_ECN_CAPABLE);
		test_check_true (network.sides[i].connection->path->marked <= QUIC_PATH_ECN_TESTS);
	}
	test_check_true (network.confirmed && (network.confirmed < (5 * NETWORK_TEST_SECOND)));
	network_end (&network);

}

// a peer that is not there anymore answers with the token of its id: the connection ends at once, and says nothing
static void test_network_reset (void) {

	NetworkOptions options;
	network_options (&options, 1);
	options.stream_size = 100;

	Network network;
	network_run (&network, &options);

	QuicConnection *client = network.sides[0].connection;

	// the id in use has no token in this test, so another one is used
	const u64 last = client->path->id_sequence;
	test_check_true (quic_ids_take (&client->ids, &client->path->id, &client->path->id_sequence));
	client->peer_id = client->path->id;
	client->peer_sequence = client->path->id_sequence;
	test_check_unsigned_eq (quic_ids_leave (&client->ids, last), 0, NULL);

	u8 reset[40];
	(void) memset (reset, 0x41, sizeof (reset));
	u8 *token = reset + sizeof (reset) - QUIC_RESET_TOKEN_SIZE;
	for (size_t i = 0; i < QUIC_IDS_MAX; i++) {
		if (client->ids.peer[i].active && client->ids.peer[i].used) (void) memcpy (token, client->ids.peer[i].token, QUIC_RESET_TOKEN_SIZE);
	}

	// one byte of another one is nothing
	u8 other[sizeof (reset)];
	(void) memcpy (other, reset, sizeof (reset));
	other[sizeof (reset) - 1] ^= 1;
	quic_test_receive (client, other, sizeof (other), network.now);
	test_check_int_eq (client->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);

	quic_test_receive (client, reset, sizeof (reset), network.now);
	test_check_int_eq (client->state, QUIC_CONNECTION_STATE_DRAINING, NULL);
	test_check_true (client->reset);

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	test_check_true (quic_test_send (client, bytes, sizeof (bytes), network.now) == 0);

	network_end (&network);

}

static void test_network_losses (void) {

	network_losses ();

}

// the two sides have certificates that are larger than their first window: what waits of the handshake is not always lost
static void test_network_certificates (void) {

	network_certificates_size = NETWORK_TEST_CERTIFICATE_SIZE;
	network_losses ();
	network_certificates_size = 0;

}

void quic_tests_network (const TestCertificates *certificates) {

	(void) printf ("Testing QUIC network...\n");

	if (quic_provider_available ()) {
		TlsSettings *server = quic_test_server_settings (certificates);
		TlsSettings *client = quic_test_client_settings (certificates);
		network_server_context = quic_test_context (server, true);
		network_client_context = quic_test_context (client, false);
		tls_settings_delete (server);
		tls_settings_delete (client);

		test_run (test_network_clean);
		test_run (test_network_losses);
		test_run (test_network_handshake);
		test_run (test_network_dark);
		test_run (test_network_dark_client);
		test_run (test_network_queue);
		test_run (test_network_long);
		test_run (test_network_gone);
		test_run (test_network_close);
		test_run (test_network_moves);
		test_run (test_network_moves_window);
		test_run (test_network_forged);
		test_run (test_network_moves_forged);
		test_run (test_network_ecn);
		test_run (test_network_reset);

		cerver_crypto_provider_tls_context_release (network_server_context);
		cerver_crypto_provider_tls_context_release (network_client_context);

		server = tls_settings_create ();
		test_check_ptr (server);
		test_check_unsigned_eq (tls_settings_add_certificate (server, certificates->large_chain, certificates->large_key), 0, NULL);
		test_check_unsigned_eq (tls_settings_set_alpn (server, QUIC_TEST_ALPN), 0, NULL);
		test_check_unsigned_eq (tls_settings_set_ca (server, certificates->authority, NULL), 0, NULL);
		tls_settings_set_client_verify (server, TLS_CLIENT_VERIFY_REQUIRED);

		client = quic_test_client_settings (certificates);
		test_check_unsigned_eq (
			tls_settings_set_client_certificate (client, certificates->noise_chain, certificates->noise_key), 0, NULL
		);

		network_server_context = quic_test_context (server, true);
		network_client_context = quic_test_context (client, false);
		tls_settings_delete (server);
		tls_settings_delete (client);

		test_run (test_network_certificates);

		cerver_crypto_provider_tls_context_release (network_server_context);
		cerver_crypto_provider_tls_context_release (network_client_context);
	}

}
