#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <netinet/in.h>
#include <sys/socket.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/quic/internal.h"

#include "certificate.h"

// what a server gets from the network: the bytes are a list of steps, each one with its type, its address and its size
// a true client is also there, so the steps can use its ids, copy what it sends and change its address

#define FUZZ_ENDPOINT_ADDRESSES			16
#define FUZZ_ENDPOINT_STEPS				64
#define FUZZ_ENDPOINT_HEADER			4
#define FUZZ_ENDPOINT_SIZE				1500
#define FUZZ_ENDPOINT_SENDS				4096
#define FUZZ_ENDPOINT_LOOPS				3
#define FUZZ_ENDPOINT_AMPLIFICATION		3
#define FUZZ_ENDPOINT_PATH_SIZE			256
#define FUZZ_ENDPOINT_TIME				5000
#define FUZZ_ENDPOINT_IDLE				30000
#define FUZZ_ENDPOINT_GREET				0x80

typedef enum FuzzEndpointStep {

	FUZZ_ENDPOINT_STEP_RAW				= 0,
	FUZZ_ENDPOINT_STEP_KNOWN			= 1,
	FUZZ_ENDPOINT_STEP_SEALED			= 2,
	FUZZ_ENDPOINT_STEP_CLIENT			= 3,
	FUZZ_ENDPOINT_STEP_COPY				= 4,
	FUZZ_ENDPOINT_STEP_MOVE				= 5,
	FUZZ_ENDPOINT_STEP_TIME				= 6,
	FUZZ_ENDPOINT_STEP_OWNER			= 7,
	FUZZ_ENDPOINT_STEPS_COUNT			= 8

} FuzzEndpointStep;

typedef struct FuzzEndpointAddress {

	u64 heard;
	u64 sent;
	// the client was there, or a packet of its handshake: the server can trust it
	bool free;

} FuzzEndpointAddress;

typedef struct FuzzEndpoint {

	QuicEndpoint *endpoint;
	QuicConnection *client;
	size_t place;
	u64 now;
	unsigned int opened;
	unsigned int closed;
	FuzzEndpointAddress addresses[FUZZ_ENDPOINT_ADDRESSES];

} FuzzEndpoint;

static CryptoTlsContext *fuzz_endpoint_client = NULL;
static CryptoTlsContext *fuzz_endpoint_server = NULL;
static QuicSecrets fuzz_endpoint_secrets;

static void fuzz_endpoint_start (void) {

	if (!fuzz_endpoint_client) {
		char error[TLS_ERROR_SIZE] = { 0 };

		char chain[FUZZ_ENDPOINT_PATH_SIZE];
		char key[FUZZ_ENDPOINT_PATH_SIZE];
		(void) snprintf (chain, sizeof (chain), "/tmp/cerver-fuzz-endpoint-%d.pem", (int) getpid ());
		(void) snprintf (key, sizeof (key), "/tmp/cerver-fuzz-endpoint-%d.key", (int) getpid ());
		fuzz_quic_certificate (chain, key);

		// without tickets each run is the same as the first one
		TlsSettings *settings = tls_settings_create ();
		fuzz_quic_check (settings && !tls_settings_set_alpn (settings, "h3") && !tls_settings_set_ca (settings, chain, NULL));
		tls_settings_set_tickets (settings, false);
		fuzz_endpoint_client = cerver_crypto_provider_tls_context_create (settings, false, false, error, sizeof (error));
		tls_settings_delete (settings);

		settings = tls_settings_create ();
		fuzz_quic_check (
			settings && !tls_settings_set_alpn (settings, "h3") && !tls_settings_add_certificate (settings, chain, key)
		);
		tls_settings_set_tickets (settings, false);
		fuzz_endpoint_server = cerver_crypto_provider_tls_context_create (settings, true, false, error, sizeof (error));
		tls_settings_delete (settings);

		(void) unlink (chain);
		(void) unlink (key);

		fuzz_quic_check (fuzz_endpoint_client && fuzz_endpoint_server);
		fuzz_quic_check (!quic_secrets_init (&fuzz_endpoint_secrets));
	}

}

