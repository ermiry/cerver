#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <netinet/in.h>
#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/crypto/random.h"

#include "cerver/network/datagram.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#define QUIC_ENDPOINT_TABLE_MIN				64
#define QUIC_ENDPOINT_HEAP_MIN				16

// the times that an id of this side is made again when it is already in the table
#define QUIC_ENDPOINT_ID_TRIES				4

// where the random bytes of an id start
#define QUIC_ENDPOINT_ID_RANDOM				1

// an answer to an address that did not prove itself (RFC 9000 section 8.1)
#define QUIC_ENDPOINT_AMPLIFICATION			3

// a reset is always smaller than what it answers, and looks like any other packet (RFC 9000 section 10.3)
#define QUIC_ENDPOINT_RESET_ASKED_MIN		32
#define QUIC_ENDPOINT_RESET_MAX				48
#define QUIC_ENDPOINT_RESET_FIRST			0x40
#define QUIC_ENDPOINT_RESET_RANDOM			0x3f

#define QUIC_ENDPOINT_LONG_RETRY			0xf0
#define QUIC_ENDPOINT_LONG_BIT				0x80
#define QUIC_ENDPOINT_RANDOM_BITS			0x0f

// a version that nobody has: the clients must live with the ones that they do not know (RFC 9000 section 6.3)
#define QUIC_ENDPOINT_VERSION_OTHER			0x1a2a3a4a

#define QUIC_ENDPOINT_SECOND				1000000

#define QUIC_ENDPOINT_BYTE_BITS				8

#pragma region lists

static void quic_group_add (QuicEntryList *list, QuicEntry *entry) {

	entry->group.previous = list->last;
	entry->group.next = NULL;
	entry->group.linked = true;

	if (list->last) list->last->group.next = entry;
	else list->first = entry;

	list->last = entry;
	list->count += 1;

}

static void quic_group_remove (QuicEntryList *list, QuicEntry *entry) {

	if (entry->group.linked) {
		if (entry->group.previous) entry->group.previous->group.next = entry->group.next;
		else list->first = entry->group.next;

		if (entry->group.next) entry->group.next->group.previous = entry->group.previous;
		else list->last = entry->group.previous;

		entry->group.linked = false;
		list->count -= 1;
	}

}

static void quic_ready_add (QuicEndpoint *endpoint, QuicEntry *entry) {

	if (!entry->ready.linked) {
		QuicEntryList *list = &endpoint->ready;

		entry->ready.previous = list->last;
		entry->ready.next = NULL;
		entry->ready.linked = true;
		entry->turn = 0;

		if (list->last) list->last->ready.next = entry;
		else list->first = entry;

		list->last = entry;
		list->count += 1;
	}

}

static void quic_ready_remove (QuicEndpoint *endpoint, QuicEntry *entry) {

	if (entry->ready.linked) {
		QuicEntryList *list = &endpoint->ready;

		if (entry->ready.previous) entry->ready.previous->ready.next = entry->ready.next;
		else list->first = entry->ready.next;

		if (entry->ready.next) entry->ready.next->ready.previous = entry->ready.previous;
		else list->last = entry->ready.previous;

		entry->ready.linked = false;
		list->count -= 1;
	}

}

#pragma endregion

#pragma region times

static void quic_heap_put (QuicEndpoint *endpoint, const size_t place, QuicEntry *entry) {

	endpoint->heap[place] = entry;
	entry->place = place + 1;

}

static void quic_heap_up (QuicEndpoint *endpoint, size_t place) {

	QuicEntry *entry = endpoint->heap[place];
	while (place && (endpoint->heap[(place - 1) / 2]->time > entry->time)) {
		quic_heap_put (endpoint, place, endpoint->heap[(place - 1) / 2]);
		place = (place - 1) / 2;
	}

	quic_heap_put (endpoint, place, entry);

}

static void quic_heap_down (QuicEndpoint *endpoint, size_t place) {

	QuicEntry *entry = endpoint->heap[place];

	bool more = true;
	while (more) {
		size_t next = (place * 2) + 1;
		if (((next + 1) < endpoint->heap_count) && (endpoint->heap[next + 1]->time < endpoint->heap[next]->time)) next += 1;

		more = (next < endpoint->heap_count) && (endpoint->heap[next]->time < entry->time);
		if (more) {
			quic_heap_put (endpoint, place, endpoint->heap[next]);
			place = next;
		}
	}

	quic_heap_put (endpoint, place, entry);

}

static void quic_heap_remove (QuicEndpoint *endpoint, QuicEntry *entry) {

	if (entry->place) {
		const size_t place = entry->place - 1;
		entry->place = 0;
		endpoint->heap_count -= 1;

		if (place < endpoint->heap_count) {
			quic_heap_put (endpoint, place, endpoint->heap[endpoint->heap_count]);
			quic_heap_up (endpoint, place);
			quic_heap_down (endpoint, endpoint->heap[place]->place - 1);
		}
	}

}

// each entry has its place before it is used, so its time can always be set
static u8 quic_heap_reserve (QuicEndpoint *endpoint, const size_t count) {

	u8 retval = 0;

	if (count > endpoint->heap_size) {
		const size_t size = endpoint->heap_size ? (endpoint->heap_size * 2) : QUIC_ENDPOINT_HEAP_MIN;
		QuicEntry **heap = (QuicEntry **) realloc (endpoint->heap, size * sizeof (QuicEntry *));
		if (heap) {
			endpoint->heap = heap;
			endpoint->heap_size = size;
		}

		else retval = 1;
	}

	return retval;

}

static void quic_heap_set (QuicEndpoint *endpoint, QuicEntry *entry, const u64 time) {

	if (time == QUIC_TIME_NEVER) quic_heap_remove (endpoint, entry);

	else {
		entry->time = time;
		if (!entry->place) {
			endpoint->heap_count += 1;
			quic_heap_put (endpoint, endpoint->heap_count - 1, entry);
		}

		quic_heap_up (endpoint, entry->place - 1);
		quic_heap_down (endpoint, entry->place - 1);
	}

}

#pragma endregion

#pragma region table

// the bytes that this side chose are already at random
static u64 quic_table_own_hash (const QuicConnectionId *id) {

	u64 hash = 0;
	(void) memcpy (&hash, id->bytes + QUIC_ENDPOINT_ID_RANDOM, sizeof (hash));

	return hash;

}

