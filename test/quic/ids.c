#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"

#define IDS_TEST_LENGTH					8
#define IDS_TEST_TIME					1000

typedef struct IdsOwner {

	unsigned int made;
	unsigned int retired;
	bool fails;

} IdsOwner;

static void ids_id (QuicConnectionId *id, const u8 value) {

	(void) memset (id, 0, sizeof (QuicConnectionId));
	id->length = IDS_TEST_LENGTH;
	(void) memset (id->bytes, value, IDS_TEST_LENGTH);

}

static u8 ids_make (void *owner_ptr, QuicConnectionId *id, u8 *token) {

	IdsOwner *owner = (IdsOwner *) owner_ptr;
	if (!owner->fails) {
		owner->made += 1;
		ids_id (id, (u8) owner->made);
		(void) memset (token, (int) owner->made, QUIC_RESET_TOKEN_SIZE);
	}

	return owner->fails ? 1 : 0;

}

static void ids_retired (void *owner_ptr, const QuicConnectionId *id) {

	(void) id;
	((IdsOwner *) owner_ptr)->retired += 1;

}

static void ids_create (QuicIds *ids, IdsOwner *owner) {

	(void) memset (owner, 0, sizeof (IdsOwner));

	QuicConnectionId own;
	ids_id (&own, 0xff);
	const QuicIdsOwner callbacks = { owner, ids_make, ids_retired };
	quic_ids_init (ids, &own, &callbacks);

	QuicParameters parameters;
	quic_parameters_init (&parameters);
	QuicConnectionId peer;
	ids_id (&peer, 0xee);
	quic_ids_start (ids, &peer, &parameters);

}

// writes what waits; returns how many frames
static unsigned int ids_write (QuicIds *ids, QuicSentPacket *packet) {

	u8 bytes[1200];
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));
	(void) memset (packet, 0, sizeof (QuicSentPacket));
	quic_ids_write (ids, &writer, packet);

	return packet->n_frames;

}

static QuicError ids_receive (QuicIds *ids, const u64 sequence, const u64 retire, const u8 value) {

	QuicIdFrame frame;
	(void) memset (&frame, 0, sizeof (QuicIdFrame));
	frame.sequence = sequence;
	frame.retire = retire;
	ids_id (&frame.id, value);
	(void) memset (frame.token, value, QUIC_RESET_TOKEN_SIZE);

	QuicConnectionId peer;
	ids_id (&peer, 0xee);

	return quic_ids_receive (ids, &peer, &frame);

}

static void test_ids_give (void) {

	QuicIds ids;
	IdsOwner owner;
	ids_create (&ids, &owner);

	// no more than the ones that the peer keeps
	quic_ids_give (&ids, 2, 1, IDS_TEST_TIME);
	test_check_unsigned_eq (owner.made, 1, NULL);
	quic_ids_give (&ids, 100, 1, IDS_TEST_TIME);
	test_check_unsigned_eq (owner.made, QUIC_IDS_MAX - 1, NULL);

	QuicSentPacket packet;
	test_check_true (quic_ids_wait (&ids));
	test_check_unsigned_eq (ids_write (&ids, &packet), 3, NULL);
	test_check_false (quic_ids_wait (&ids));

	// a lost one is said again, one that was acknowledged is not
	quic_ids_done (&ids, &packet.frames[0], true);
	quic_ids_done (&ids, &packet.frames[1], false);
	quic_ids_done (&ids, &packet.frames[1], true);
	QuicSentPacket again;
	test_check_unsigned_eq (ids_write (&ids, &again), 1, NULL);
	test_check_true (again.frames[0].offset == packet.frames[0].offset);

	QuicConnectionId id;
	u64 sequence = 77;
	ids_id (&id, 2);
	test_check_true (quic_ids_find (&ids, &id, &sequence));
	test_check_true (sequence == 2);
	ids_id (&id, 50);
	test_check_false (quic_ids_find (&ids, &id, &sequence));

	quic_ids_end (&ids);
	test_check_unsigned_eq (owner.retired, QUIC_IDS_MAX, NULL);

}