static struct sockaddr_storage fuzz_endpoint_address (const size_t place) {

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	// two ports of each host
	struct sockaddr_in *four = (struct sockaddr_in *) &address;
	four->sin_family = AF_INET;
	four->sin_addr.s_addr = htonl (0x0a000000 + (u32) (place / 2));
	four->sin_port = htons ((u16) (1000 + place));

	return address;

}

#pragma region owner

static void *fuzz_endpoint_opened (void *owner, QuicConnection *connection) {

	(void) connection;
	((FuzzEndpoint *) owner)->opened += 1;

	return owner;

}

static void fuzz_endpoint_readable (void *owner, QuicConnection *connection) {

	(void) owner;

	QuicStream *stream = quic_streams_accept (&connection->streams);
	if (stream) {
		static const u8 bytes[3000] = { 0 };
		(void) quic_stream_write (stream, bytes, sizeof (bytes), true);
	}

}

static void fuzz_endpoint_closed (void *owner, const u64 error, const bool application) {

	(void) error;
	(void) application;
	((FuzzEndpoint *) owner)->closed += 1;

}

#pragma endregion

static void fuzz_endpoint_give (FuzzEndpoint *fuzz, const size_t place, const u8 *bytes, const size_t length) {

	// its own memory: a read out of it is found
	u8 *copy = (u8 *) malloc (length ? length : 1);
	if (copy) {
		(void) memcpy (copy, bytes, length);

		Datagram datagram;
		(void) memset (&datagram, 0, sizeof (Datagram));
		datagram.peer = fuzz_endpoint_address (place);
		datagram.local = fuzz_endpoint_address (FUZZ_ENDPOINT_ADDRESSES);
		datagram.data = copy;
		datagram.length = length;
		datagram.ecn = (u8) (length & DATAGRAM_ECN_MASK);

		fuzz->addresses[place].heard += length;
		(void) quic_endpoint_receive (fuzz->endpoint, &datagram, fuzz->now);
	}
	free (copy);

}

// what the server sends: only an address that was proved gets more than three times what came from it
static void fuzz_endpoint_sends (FuzzEndpoint *fuzz) {

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = bytes;

	unsigned int count = 0;
	while (quic_endpoint_send (fuzz->endpoint, &datagram, sizeof (bytes), fuzz->now)) {
		count += 1;
		fuzz_quic_check ((count < FUZZ_ENDPOINT_SENDS) && datagram.length && (datagram.length <= sizeof (bytes)));

		size_t place = 0;
		bool found = false;
		for (size_t i = 0; (i < FUZZ_ENDPOINT_ADDRESSES) && !found; i++) {
			const struct sockaddr_storage address = fuzz_endpoint_address (i);
			found = quic_address_equal (&address, &datagram.peer);
			if (found) place = i;
		}
		fuzz_quic_check (found);

		FuzzEndpointAddress *address = &fuzz->addresses[place];
		address->sent += datagram.length;
		fuzz_quic_check (address->free || (address->sent <= (address->heard * FUZZ_ENDPOINT_AMPLIFICATION)));

		if (place == fuzz->place) {
			datagram.peer = fuzz_endpoint_address (FUZZ_ENDPOINT_ADDRESSES);
			datagram.local = fuzz_endpoint_address (0);
			quic_connection_receive (fuzz->client, &datagram, fuzz->now);
		}
	}

}

static void fuzz_endpoint_client_sends (FuzzEndpoint *fuzz, const size_t copy) {

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = bytes;

	unsigned int count = 0;
	while (quic_connection_send (fuzz->client, &datagram, sizeof (bytes), fuzz->now)) {
		count += 1;
		fuzz_quic_check (count < FUZZ_ENDPOINT_SENDS);

		// a copy of the handshake proves its address (RFC 9000 section 8.1)
		if (copy != fuzz->place) {
			if (fuzz->client->state != QUIC_CONNECTION_STATE_CONFIRMED) fuzz->addresses[copy].free = true;
			fuzz_endpoint_give (fuzz, copy, bytes, datagram.length);
		}

		fuzz->addresses[fuzz->place].free = true;
		fuzz_endpoint_give (fuzz, fuzz->place, bytes, datagram.length);
	}

}