static QuicEntryKey *quic_table_find (
	const QuicEndpoint *endpoint, const QuicConnectionId *id, const u64 hash, const struct sockaddr_storage *peer
) {

	QuicEntryKey *key = endpoint->table[hash & (endpoint->table_size - 1)];

	bool found = false;
	while (key && !found) {
		found = (key->hash == hash) && (key->chosen == (peer != NULL)) && quic_connection_id_equal (&key->id, id)
			&& (!peer || quic_address_equal (&key->entry->peer, peer));

		if (!found) key = key->next;
	}

	return key;

}

// without memory for a larger one the same table goes on, only slower
static void quic_table_grow (QuicEndpoint *endpoint) {

	const size_t size = endpoint->table_size * 2;
	QuicEntryKey **table = (QuicEntryKey **) calloc (size, sizeof (QuicEntryKey *));
	if (table) {
		for (size_t i = 0; i < endpoint->table_size; i++) {
			QuicEntryKey *key = endpoint->table[i];
			while (key) {
				QuicEntryKey *next = key->next;
				key->next = table[key->hash & (size - 1)];
				table[key->hash & (size - 1)] = key;
				key = next;
			}
		}

		free (endpoint->table);
		endpoint->table = table;
		endpoint->table_size = size;
	}

}

static u8 quic_table_add (QuicEntry *entry, const QuicConnectionId *id, const u64 hash, const bool chosen) {

	u8 retval = 1;

	QuicEndpoint *endpoint = entry->endpoint;
	if (endpoint->table_count >= endpoint->table_size) quic_table_grow (endpoint);

	for (size_t i = 0; (i < (QUIC_IDS_MAX + 1)) && retval; i++) {
		QuicEntryKey *key = &entry->keys[i];
		if (!key->used) {
			QuicEntryKey **place = &endpoint->table[hash & (endpoint->table_size - 1)];

			key->id = *id;
			key->hash = hash;
			key->chosen = chosen;
			key->entry = entry;
			key->used = true;
			key->next = *place;
			*place = key;

			endpoint->table_count += 1;
			retval = 0;
		}
	}

	return retval;

}

static void quic_table_remove (QuicEndpoint *endpoint, QuicEntryKey *key) {

	if (key->used) {
		QuicEntryKey **place = &endpoint->table[key->hash & (endpoint->table_size - 1)];
		while (*place != key) place = &(*place)->next;

		*place = key->next;
		key->used = false;
		endpoint->table_count -= 1;
	}

}

// the ids that the client chose are not used after its handshake
static void quic_table_forget_chosen (QuicEntry *entry) {

	for (size_t i = 0; i < (QUIC_IDS_MAX + 1); i++) {
		if (entry->keys[i].chosen) quic_table_remove (entry->endpoint, &entry->keys[i]);
	}

}

static u8 quic_endpoint_make_id (QuicEndpoint *endpoint, QuicConnectionId *id) {

	u8 retval = 1;

	(void) memset (id, 0, sizeof (QuicConnectionId));
	id->length = QUIC_ENDPOINT_ID_SIZE;
	id->bytes[0] = endpoint->settings.loop;

	for (unsigned int i = 0; (i < QUIC_ENDPOINT_ID_TRIES) && retval; i++) {
		if (cerver_crypto_random_bytes (id->bytes + QUIC_ENDPOINT_ID_RANDOM, QUIC_ENDPOINT_ID_SIZE - QUIC_ENDPOINT_ID_RANDOM)) {
			retval = quic_table_find (endpoint, id, quic_table_own_hash (id), NULL) ? 1 : 0;
		}
	}

	return retval;

}

static u8 quic_entry_make_id (void *entry_ptr, QuicConnectionId *id, u8 *token) {

	QuicEntry *entry = (QuicEntry *) entry_ptr;

	return quic_endpoint_make_id (entry->endpoint, id)
		|| quic_secrets_reset (entry->endpoint->settings.secrets, id, token)
		|| quic_table_add (entry, id, quic_table_own_hash (id), false);

}

static void quic_entry_retired_id (void *entry_ptr, const QuicConnectionId *id) {

	QuicEntry *entry = (QuicEntry *) entry_ptr;

	for (size_t i = 0; i < (QUIC_IDS_MAX + 1); i++) {
		QuicEntryKey *key = &entry->keys[i];
		if (key->used && !key->chosen && quic_connection_id_equal (&key->id, id)) quic_table_remove (entry->endpoint, key);
	}

}

#pragma endregion

#pragma region entries

// the ones of this second, with one more or none
static unsigned int quic_second_count (QuicAnswerLimit *limit, const u64 now, const unsigned int more) {

	if ((now - limit->start) >= QUIC_ENDPOINT_SECOND) {
		limit->start = now;
		limit->count = 0;
	}

	limit->count += more;

	return limit->count;

}

static bool quic_answer_is_allowed (QuicAnswerLimit *limits, const struct sockaddr_storage *peer, const u64 now) {

	return quic_second_count (&limits[quic_address_site (peer) % QUIC_ENDPOINT_ANSWERS_PARTS], now, 1) <= QUIC_ENDPOINT_ANSWERS_SECOND;

}

static void quic_entry_leave_group (QuicEntry *entry) {

	QuicEndpoint *endpoint = entry->endpoint;

	if (entry->half) {
		quic_group_remove (&endpoint->half, entry);
		if (entry->proved) endpoint->half_proved -= 1;

		// one that did not end its handshake had its cost, also when it leaves at once
		const bool confirmed = entry->connection && (entry->connection->state == QUIC_CONNECTION_STATE_CONFIRMED);
		if (!confirmed) {
			(void) quic_second_count (&endpoint->failed, endpoint->now, 1);

			const QuicOwner *owner = &endpoint->settings.owner;
			if (owner->failed && entry->connection) owner->failed (
				endpoint->settings.endpoint_owner, entry->connection,
				(endpoint->now >= entry->half_end) || (entry->connection->state == QUIC_CONNECTION_STATE_CLOSED)
			);
		}

		entry->half = false;
	}

	else quic_group_remove (entry->connection ? &endpoint->live : &endpoint->closed, entry);

}