static void test_ids_retired (void) {

	QuicIds ids;
	IdsOwner owner;
	ids_create (&ids, &owner);
	quic_ids_give (&ids, 4, 1, IDS_TEST_TIME);

	test_check_int_eq (quic_ids_retired (&ids, 4, 0), QUIC_ERROR_PROTOCOL_VIOLATION, NULL);
	test_check_int_eq (quic_ids_retired (&ids, 0, 0), QUIC_ERROR_PROTOCOL_VIOLATION, NULL);
	test_check_int_eq (quic_ids_retired (&ids, 0, 1), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq (owner.retired, 1, NULL);

	// the same one again is nothing
	test_check_int_eq (quic_ids_retired (&ids, 0, 1), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq (owner.retired, 1, NULL);

	// a peer that takes them without end waits for the next period
	u64 sequence = 1;
	while (owner.made < QUIC_IDS_GIVEN_MAX) {
		quic_ids_give (&ids, 4, 2, IDS_TEST_TIME);
		if (owner.made < QUIC_IDS_GIVEN_MAX) {
			test_check_int_eq (quic_ids_retired (&ids, sequence, sequence + 1), QUIC_ERROR_NONE, NULL);
			sequence += 1;
		}
	}
	test_check_int_eq (quic_ids_retired (&ids, sequence, sequence + 1), QUIC_ERROR_NONE, NULL);
	quic_ids_give (&ids, 4, 3, IDS_TEST_TIME);
	test_check_unsigned_eq (owner.made, QUIC_IDS_GIVEN_MAX, NULL);
	test_check_true (ids.give_time == (1 + IDS_TEST_TIME));
	quic_ids_give (&ids, 4, ids.give_time, IDS_TEST_TIME);
	test_check_unsigned_eq (owner.made, QUIC_IDS_GIVEN_MAX + 1, NULL);
	test_check_true (ids.give_time == QUIC_TIME_NEVER);

	// without memory it is tried again later
	test_check_int_eq (quic_ids_retired (&ids, sequence + 1, sequence + 2), QUIC_ERROR_NONE, NULL);
	owner.fails = true;
	quic_ids_give (&ids, 4, 5000, IDS_TEST_TIME);
	test_check_true (ids.give_time == (5000 + IDS_TEST_TIME));

	QuicConnectionId empty;
	(void) memset (&empty, 0, sizeof (QuicConnectionId));
	quic_ids_init (&ids, &empty, NULL);
	test_check_int_eq (quic_ids_retired (&ids, 0, 1), QUIC_ERROR_PROTOCOL_VIOLATION, NULL);

}

// the place of the first id waits for another one: this side still has ids
static void test_ids_first_place (void) {

	QuicIds ids;
	IdsOwner owner;
	ids_create (&ids, &owner);
	quic_ids_give (&ids, 4, 1, IDS_TEST_TIME);

	const u64 sequences[] = { 0, 1, 2, 3, 5 };
	for (size_t i = 0; i < (sizeof (sequences) / sizeof (sequences[0])); i++) {
		test_check_int_eq (quic_ids_retired (&ids, sequences[i], 100), QUIC_ERROR_NONE, NULL);
		quic_ids_give (&ids, 4, 2, IDS_TEST_TIME);
	}
	test_check_unsigned_eq (owner.made, QUIC_IDS_GIVEN_MAX, NULL);
	test_check_true (ids.own[0].sequence == 4);

	test_check_int_eq (quic_ids_retired (&ids, 4, 100), QUIC_ERROR_NONE, NULL);
	quic_ids_give (&ids, 4, 3, IDS_TEST_TIME);
	test_check_unsigned_eq (owner.made, QUIC_IDS_GIVEN_MAX, NULL);
	test_check_int_eq (quic_ids_retired (&ids, 6, 100), QUIC_ERROR_NONE, NULL);

	quic_ids_give (&ids, 4, ids.give_time, IDS_TEST_TIME);
	test_check_unsigned_eq (owner.made, QUIC_IDS_GIVEN_MAX + 2, NULL);

}

static void test_ids_receive (void) {

	QuicIds ids;
	IdsOwner owner;
	ids_create (&ids, &owner);

	test_check_int_eq (ids_receive (&ids, 1, 0, 1), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (ids_receive (&ids, 1, 0, 1), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (ids_receive (&ids, 1, 0, 2), QUIC_ERROR_PROTOCOL_VIOLATION, NULL);
	test_check_int_eq (ids_receive (&ids, 2, 0, 1), QUIC_ERROR_PROTOCOL_VIOLATION, NULL);

	test_check_int_eq (ids_receive (&ids, 2, 0, 2), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (ids_receive (&ids, 3, 0, 3), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (ids_receive (&ids, 4, 0, 4), QUIC_ERROR_CONNECTION_ID_LIMIT, NULL);

	// the ones that the peer takes away leave before the new one enters
	ids_create (&ids, &owner);
	for (u8 i = 1; i < 4; i++) test_check_int_eq (ids_receive (&ids, i, 0, i), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (ids_receive (&ids, 4, 1, 4), QUIC_ERROR_NONE, NULL);
	test_check_false (quic_ids_has (&ids, 0));
	test_check_true (quic_ids_has (&ids, 4));

	QuicSentPacket packet;
	test_check_unsigned_eq (ids_write (&ids, &packet), 1, NULL);
	test_check_int_eq (packet.frames[0].type, QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID, NULL);
	test_check_true (packet.frames[0].offset == 0);

	// it is said again each time that it is lost
	for (unsigned int i = 0; i < 3; i++) {
		quic_ids_done (&ids, &packet.frames[0], true);
		test_check_unsigned_eq (ids_write (&ids, &packet), 1, NULL);
	}
	quic_ids_done (&ids, &packet.frames[0], false);
	test_check_unsigned_eq (ids_write (&ids, &packet), 0, NULL);

	// one that was already left does not come back, and an old one that comes late leaves at once
	test_check_unsigned_eq (quic_ids_leave (&ids, 4), 0, NULL);
	test_check_int_eq (ids_receive (&ids, 4, 1, 4), QUIC_ERROR_NONE, NULL);
	test_check_false (quic_ids_has (&ids, 4));
	test_check_int_eq (ids_receive (&ids, 9, 8, 9), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (ids_receive (&ids, 6, 0, 6), QUIC_ERROR_NONE, NULL);
	test_check_false (quic_ids_has (&ids, 6));

	// a peer that never acknowledges the ones that left
	ids_create (&ids, &owner);
	QuicError error = QUIC_ERROR_NONE;
	u8 sequence = 1;
	while ((error == QUIC_ERROR_NONE) && (sequence < 100)) {
		error = ids_receive (&ids, sequence, sequence, sequence);
		sequence += 1;
	}
	test_check_int_eq (error, QUIC_ERROR_CONNECTION_ID_LIMIT, NULL);
	test_check_unsigned_eq (sequence, QUIC_IDS_RETIRED_MAX + 2, NULL);

	// a peer with an empty id has no others
	QuicIdFrame frame;
	(void) memset (&frame, 0, sizeof (QuicIdFrame));
	frame.sequence = 1;
	ids_id (&frame.id, 1);
	QuicConnectionId empty;
	(void) memset (&empty, 0, sizeof (QuicConnectionId));
	test_check_int_eq (quic_ids_receive (&ids, &empty, &frame), QUIC_ERROR_PROTOCOL_VIOLATION, NULL);

}

static void test_ids_take (void) {

	QuicIds ids;
	IdsOwner owner;
	ids_create (&ids, &owner);

	QuicConnectionId id;
	u64 sequence = 0;
	test_check_false (quic_ids_take (&ids, &id, &sequence));

	for (u8 i = 1; i < 3; i++) test_check_int_eq (ids_receive (&ids, i, 0, i), QUIC_ERROR_NONE, NULL);

	// a token only counts once its id is used
	u8 tail[QUIC_RESET_TOKEN_SIZE];
	(void) memset (tail, 1, sizeof (tail));
	test_check_false (quic_ids_is_reset (&ids, tail, 40));

	test_check_true (quic_ids_take (&ids, &id, &sequence));
	test_check_true (sequence == 1);
	test_check_unsigned_eq (id.bytes[0], 1, NULL);
	test_check_true (quic_ids_is_reset (&ids, tail, 21));
	test_check_false (quic_ids_is_reset (&ids, tail, 20));

	test_check_true (quic_ids_take (&ids, &id, &sequence));
	test_check_true (sequence == 2);
	test_check_false (quic_ids_take (&ids, &id, &sequence));

	test_check_unsigned_eq (quic_ids_leave (&ids, 1), 0, NULL);
	test_check_false (quic_ids_is_reset (&ids, tail, 40));

}

void quic_tests_ids (void) {

	(void) printf ("Testing QUIC ids...\n");

	test_run (test_ids_give);
	test_run (test_ids_retired);
	test_run (test_ids_first_place);
	test_run (test_ids_receive);
	test_run (test_ids_take);

}