// the frames of an Initial of a client that is not there: anyone can make its keys
static void fuzz_endpoint_sealed (FuzzEndpoint *fuzz, const size_t place, const u8 value, const u8 *frames, const size_t length) {

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = QUIC_PACKET_TYPE_INITIAL;

	u8 id[QUIC_ENDPOINT_ID_SIZE];
	(void) memset (id, value, sizeof (id));
	(void) quic_connection_id_set (&packet.destination, id, sizeof (id));
	(void) quic_connection_id_set (&packet.source, id, sizeof (id) - 1);

	u8 client[QUIC_SECRET_SIZE_MAX];
	u8 server[QUIC_SECRET_SIZE_MAX];
	QuicKeys keys;
	(void) memset (&keys, 0, sizeof (QuicKeys));

	if (
		!quic_secret_initial (&packet.destination, client, server)
		&& !quic_keys_create (&keys, QUIC_CIPHER_AES_128_GCM, client, true, false, NULL)
	) {
		u8 datagram[QUIC_DATAGRAM_SIZE_MIN] = { 0 };
		const size_t header = quic_packet_header_size (&packet, QUIC_NUMBER_SIZE_MAX);
		const size_t payload = sizeof (datagram) - header - QUIC_TAG_SIZE;

		QuicWriter writer;
		quic_writer_init (&writer, datagram, sizeof (datagram));
		fuzz_quic_check (!quic_packet_header_write (&writer, &packet, false, fuzz->now, QUIC_NUMBER_SIZE_MAX, payload));
		(void) memcpy (datagram + header, frames, (length < payload) ? length : payload);
		fuzz_quic_check (!quic_protection_seal (
			&keys, datagram, header - QUIC_NUMBER_SIZE_MAX, QUIC_NUMBER_SIZE_MAX, payload, fuzz->now
		));

		fuzz_endpoint_give (fuzz, place, datagram, sizeof (datagram));
	}

	quic_keys_end (&keys);

}

static void fuzz_endpoint_owner (FuzzEndpoint *fuzz, const u8 value) {

	QuicEntry *entry = fuzz->endpoint->live.first;

	if (value & 1) {
		QuicStream *stream = quic_streams_open (&fuzz->client->streams, true);
		if (stream) (void) quic_stream_write (stream, (const u8 *) "GET", 3, true);
	}

	if ((value & 2) && entry) {
		quic_connection_close (entry->connection, value);
		quic_endpoint_wake (fuzz->endpoint, entry->connection);
	}

	if (value & 4) quic_connection_close (fuzz->client, value);
	if ((value & 0xf8) == 0xf8) quic_endpoint_close (fuzz->endpoint);

}

// the lists, the table and the heap say the same
static void fuzz_endpoint_check (const FuzzEndpoint *fuzz) {

	size_t hellos = 0;
	for (const QuicHello *hello = fuzz->endpoint->hellos.first; hello; hello = hello->next) hellos += 1;
	for (const QuicHello *hello = fuzz->endpoint->hellos_proved.first; hello; hello = hello->next) hellos += 1;
	fuzz_quic_check ((hellos == fuzz->endpoint->hellos_count) && (hellos <= QUIC_ENDPOINT_HELLOS_MAX));

	const QuicEndpoint *endpoint = fuzz->endpoint;
	const QuicEntryList *lists[] = { &endpoint->half, &endpoint->live, &endpoint->closed };

	size_t entries = 0;
	size_t ids = 0;
	size_t times = 0;
	size_t ready = 0;
	for (size_t i = 0; i < 3; i++) {
		size_t count = 0;
		for (const QuicEntry *entry = lists[i]->first; entry; entry = entry->group.next) {
			count += 1;
			fuzz_quic_check ((entry->connection == NULL) == (i == 2));
			for (size_t k = 0; k < (QUIC_IDS_MAX + 1); k++) ids += entry->keys[k].used ? 1 : 0;
			times += entry->place ? 1 : 0;
			ready += entry->ready.linked ? 1 : 0;

			// one that nobody would wake again stays forever
			fuzz_quic_check (entry->place || entry->ready.linked);
			if (entry->place) fuzz_quic_check (endpoint->heap[entry->place - 1] == entry);
		}
		fuzz_quic_check (count == lists[i]->count);
		entries += count;
	}

	fuzz_quic_check (ids == endpoint->table_count);
	fuzz_quic_check (times == endpoint->heap_count);
	fuzz_quic_check (ready == endpoint->ready.count);
	fuzz_quic_check (entries <= endpoint->heap_size);
	for (size_t i = 1; i < endpoint->heap_count; i++) fuzz_quic_check (endpoint->heap[(i - 1) / 2]->time <= endpoint->heap[i]->time);

}