static void quic_entry_delete (QuicEntry *entry) {

	QuicEndpoint *endpoint = entry->endpoint;

	quic_entry_leave_group (entry);
	quic_ready_remove (endpoint, entry);
	quic_heap_remove (endpoint, entry);

	quic_connection_delete (entry->connection);
	for (size_t i = 0; i < (QUIC_IDS_MAX + 1); i++) quic_table_remove (endpoint, &entry->keys[i]);

	free (entry->close);
	free (entry);

}

static void quic_entry_tell_closed (QuicEntry *entry) {

	if (entry->opened) {
		entry->opened = false;
		if (entry->endpoint->settings.owner.closed) entry->endpoint->settings.owner.closed (
			entry->owner, entry->connection->error, entry->connection->error_application
		);
	}

}

// the connection leaves its memory; what is left only knows its ids and what to answer (RFC 9000 section 10.2.1)
static void quic_entry_end (QuicEntry *entry, const u8 *bytes, const size_t length) {

	QuicEndpoint *endpoint = entry->endpoint;
	QuicConnection *connection = entry->connection;

	quic_entry_tell_closed (entry);

	const u64 time = connection->close_time;
	entry->peer = connection->path->peer;
	entry->local = connection->path->local;

	if (length) {
		entry->close = (u8 *) malloc (length);
		if (entry->close) {
			(void) memcpy (entry->close, bytes, length);
			entry->close_length = length;
		}
	}

	quic_entry_leave_group (entry);
	quic_ready_remove (endpoint, entry);

	// its ids stay in the table
	connection->ids.owner.retired = NULL;
	quic_connection_delete (connection);
	entry->connection = NULL;

	quic_group_add (&endpoint->closed, entry);
	quic_heap_set (endpoint, entry, time);

	if (endpoint->closed.count > QUIC_ENDPOINT_CLOSED_MAX) quic_entry_delete (endpoint->closed.first);

}

// tells the owner what happened, once the connection is not in the middle of something
static void quic_entry_tell (QuicEntry *entry) {

	const QuicOwner *owner = &entry->endpoint->settings.owner;
	QuicConnection *connection = entry->connection;

	if (entry->half && (connection->state == QUIC_CONNECTION_STATE_CONFIRMED)) {
		quic_entry_leave_group (entry);
		quic_group_add (&entry->endpoint->live, entry);
		// the token of a Retry can be used again while it is good: it leads here, and not to one more connection
		if (!entry->proved) quic_table_forget_chosen (entry);

		entry->owner = owner->opened ? owner->opened (entry->endpoint->settings.endpoint_owner, connection) : NULL;
		entry->opened = (entry->owner != NULL);
		if (!entry->opened) quic_connection_fail (connection, QUIC_ERROR_NONE, 0);
	}

	const bool news = connection->streams_news;
	const bool room = connection->streams_room;
	connection->streams_news = false;
	connection->streams_room = false;

	if (news && entry->opened && owner->readable && quic_connection_is_open (connection)) owner->readable (entry->owner, connection);
	if (room && entry->opened && owner->writable && quic_connection_is_open (connection)) owner->writable (entry->owner, connection);

}

static void quic_entry_set_time (QuicEntry *entry) {

	u64 time = quic_connection_deadline (entry->connection);
	if (entry->half && (entry->half_end < time)) time = entry->half_end;

	quic_heap_set (entry->endpoint, entry, time);

}

// after a datagram or a clock: the owner knows it, and the connection can have something to send
static void quic_entry_work (QuicEntry *entry) {

	quic_entry_tell (entry);

	const QuicConnectionState state = entry->connection->state;

	if (state == QUIC_CONNECTION_STATE_CLOSED) {
		quic_entry_tell_closed (entry);
		quic_entry_delete (entry);
	}

	// the peer closed: nothing is said (RFC 9000 section 10.2.2)
	else if (state == QUIC_CONNECTION_STATE_DRAINING) quic_entry_end (entry, NULL, 0);

	// its time is known once it has nothing more to send: before that it could be now, and hide the other ones
	else {
		quic_ready_add (entry->endpoint, entry);
		quic_heap_remove (entry->endpoint, entry);
	}

}

static void quic_entry_answer_close (QuicEntry *entry, const Datagram *datagram) {

	// only the address that it knows, each time less often and never more than three times what came
	if (entry->close && quic_address_equal (&entry->peer, &datagram->peer)) {
		entry->close_count += 1;
		entry->close_received += datagram->length;

		const bool often = (entry->close_count & (entry->close_count - 1)) != 0;
		const bool fits = ((entry->close_sent + entry->close_length) <= (entry->close_received * QUIC_ENDPOINT_AMPLIFICATION));

		if (!often && fits) {
			entry->close_due = true;
			quic_ready_add (entry->endpoint, entry);
		}
	}

}

#pragma endregion

#pragma region answers

// the place of the next answer, NULL when too many of them wait
static QuicAnswer *quic_answer_next (QuicEndpoint *endpoint, const Datagram *datagram) {

	QuicAnswer *answer = NULL;

	if (endpoint->answers_count < QUIC_ENDPOINT_ANSWERS_MAX) {
		answer = &endpoint->answers[(endpoint->answers_start + endpoint->answers_count) % QUIC_ENDPOINT_ANSWERS_MAX];
		answer->peer = datagram->peer;
		answer->local = datagram->local;
		answer->length = 0;
	}

	return answer;

}

// it is sent only when it was written whole
static void quic_answer_done (QuicEndpoint *endpoint, QuicAnswer *answer, const u8 failed, const size_t length) {

	if (!failed) {
		answer->length = length;
		endpoint->answers_count += 1;
	}

}

static u8 quic_answer_write_id (QuicWriter *writer, const QuicConnectionId *id) {

	return quic_writer_byte (writer, id->length) || quic_writer_put (writer, id->bytes, id->length);

}

static u8 quic_answer_write_version (QuicWriter *writer, const u32 version) {

	u8 retval = 0;
	for (size_t i = sizeof (version); !retval && (i > 0); i--) {
		retval = quic_writer_byte (writer, (u8) (version >> ((i - 1) * QUIC_ENDPOINT_BYTE_BITS)));
	}

	return retval;

}

// the versions of this side (RFC 9000 section 17.2.1)
static void quic_endpoint_negotiate (QuicEndpoint *endpoint, const Datagram *datagram, const QuicPacket *packet) {

	QuicAnswer *answer = quic_answer_is_allowed (endpoint->negotiations, &datagram->peer, endpoint->now)
		? quic_answer_next (endpoint, datagram) : NULL;

	u8 first = 0;
	if (answer && cerver_crypto_random_bytes (&first, sizeof (first))) {
		QuicWriter writer;
		quic_writer_init (&writer, answer->bytes, sizeof (answer->bytes));

		const u8 failed = quic_writer_byte (&writer, (u8) (first | QUIC_ENDPOINT_LONG_BIT))
			|| quic_answer_write_version (&writer, QUIC_VERSION_NEGOTIATION)
			|| quic_answer_write_id (&writer, &packet->source)
			|| quic_answer_write_id (&writer, &packet->destination)
			|| quic_answer_write_version (&writer, QUIC_VERSION_1)
			|| quic_answer_write_version (&writer, QUIC_ENDPOINT_VERSION_OTHER);

		quic_answer_done (endpoint, answer, failed, writer.length);
	}

}

// the client has to say it again from its true address, and nothing is remembered (RFC 9000 section 8.1.2)
static void quic_endpoint_retry (QuicEndpoint *endpoint, const Datagram *datagram, const QuicPacket *packet) {

	QuicAnswer *answer = quic_answer_next (endpoint, datagram);

	u8 first = 0;
	QuicConnectionId id;
	u8 token[QUIC_TOKEN_SIZE_MAX];
	size_t token_length = 0;

	const bool possible = answer && cerver_crypto_random_bytes (&first, sizeof (first))
		&& !quic_endpoint_make_id (endpoint, &id)
		&& !quic_connection_id_equal (&id, &packet->destination)
		&& !quic_token_write (
			endpoint->settings.secrets, &datagram->peer, &packet->destination, &id, endpoint->now, token, &token_length
		);

	if (possible) {
		QuicWriter writer;
		quic_writer_init (&writer, answer->bytes, sizeof (answer->bytes) - QUIC_TAG_SIZE);

		const u8 failed = quic_writer_byte (&writer, (u8) (QUIC_ENDPOINT_LONG_RETRY | (first & QUIC_ENDPOINT_RANDOM_BITS)))
			|| quic_answer_write_version (&writer, QUIC_VERSION_1)
			|| quic_answer_write_id (&writer, &packet->source)
			|| quic_answer_write_id (&writer, &id)
			|| quic_writer_put (&writer, token, token_length)
			|| quic_retry_tag (&packet->destination, answer->bytes, writer.length, answer->bytes + writer.length);

		quic_answer_done (endpoint, answer, failed, writer.length + QUIC_TAG_SIZE);
	}

}

// a connection that does not start: its keys are the ones that anyone can make from the first packet
static void quic_endpoint_refuse (
	QuicEndpoint *endpoint, const Datagram *datagram, const QuicPacket *packet, const QuicError error
) {

	QuicAnswer *answer = quic_answer_is_allowed (endpoint->closes, &datagram->peer, endpoint->now)
		? quic_answer_next (endpoint, datagram) : NULL;

	QuicKeys keys;
	(void) memset (&keys, 0, sizeof (QuicKeys));

	u8 client[QUIC_SECRET_SIZE_MAX];
	u8 server[QUIC_SECRET_SIZE_MAX];
	const bool possible = answer && !quic_secret_initial (&packet->destination, client, server)
		&& !quic_keys_create (&keys, QUIC_CIPHER_AES_128_GCM, server, true, false, NULL);

	if (possible) {
		QuicPacket close;
		(void) memset (&close, 0, sizeof (QuicPacket));
		close.type = QUIC_PACKET_TYPE_INITIAL;
		close.destination = packet->source;
		close.source = packet->destination;

		QuicFrame frame;
		(void) memset (&frame, 0, sizeof (QuicFrame));
		frame.type = QUIC_FRAME_TYPE_CONNECTION_CLOSE;
		frame.as.close.error = error;

		const size_t number_length = 1;
		const size_t header_length = quic_packet_header_size (&close, number_length);

		QuicWriter payload;
		quic_writer_init (
			&payload, answer->bytes + header_length, sizeof (answer->bytes) - header_length - QUIC_TAG_SIZE
		);
		QuicWriter header;
		quic_writer_init (&header, answer->bytes, header_length);

		// the frame has at least the bytes that the sample of the header needs
		const u8 failed = quic_frame_write (&payload, &frame)
			|| quic_packet_header_write (&header, &close, false, 0, number_length, payload.length)
			|| quic_protection_seal (&keys, answer->bytes, header_length - number_length, number_length, payload.length, 0);

		quic_answer_done (endpoint, answer, failed, header_length + payload.length + QUIC_TAG_SIZE);
	}

	quic_keys_end (&keys);

}

// a connection that this side does not know, or not anymore (RFC 9000 section 10.3)
static void quic_endpoint_reset (QuicEndpoint *endpoint, const Datagram *datagram, const QuicPacket *packet) {

	QuicAnswer *answer = ((datagram->length >= QUIC_ENDPOINT_RESET_ASKED_MIN) && quic_answer_is_allowed (endpoint->resets, &datagram->peer, endpoint->now))
		? quic_answer_next (endpoint, datagram) : NULL;

	if (answer) {
		const size_t length = (datagram->length > QUIC_ENDPOINT_RESET_MAX) ? QUIC_ENDPOINT_RESET_MAX : (datagram->length - 1);

		const bool written = cerver_crypto_random_bytes (answer->bytes, length) && !quic_secrets_reset (
			endpoint->settings.secrets, &packet->destination, answer->bytes + length - QUIC_RESET_TOKEN_SIZE
		);

		answer->bytes[0] = (u8) (QUIC_ENDPOINT_RESET_FIRST | (answer->bytes[0] & QUIC_ENDPOINT_RESET_RANDOM));
		quic_answer_done (endpoint, answer, written ? 0 : 1, length);
	}

}

#pragma endregion

#pragma region hellos