static u8 fuzz_endpoint_create (FuzzEndpoint *fuzz) {

	QuicParameters parameters;
	quic_parameters_init (&parameters);
	parameters.idle_timeout = FUZZ_ENDPOINT_IDLE;
	parameters.data = 100000;
	parameters.stream_data_bidi_local = 50000;
	parameters.stream_data_bidi_remote = 50000;
	parameters.streams_bidi = 4;
	quic_parameters_mark (&parameters, QUIC_PARAMETER_IDLE_TIMEOUT);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_DATA);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_REMOTE);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAMS_BIDI);

	QuicEndpointSettings settings;
	(void) memset (&settings, 0, sizeof (QuicEndpointSettings));
	settings.context = fuzz_endpoint_server;
	settings.parameters = &parameters;
	settings.secrets = &fuzz_endpoint_secrets;
	settings.owner.opened = fuzz_endpoint_opened;
	settings.owner.readable = fuzz_endpoint_readable;
	settings.owner.closed = fuzz_endpoint_closed;
	settings.endpoint_owner = fuzz;
	settings.n_loops = FUZZ_ENDPOINT_LOOPS;
	fuzz->endpoint = quic_endpoint_create (&settings);

	const u8 own[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };
	const u8 original[10] = { 5, 5, 5, 5, 5, 5, 5, 5, 5, 5 };
	QuicConnectionOptions options;
	(void) memset (&options, 0, sizeof (QuicConnectionOptions));
	options.context = fuzz_endpoint_client;
	options.server_name = "localhost";
	options.parameters = &parameters;
	options.peer = fuzz_endpoint_address (FUZZ_ENDPOINT_ADDRESSES);
	options.local = fuzz_endpoint_address (0);
	(void) quic_connection_id_set (&options.own_id, own, sizeof (own));
	(void) quic_connection_id_set (&options.original_id, original, sizeof (original));
	fuzz->client = quic_connection_create (&options);

	return (fuzz->endpoint && fuzz->client) ? 0 : 1;

}

static void fuzz_endpoint_step (FuzzEndpoint *fuzz, const u8 *header, const u8 *bytes, const size_t length) {

	const size_t place = header[1] % FUZZ_ENDPOINT_ADDRESSES;

	switch (header[0] % FUZZ_ENDPOINT_STEPS_COUNT) {
		case FUZZ_ENDPOINT_STEP_RAW: fuzz_endpoint_give (fuzz, place, bytes, length); break;

		// a short packet with an id that is there
		case FUZZ_ENDPOINT_STEP_KNOWN: {
			u8 datagram[FUZZ_ENDPOINT_SIZE + 1 + QUIC_ENDPOINT_ID_SIZE] = { 0x40 };
			const QuicEntry *entry = fuzz->endpoint->closed.first ? fuzz->endpoint->closed.first : fuzz->endpoint->live.first;
			if (entry) (void) memcpy (datagram + 1, entry->keys[header[1] % QUIC_IDS_MAX].id.bytes, QUIC_ENDPOINT_ID_SIZE);
			(void) memcpy (datagram + 1 + QUIC_ENDPOINT_ID_SIZE, bytes, length);
			fuzz_endpoint_give (fuzz, place, datagram, 1 + QUIC_ENDPOINT_ID_SIZE + length);
		} break;

		case FUZZ_ENDPOINT_STEP_SEALED: fuzz_endpoint_sealed (fuzz, place, header[1], bytes, length); break;

		case FUZZ_ENDPOINT_STEP_CLIENT: fuzz_endpoint_client_sends (fuzz, fuzz->place); break;

		case FUZZ_ENDPOINT_STEP_COPY: fuzz_endpoint_client_sends (fuzz, place); break;

		case FUZZ_ENDPOINT_STEP_MOVE:
			fuzz->place = place;
			fuzz->addresses[place].free = true;
			if (quic_connection_is_open (fuzz->client)) (void) quic_connection_ping (fuzz->client);
			break;

		case FUZZ_ENDPOINT_STEP_TIME: {
			fuzz->now += ((u64) header[1] * header[1]) * FUZZ_ENDPOINT_TIME;
			quic_connection_expire (fuzz->client, fuzz->now);
			quic_endpoint_expire (fuzz->endpoint, fuzz->now);
		} break;

		default: fuzz_endpoint_owner (fuzz, header[1]); break;
	}

}