static QuicHello *quic_hellos_first (QuicEndpoint *endpoint, QuicHellos *hellos) {

	QuicHello *hello = hellos->first;
	if (hello) {
		hellos->first = hello->next;
		if (!hellos->first) hellos->last = NULL;
		endpoint->hellos_count -= 1;
	}

	return hello;

}

static QuicHello *quic_hello_take (QuicEndpoint *endpoint) {

	return quic_hellos_first (endpoint, endpoint->hellos_proved.first ? &endpoint->hellos_proved : &endpoint->hellos);

}

// whether the hellos of the address of a client that proved it take the places of the ones of other addresses that did
static bool quic_hellos_are_full (const QuicEndpoint *endpoint, const struct sockaddr_storage *peer) {

	size_t proved = 0;
	size_t count = 0;

	for (const QuicHello *hello = endpoint->hellos_proved.first; hello; hello = hello->next) {
		proved += 1;
		if (quic_address_same_site (&hello->datagram.peer, peer)) count += 1;
	}

	return (proved >= (QUIC_ENDPOINT_HELLOS_MAX / 2)) && (count >= QUIC_ENDPOINT_HELLOS_ADDRESS);

}

// without a place, or without memory, it is lost as any other datagram: the client says it again
static void quic_hello_add (QuicEndpoint *endpoint, const Datagram *datagram, const bool proved) {

	// addresses that nobody proved do not leave out a client that did: the oldest one of them goes
	if (proved && endpoint->hellos.first && (endpoint->hellos_count >= QUIC_ENDPOINT_HELLOS_MAX)) {
		free (quic_hellos_first (endpoint, &endpoint->hellos));
		endpoint->hellos_dropped += 1;
	}

	QuicHello *hello = (endpoint->hellos_count < QUIC_ENDPOINT_HELLOS_MAX)
		? (QuicHello *) malloc (sizeof (QuicHello) + datagram->length) : NULL;

	if (hello) {
		QuicHellos *hellos = proved ? &endpoint->hellos_proved : &endpoint->hellos;

		hello->next = NULL;
		hello->datagram = *datagram;
		hello->datagram.data = hello->bytes;
		(void) memcpy (hello->bytes, datagram->data, datagram->length);

		if (hellos->last) hellos->last->next = hello;
		else hellos->first = hello;

		hellos->last = hello;
		endpoint->hellos_count += 1;
	}

	else endpoint->hellos_dropped += 1;

}

// a hello can take many datagrams: whether another one of the same client waits. It is only looked for between a few
static bool quic_hello_waits (const QuicEndpoint *endpoint, const Datagram *datagram, const QuicPacket *packet) {

	bool waits = false;

	const QuicHello *hello = (endpoint->hellos_count <= QUIC_ENDPOINT_HELLOS_LOOK) ? endpoint->hellos.first : NULL;
	while (hello && !waits) {
		QuicPacket other;
		waits = quic_address_equal (&hello->datagram.peer, &datagram->peer)
			&& !quic_packet_parse (&other, hello->bytes, hello->datagram.length, 0, QUIC_ENDPOINT_ID_SIZE)
			&& (other.destination.length == packet->destination.length)
			&& !memcmp (other.destination.bytes, packet->destination.bytes, packet->destination.length);

		hello = hello->next;
	}

	return waits;

}

static void quic_hellos_end (QuicEndpoint *endpoint) {

	QuicHello *hello = NULL;
	while ((hello = quic_hello_take (endpoint))) free (hello);

}

// the first packets of a client, until the server answered them: they make the signature of the certificate
static bool quic_entry_waits_hello (const QuicEntry *entry, const QuicPacket *packet) {

	return (packet->type == QUIC_PACKET_TYPE_INITIAL) && entry->half
		&& !entry->connection->spaces[QUIC_LEVEL_HANDSHAKE].write.ready;

}

#pragma endregion

#pragma region receive

// the handshakes of an address that proved itself: they are few until many wait
static bool quic_endpoint_address_is_full (const QuicEndpoint *endpoint, const struct sockaddr_storage *peer) {

	size_t count = 0;

	if (endpoint->half_proved >= QUIC_ENDPOINT_HALF_ADDRESS) {
		for (const QuicEntry *entry = endpoint->half.first; entry; entry = entry->group.next) {
			if (entry->proved && quic_address_same_site (&entry->connection->path->peer, peer)) count += 1;
		}
	}

	return count >= QUIC_ENDPOINT_HALF_ADDRESS;

}

// a handshake that had its time: they are in the order in which they started
static bool quic_entry_is_old (const QuicEntry *entry) {

	return entry->endpoint->now >= ((entry->half_end - QUIC_ENDPOINT_HALF_TIME) + QUIC_ENDPOINT_HALF_AGE);

}

// the oldest handshake of an address that proved itself, NULL when it did not have its time yet
static QuicEntry *quic_endpoint_oldest_of (const QuicEndpoint *endpoint, const struct sockaddr_storage *peer) {

	QuicEntry *entry = endpoint->half.first;
	while (entry && !(entry->proved && quic_address_same_site (&entry->connection->path->peer, peer))) entry = entry->group.next;

	return (entry && quic_entry_is_old (entry)) ? entry : NULL;

}

// the handshake that leaves when there is no place for another one: the oldest of the address that has the most of the
// oldest ones, when it has too many, and the oldest of all without one. NULL when none had its time
static QuicEntry *quic_endpoint_oldest (const QuicEndpoint *endpoint) {

	QuicEntry *entries[QUIC_ENDPOINT_HALF_LOOK];
	size_t count = 0;

	for (
		QuicEntry *entry = endpoint->half.first;
		entry && (count < QUIC_ENDPOINT_HALF_LOOK) && quic_entry_is_old (entry);
		entry = entry->group.next
	) {
		entries[count] = entry;
		count += 1;
	}

	QuicEntry *oldest = count ? entries[0] : NULL;
	size_t most = count / QUIC_ENDPOINT_HALF_SHARE;

	for (size_t i = 0; i < count; i++) {
		size_t same = 0;
		for (size_t j = i; j < count; j++) {
			if (quic_address_same_site (&entries[i]->connection->path->peer, &entries[j]->connection->path->peer)) same += 1;
		}

		if (same > most) {
			most = same;
			oldest = entries[i];
		}
	}

	return oldest;

}

// whether a client that proved its address has a place, also the one of a handshake that did not end in its time: then
// that one leaves when the new one starts
static bool quic_endpoint_has_place (
	const QuicEndpoint *endpoint, const struct sockaddr_storage *peer, const bool full, QuicEntry **leaves
) {

	const bool crowded = quic_endpoint_address_is_full (endpoint, peer);

	*leaves = NULL;
	if (crowded) *leaves = quic_endpoint_oldest_of (endpoint, peer);
	else if (full) *leaves = quic_endpoint_oldest (endpoint);

	return *leaves || (!crowded && !full);

}

// many clients that wait, or that failed in this second: the next ones prove their address first
// the false ones never have more than half of the places that are free
static bool quic_endpoint_is_pressed (QuicEndpoint *endpoint) {

	const size_t most = endpoint->settings.connections_max;
	const size_t left = (most > endpoint->live.count) ? (most - endpoint->live.count) : 0;

	const size_t half = endpoint->half.count + endpoint->hellos_count;

	return endpoint->settings.retries || (half >= QUIC_ENDPOINT_HALF_RETRY)
		|| (most && ((half * 2) >= left))
		|| (quic_second_count (&endpoint->failed, endpoint->now, 0) >= QUIC_ENDPOINT_FAILED_RETRY);

}

static u8 quic_entry_start (
	QuicEntry *entry, const Datagram *datagram, const QuicPacket *packet, const QuicConnectionId *original
) {

	QuicEndpoint *endpoint = entry->endpoint;

	u64 hash = 0;
	QuicConnectionId own;
	u8 token[QUIC_RESET_TOKEN_SIZE];

	u8 retval = quic_heap_reserve (endpoint, endpoint->half.count + endpoint->live.count + endpoint->closed.count + 1)
		|| quic_entry_make_id (entry, &own, token)
		|| quic_secrets_hash (endpoint->settings.secrets, &packet->destination, &datagram->peer, &hash)
		|| quic_table_add (entry, &packet->destination, hash, true);

	if (!retval) {
		QuicIdsOwner ids;
		(void) memset (&ids, 0, sizeof (QuicIdsOwner));
		ids.owner = entry;
		ids.make = quic_entry_make_id;
		ids.retired = quic_entry_retired_id;

		QuicConnectionOptions options;
		(void) memset (&options, 0, sizeof (QuicConnectionOptions));
		CryptoTlsContext *current = endpoint->settings.context_get ?
			endpoint->settings.context_get (endpoint->settings.context_owner) : NULL;
		options.context = current ? current : endpoint->settings.context;
		options.protocol = endpoint->settings.protocol;
		options.server = true;
		options.own_id = own;
		options.original_id = original ? *original : packet->destination;
		options.peer_id = packet->source;
		options.peer = datagram->peer;
		options.local = datagram->local;
		options.proved = (original != NULL);
		options.retried = (original != NULL);
		options.retry_id = packet->destination;
		options.ids = &ids;
		options.reset_token = token;
		options.parameters = &endpoint->parameters;

		entry->connection = options.context ? quic_connection_create (&options) : NULL;
		retval = entry->connection ? 0 : 1;

		// the session has its own reference
		if (current) cerver_crypto_provider_tls_context_release (current);
	}

	return retval;

}

// whether the first packet of a client opens with the keys that anyone can make from it. It is opened in a copy, before the
// session and the connection of its client are made: what does not open costs only this
static bool quic_endpoint_opens (const Datagram *datagram, const QuicPacket *packet) {

	bool opens = false;
	u64 failed = 0;

	u8 client[QUIC_SECRET_SIZE_MAX];
	u8 server[QUIC_SECRET_SIZE_MAX];

	QuicKeys keys;
	(void) memset (&keys, 0, sizeof (QuicKeys));

	u8 bytes[QUIC_UDP_PAYLOAD_SIZE_OWN];
	if (
		(datagram->length <= sizeof (bytes))
		&& !quic_secret_initial (&packet->destination, client, server)
		&& !quic_keys_create (&keys, QUIC_CIPHER_AES_128_GCM, client, false, false, &failed)
	) {
		(void) memcpy (bytes, datagram->data, datagram->length);

		QuicPayload payload;
		opens = (quic_protection_open (&keys, packet, bytes, 0, &payload) == QUIC_OPEN_RESULT_DONE);
	}

	quic_keys_end (&keys);

	return opens;

}

// the first packet of a client: nothing stays of the ones that do not open
// returns whether its handshake started
static bool quic_endpoint_accept (
	QuicEndpoint *endpoint, Datagram *datagram, const QuicPacket *packet, const QuicConnectionId *original
) {

	bool started = false;

	const bool opens = quic_endpoint_opens (datagram, packet);
	if (!opens) endpoint->hellos_unopened += 1;

	QuicEntry *entry = opens ? (QuicEntry *) calloc (1, sizeof (QuicEntry)) : NULL;
	if (entry) {
		entry->endpoint = endpoint;
		entry->peer = datagram->peer;
		entry->local = datagram->local;
		entry->proved = (original != NULL);
		entry->half = true;
		entry->half_end = endpoint->now + QUIC_ENDPOINT_HALF_TIME;

		quic_group_add (&endpoint->half, entry);
		if (entry->proved) endpoint->half_proved += 1;

		started = !quic_entry_start (entry, datagram, packet, original);
		if (started) {
			quic_connection_receive (entry->connection, datagram, endpoint->now);
			started = (entry->connection->opened > 0);
		}

		if (started) quic_entry_work (entry);
		else quic_entry_delete (entry);
	}

	return started;

}