// returns how many connections the server had
static unsigned int fuzz_endpoint_run (const u8 *data, const size_t size, const bool said) {

	FuzzEndpoint fuzz;
	(void) memset (&fuzz, 0, sizeof (FuzzEndpoint));
	fuzz.now = 1;

	if (!fuzz_endpoint_create (&fuzz)) {
		size_t half = 0;

		// the first byte: as if many handshakes were waiting
		if (size && (data[0] & 1)) half = QUIC_ENDPOINT_HALF_RETRY;

		// the hellos wait for their turn, and every client proves its address
		fuzz.endpoint->settings.greets = size && (data[0] & 2);
		fuzz.endpoint->settings.retries = size && (data[0] & 4);

		size_t position = 1;
		for (unsigned int i = 0; (i < FUZZ_ENDPOINT_STEPS) && ((position + FUZZ_ENDPOINT_HEADER) <= size); i++) {
			const u8 *header = data + position;
			position += FUZZ_ENDPOINT_HEADER;

			size_t length = ((((size_t) header[2]) << 8) | header[3]) % (FUZZ_ENDPOINT_SIZE + 1);
			if (length > (size - position)) length = size - position;

			fuzz.endpoint->half.count += half;
			fuzz_endpoint_step (&fuzz, header, data + position, length);
			fuzz.endpoint->half.count -= half;

			// the hellos that wait can be many or few
			if (header[0] & FUZZ_ENDPOINT_GREET) (void) quic_endpoint_greet (fuzz.endpoint, fuzz.now);

			fuzz_endpoint_sends (&fuzz);
			fuzz_endpoint_check (&fuzz);
			position += length;
		}
	}

	if (said) (void) fprintf (
		stderr, "client: state %d, error %llu, heard %llu, sent %llu\n", (int) fuzz.client->state, (unsigned long long) fuzz.client->error,
		(unsigned long long) fuzz.addresses[0].heard, (unsigned long long) fuzz.addresses[0].sent
	);

	quic_connection_delete (fuzz.client);
	quic_endpoint_delete (fuzz.endpoint);
	fuzz_quic_check (fuzz.opened == fuzz.closed);

	return fuzz.opened;

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	static bool started = false;
	if (!started) {
		started = true;
		fuzz_endpoint_start ();

		// the client of the steps has to get in, or most of them would do nothing
		const u8 steps[] = { 0, 3, 0, 0, 0, 3, 0, 0, 0, 6, 3, 0, 0, 3, 0, 0, 0 };
		fuzz_quic_check (fuzz_endpoint_run (steps, sizeof (steps), true) == 1);

		// its first message takes two datagrams, and each step only takes one of the ones that wait
		const u8 waits[] = { 2, 0x83, 0, 0, 0, 0x83, 0, 0, 0, 0x83, 0, 0, 0, 6, 3, 0, 0, 3, 0, 0, 0 };
		fuzz_quic_check (fuzz_endpoint_run (waits, sizeof (waits), true) == 1);
	}

	(void) fuzz_endpoint_run (data, size, false);

	return 0;

}