static void quic_endpoint_initial (QuicEndpoint *endpoint, Datagram *datagram, const QuicPacket *packet, const bool later) {

	const bool possible = (datagram->length >= QUIC_DATAGRAM_SIZE_MIN)
		&& (packet->destination.length >= QUIC_ORIGINAL_ID_SIZE_MIN);

	const size_t count = endpoint->half.count + endpoint->live.count;
	const bool full = (endpoint->half.count >= QUIC_ENDPOINT_HALF_MAX)
		|| (endpoint->settings.connections_max && (count >= endpoint->settings.connections_max));

	// one that is full has a place only when a handshake can leave its own. The first one is the oldest: which one leaves
	// is looked for later, only for a client that proved its address
	const bool changes = endpoint->half.first && quic_entry_is_old (endpoint->half.first);

	if (possible && (endpoint->closing || (full && !changes))) quic_endpoint_refuse (endpoint, datagram, packet, QUIC_ERROR_CONNECTION_REFUSED);

	else if (possible) {
		QuicEntry *leaves = NULL;
		QuicConnectionId original;
		const QuicTokenResult result = quic_token_read (
			endpoint->settings.secrets, packet->token, packet->token_length, &datagram->peer,
			&packet->destination, endpoint->now, &original
		);

		switch (result) {
			case QUIC_TOKEN_RESULT_INVALID:
				quic_endpoint_refuse (endpoint, datagram, packet, QUIC_ERROR_INVALID_TOKEN);
				break;

			case QUIC_TOKEN_RESULT_VALID:
				// one without a place does not wait for its turn: it would leave out the ones of other addresses
				if (!quic_endpoint_has_place (endpoint, &datagram->peer, full, &leaves)) {
					quic_endpoint_refuse (endpoint, datagram, packet, QUIC_ERROR_CONNECTION_REFUSED);
				}
				// it says its hello again: some of it can be waiting already, so it is not refused
				else if (later && quic_hellos_are_full (endpoint, &datagram->peer)) endpoint->hellos_dropped += 1;
				else if (later) quic_hello_add (endpoint, datagram, true);
				else if (quic_endpoint_accept (endpoint, datagram, packet, &original) && leaves) quic_entry_delete (leaves);
				break;

			default:
				// the rest of a hello is not one more client, neither when it arrives nor when its turn comes: one
				// that waited was measured with the others when it arrived
				if (later && quic_hello_waits (endpoint, datagram, packet)) quic_hello_add (endpoint, datagram, false);
				else if (full || ((later || !endpoint->settings.greets) && quic_endpoint_is_pressed (endpoint))) {
					quic_endpoint_retry (endpoint, datagram, packet);
				}
				else if (later) quic_hello_add (endpoint, datagram, false);
				else (void) quic_endpoint_accept (endpoint, datagram, packet, NULL);
				break;
		}
	}

}

static QuicEntry *quic_endpoint_find (const QuicEndpoint *endpoint, const Datagram *datagram, const QuicPacket *packet) {

	QuicEntryKey *key = NULL;

	if (packet->destination.length == QUIC_ENDPOINT_ID_SIZE) {
		key = quic_table_find (endpoint, &packet->destination, quic_table_own_hash (&packet->destination), NULL);
	}

	u64 hash = 0;
	if (
		!key && (packet->type == QUIC_PACKET_TYPE_INITIAL)
		&& !quic_secrets_hash (endpoint->settings.secrets, &packet->destination, &datagram->peer, &hash)
	) key = quic_table_find (endpoint, &packet->destination, hash, &datagram->peer);

	return key ? key->entry : NULL;

}

// later: a hello waits for its turn
static QuicEndpointResult quic_endpoint_take (QuicEndpoint *endpoint, Datagram *datagram, const bool later) {

	QuicEndpointResult result = QUIC_ENDPOINT_RESULT_TAKEN;

	QuicPacket packet;
	if (!quic_packet_parse (&packet, datagram->data, datagram->length, 0, QUIC_ENDPOINT_ID_SIZE)) {
		QuicEntry *entry = quic_endpoint_find (endpoint, datagram, &packet);

		const bool other = (packet.destination.length == QUIC_ENDPOINT_ID_SIZE)
			&& (packet.destination.bytes[0] != endpoint->settings.loop);
		const bool exists = other && (packet.destination.bytes[0] < endpoint->settings.n_loops);

		if (packet.type == QUIC_PACKET_TYPE_UNKNOWN) {
			if (datagram->length >= QUIC_DATAGRAM_SIZE_MIN) quic_endpoint_negotiate (endpoint, datagram, &packet);
		}

		else if (entry && entry->connection && later && quic_entry_waits_hello (entry, &packet)) {
			quic_hello_add (endpoint, datagram, entry->proved);
		}

		else if (entry && entry->connection) {
			quic_connection_receive (entry->connection, datagram, endpoint->now);
			quic_entry_work (entry);
		}

		else if (entry) quic_entry_answer_close (entry, datagram);

		// a reset is never sent for a connection that another thread can have (RFC 9000 section 21.11)
		// an id that a client chose can also look like one of another thread: that one takes it
		else if (exists && (
			(packet.type == QUIC_PACKET_TYPE_INITIAL) || (packet.type == QUIC_PACKET_TYPE_SHORT)
			|| (packet.type == QUIC_PACKET_TYPE_HANDSHAKE)
		)) result = QUIC_ENDPOINT_RESULT_OTHER;

		else if (packet.type == QUIC_PACKET_TYPE_INITIAL) quic_endpoint_initial (endpoint, datagram, &packet, later);

		else if (!other && (packet.type == QUIC_PACKET_TYPE_SHORT)) quic_endpoint_reset (endpoint, datagram, &packet);
	}

	return result;

}

QuicEndpointResult quic_endpoint_receive (QuicEndpoint *endpoint, Datagram *datagram, const u64 now) {

	if (now > endpoint->now) endpoint->now = now;

	return quic_endpoint_take (endpoint, datagram, endpoint->settings.greets);

}

// a hello can end in an answer: without a place for it, it waits until they are sent
bool quic_endpoint_can_greet (const QuicEndpoint *endpoint) {

	return endpoint->hellos_count && (endpoint->answers_count < QUIC_ENDPOINT_ANSWERS_MAX);

}

bool quic_endpoint_greet (QuicEndpoint *endpoint, const u64 now) {

	if (now > endpoint->now) endpoint->now = now;

	QuicHello *hello = quic_endpoint_can_greet (endpoint) ? quic_hello_take (endpoint) : NULL;
	const bool found = (hello != NULL);
	if (found) {
		(void) quic_endpoint_take (endpoint, &hello->datagram, false);
		free (hello);
	}

	return found;

}

#pragma endregion

#pragma region send

static bool quic_endpoint_send_answer (QuicEndpoint *endpoint, Datagram *datagram, const size_t size) {

	bool sent = false;

	if (endpoint->answers_count) {
		const QuicAnswer *answer = &endpoint->answers[endpoint->answers_start];

		sent = (answer->length <= size);
		if (sent) {
			(void) memcpy (datagram->data, answer->bytes, answer->length);
			datagram->length = answer->length;
			datagram->peer = answer->peer;
			datagram->local = answer->local;
			datagram->ecn = 0;

			endpoint->answers_start = (endpoint->answers_start + 1) % QUIC_ENDPOINT_ANSWERS_MAX;
			endpoint->answers_count -= 1;
		}
	}

	return sent;

}

static bool quic_entry_send_close (QuicEntry *entry, Datagram *datagram, const size_t size) {

	const bool sent = entry->close_due && (entry->close_length <= size);
	if (sent) {
		(void) memcpy (datagram->data, entry->close, entry->close_length);
		datagram->length = entry->close_length;
		datagram->peer = entry->peer;
		datagram->local = entry->local;
		datagram->ecn = 0;

		entry->close_sent += entry->close_length;
	}

	entry->close_due = false;
	quic_ready_remove (entry->endpoint, entry);

	return sent;

}

static bool quic_entry_send (QuicEntry *entry, Datagram *datagram, const size_t size) {

	QuicEndpoint *endpoint = entry->endpoint;

	const bool sent = quic_connection_send (entry->connection, datagram, size, endpoint->now);
	const QuicConnectionState state = entry->connection->state;

	// its close was said: only a copy of it stays. One that failed while it wrote did not say it yet
	if (sent && (state == QUIC_CONNECTION_STATE_CLOSING) && !entry->connection->close_due) quic_entry_end (entry, datagram->data, datagram->length);

	else if (sent) {
		entry->turn += 1;

		if (entry->turn >= QUIC_ENDPOINT_TURN) {
			quic_ready_remove (endpoint, entry);
			quic_ready_add (endpoint, entry);
		}
	}

	else {
		quic_ready_remove (endpoint, entry);

		if (state == QUIC_CONNECTION_STATE_CLOSED) {
			quic_entry_tell_closed (entry);
			quic_entry_delete (entry);
		}

		else quic_entry_set_time (entry);
	}

	return sent;

}

bool quic_endpoint_send (QuicEndpoint *endpoint, Datagram *datagram, const size_t size, const u64 now) {

	if (now > endpoint->now) endpoint->now = now;

	bool sent = quic_endpoint_send_answer (endpoint, datagram, size);

	while (!sent && endpoint->ready.first) {
		QuicEntry *entry = endpoint->ready.first;

		sent = entry->connection ? quic_entry_send (entry, datagram, size) : quic_entry_send_close (entry, datagram, size);
	}

	return sent;

}

void quic_endpoint_wake (QuicEndpoint *endpoint, const QuicConnection *connection) {

	const QuicEntry *found = connection ? (const QuicEntry *) connection->ids.owner.owner : NULL;
	if (found && (found->endpoint == endpoint)) quic_ready_add (endpoint, (QuicEntry *) found);

}

#pragma endregion

#pragma region time

u64 quic_endpoint_deadline (const QuicEndpoint *endpoint) {

	return endpoint->heap_count ? endpoint->heap[0]->time : QUIC_TIME_NEVER;

}

void quic_endpoint_expire (QuicEndpoint *endpoint, const u64 now) {

	if (now > endpoint->now) endpoint->now = now;

	// each one leaves the heap until its datagrams are sent
	while (endpoint->heap_count && (endpoint->heap[0]->time <= endpoint->now)) {
		QuicEntry *entry = endpoint->heap[0];

		if (!entry->connection || (entry->half && (endpoint->now >= entry->half_end))) quic_entry_delete (entry);

		else {
			quic_connection_expire (entry->connection, endpoint->now);
			quic_entry_work (entry);
		}
	}

}

#pragma endregion

#pragma region main

QuicEndpoint *quic_endpoint_create (const QuicEndpointSettings *settings) {

	QuicEndpoint *endpoint = quic_provider_available () ? (QuicEndpoint *) calloc (1, sizeof (QuicEndpoint)) : NULL;

	if (endpoint) {
		endpoint->settings = *settings;
		endpoint->parameters = *settings->parameters;
		endpoint->settings.parameters = &endpoint->parameters;

		endpoint->table_size = QUIC_ENDPOINT_TABLE_MIN;
		endpoint->table = (QuicEntryKey **) calloc (endpoint->table_size, sizeof (QuicEntryKey *));
		endpoint->answers = (QuicAnswer *) malloc (QUIC_ENDPOINT_ANSWERS_MAX * sizeof (QuicAnswer));

		if (!endpoint->table || !endpoint->answers) {
			quic_endpoint_delete (endpoint);
			endpoint = NULL;
		}
	}

	return endpoint;

}

void quic_endpoint_close (QuicEndpoint *endpoint) {

	endpoint->closing = true;
	quic_hellos_end (endpoint);

	for (QuicEntry *entry = endpoint->half.first; entry; entry = entry->group.next) {
		quic_connection_fail (entry->connection, QUIC_ERROR_NONE, 0);
		quic_ready_add (endpoint, entry);
	}

	for (QuicEntry *entry = endpoint->live.first; entry; entry = entry->group.next) {
		quic_connection_fail (entry->connection, QUIC_ERROR_NONE, 0);
		quic_ready_add (endpoint, entry);
	}

}

void quic_endpoint_delete (void *endpoint_ptr) {

	QuicEndpoint *endpoint = (QuicEndpoint *) endpoint_ptr;
	if (endpoint) {
		quic_hellos_end (endpoint);

		QuicEntryList *lists[] = { &endpoint->half, &endpoint->live, &endpoint->closed };
		for (size_t i = 0; i < (sizeof (lists) / sizeof (lists[0])); i++) {
			while (lists[i]->first) {
				QuicEntry *entry = lists[i]->first;
				if (entry->connection) quic_entry_tell_closed (entry);
				quic_entry_delete (entry);
			}
		}

		free (endpoint->table);
		free (endpoint->heap);
		free (endpoint->answers);
		free (endpoint);
	}

}

#pragma endregion
