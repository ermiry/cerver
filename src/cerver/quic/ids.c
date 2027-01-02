#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/crypto/memory.h"

#include "cerver/quic/internal.h"

// the smallest datagram that can be a stateless reset (RFC 9000 section 10.3)
#define QUIC_IDS_RESET_SIZE_MIN				21

#pragma region own

void quic_ids_init (QuicIds *ids, const QuicConnectionId *own, const QuicIdsOwner *owner) {

	(void) memset (ids, 0, sizeof (QuicIds));

	if (owner) ids->owner = *owner;

	ids->own[0].id = *own;
	ids->own[0].active = true;
	ids->own_next = 1;
	ids->give_time = QUIC_TIME_NEVER;

}

void quic_ids_end (QuicIds *ids) {

	for (size_t i = 0; i < QUIC_IDS_MAX; i++) {
		QuicOwnId *own = &ids->own[i];
		if (own->active && ids->owner.retired) ids->owner.retired (ids->owner.owner, &own->id);
		own->active = false;
	}

}

bool quic_ids_find (const QuicIds *ids, const QuicConnectionId *id, u64 *sequence) {

	bool found = false;
	for (size_t i = 0; (i < QUIC_IDS_MAX) && !found; i++) {
		found = ids->own[i].active && quic_connection_id_equal (&ids->own[i].id, id);
		if (found) *sequence = ids->own[i].sequence;
	}

	return found;

}

void quic_ids_give (QuicIds *ids, const u64 limit, const u64 now, const u64 time) {

	// an id that is empty can not have others (RFC 9000 section 5.1.1)
	const bool possible = ids->owner.make && ids->own[0].id.length;
	const size_t most = (limit < QUIC_IDS_MAX) ? (size_t) limit : QUIC_IDS_MAX;

	if (possible && (now >= ids->give_end)) {
		ids->give_end = now + time;
		ids->given = 0;
	}

	ids->give_time = QUIC_TIME_NEVER;

	size_t active = 0;
	for (size_t i = 0; i < QUIC_IDS_MAX; i++) active += ids->own[i].active ? 1 : 0;

	for (size_t i = 0; possible && (i < QUIC_IDS_MAX) && (active < most); i++) {
		QuicOwnId *own = &ids->own[i];
		if (!own->active) {
			QuicOwnId made;
			(void) memset (&made, 0, sizeof (QuicOwnId));

			// a peer that retires them without end waits, and also a side without memory: the place stays as it was,
			// the length of the first one says that this side has ids
			if ((ids->given >= QUIC_IDS_GIVEN_MAX) || ids->owner.make (ids->owner.owner, &made.id, made.token)) {
				ids->give_time = ids->give_end;
				break;
			}

			*own = made;
			own->sequence = ids->own_next;
			own->active = true;
			own->due = true;
			ids->own_next += 1;
			ids->given += 1;
			active += 1;
		}
	}

}

QuicError quic_ids_retired (QuicIds *ids, const u64 sequence, const u64 used) {

	QuicError error = QUIC_ERROR_NONE;

	// one that was never given, or the one of the packet that says it (RFC 9000 section 19.16)
	if (!ids->own[0].id.length || (sequence >= ids->own_next) || (sequence == used)) error = QUIC_ERROR_PROTOCOL_VIOLATION;

	else {
		for (size_t i = 0; i < QUIC_IDS_MAX; i++) {
			QuicOwnId *own = &ids->own[i];
			if (own->active && (own->sequence == sequence)) {
				if (ids->owner.retired) ids->owner.retired (ids->owner.owner, &own->id);
				own->active = false;
				own->due = false;
			}
		}
	}

	return error;

}

#pragma endregion

#pragma region peer

static QuicPeerId *quic_ids_peer (const QuicIds *ids, const u64 sequence) {

	QuicPeerId *peer = NULL;
	for (size_t i = 0; (i < QUIC_IDS_MAX) && !peer; i++) {
		if (ids->peer[i].active && (ids->peer[i].sequence == sequence)) peer = (QuicPeerId *) &ids->peer[i];
	}

	return peer;

}

static u8 quic_ids_add (QuicIds *ids, const u64 sequence, const QuicConnectionId *id, const u8 *token) {

	u8 retval = 1;
	for (size_t i = 0; (i < QUIC_IDS_MAX) && retval; i++) {
		QuicPeerId *peer = &ids->peer[i];
		if (!peer->active) {
			(void) memset (peer, 0, sizeof (QuicPeerId));
			peer->id = *id;
			peer->sequence = sequence;
			peer->active = true;
			if (token) {
				(void) memcpy (peer->token, token, QUIC_RESET_TOKEN_SIZE);
				peer->has_token = true;
			}

			quic_ranges_add (&ids->peer_seen, sequence);
			retval = 0;
		}
	}

	return retval;

}

void quic_ids_start (QuicIds *ids, const QuicConnectionId *id, const QuicParameters *parameters) {

	const bool token = quic_parameters_has (parameters, QUIC_PARAMETER_RESET_TOKEN);
	(void) quic_ids_add (ids, 0, id, token ? parameters->reset_token : NULL);
	ids->peer[0].used = true;

	// its address is not used, but its id is one more (RFC 9000 section 5.1.1)
	if (quic_parameters_has (parameters, QUIC_PARAMETER_PREFERRED_ADDRESS)) {
		(void) quic_ids_add (ids, 1, &parameters->preferred_id, parameters->preferred_token);
	}

}

// the peer is told that an id is not used anymore
static u8 quic_ids_retire (QuicIds *ids, const u64 sequence) {

	u8 retval = 1;
	for (size_t i = 0; (i < QUIC_IDS_RETIRED_MAX) && retval; i++) {
		QuicRetiredId *retired = &ids->retired[i];
		if (!retired->active) {
			retired->sequence = sequence;
			retired->active = true;
			retired->due = true;
			retval = 0;
		}
	}

	return retval;

}

u8 quic_ids_leave (QuicIds *ids, const u64 sequence) {

	u8 retval = 0;

	QuicPeerId *peer = quic_ids_peer (ids, sequence);
	if (peer) {
		peer->active = false;
		retval = quic_ids_retire (ids, sequence);
	}

	return retval;

}

bool quic_ids_has (const QuicIds *ids, const u64 sequence) {

	return quic_ids_peer (ids, sequence) != NULL;

}

bool quic_ids_take (QuicIds *ids, QuicConnectionId *id, u64 *sequence) {

	QuicPeerId *oldest = NULL;
	for (size_t i = 0; i < QUIC_IDS_MAX; i++) {
		QuicPeerId *peer = &ids->peer[i];
		if (peer->active && !peer->used && (!oldest || (peer->sequence < oldest->sequence))) oldest = peer;
	}

	if (oldest) {
		oldest->used = true;
		*id = oldest->id;
		*sequence = oldest->sequence;
	}

	return oldest != NULL;

}

// whether the id says the same as before, and is not another one with a different sequence
static bool quic_ids_match (const QuicIds *ids, const QuicIdFrame *frame) {

	bool match = true;
	for (size_t i = 0; i < QUIC_IDS_MAX; i++) {
		const QuicPeerId *peer = &ids->peer[i];
		if (peer->active) {
			const bool same = quic_connection_id_equal (&peer->id, &frame->id);
			const bool token = peer->has_token && cerver_crypto_equal (peer->token, frame->token, QUIC_RESET_TOKEN_SIZE);

			if (peer->sequence == frame->sequence) match = match && same && (token || !peer->has_token);
			else match = match && !same && !token;
		}
	}

	return match;

}

QuicError quic_ids_receive (QuicIds *ids, const QuicConnectionId *in_use, const QuicIdFrame *frame) {

	QuicError error = QUIC_ERROR_NONE;

	if (!in_use->length || !quic_ids_match (ids, frame)) error = QUIC_ERROR_PROTOCOL_VIOLATION;

	else {
		bool full = false;

		// the old ones leave before the new one enters (RFC 9000 section 5.1.2)
		if (frame->retire > ids->peer_retire) {
			ids->peer_retire = frame->retire;

			for (size_t i = 0; i < QUIC_IDS_MAX; i++) {
				const QuicPeerId *peer = &ids->peer[i];
				if (peer->active && (peer->sequence < ids->peer_retire)) full = quic_ids_leave (ids, peer->sequence) || full;
			}
		}

		// one that was already seen came again, or was already retired
		if (!quic_ranges_has (&ids->peer_seen, frame->sequence)) {
			if (frame->sequence < ids->peer_retire) {
				quic_ranges_add (&ids->peer_seen, frame->sequence);
				full = quic_ids_retire (ids, frame->sequence) || full;
			}

			else full = quic_ids_add (ids, frame->sequence, &frame->id, frame->token) || full;
		}

		if (full) error = QUIC_ERROR_CONNECTION_ID_LIMIT;
	}

	return error;

}

bool quic_ids_is_reset (const QuicIds *ids, const u8 *tail, const size_t length) {

	bool reset = false;

	if (length >= QUIC_IDS_RESET_SIZE_MIN) {
		for (size_t i = 0; i < QUIC_IDS_MAX; i++) {
			const QuicPeerId *peer = &ids->peer[i];

			// all of them are compared, so the time does not say which one it was
			if (peer->active && peer->used && peer->has_token) {
				reset = cerver_crypto_equal (peer->token, tail, QUIC_RESET_TOKEN_SIZE) || reset;
			}
		}
	}

	return reset;

}

#pragma endregion

#pragma region send

bool quic_ids_wait (const QuicIds *ids) {

	bool waits = false;
	for (size_t i = 0; i < QUIC_IDS_MAX; i++) waits = waits || ids->own[i].due;
	for (size_t i = 0; i < QUIC_IDS_RETIRED_MAX; i++) waits = waits || ids->retired[i].due;

	return waits;

}

static u8 quic_ids_write_frame (QuicWriter *writer, QuicSentPacket *packet, const QuicFrame *frame, const u64 sequence) {

	const u8 retval = (packet->n_frames >= QUIC_SENT_FRAMES_MAX) || quic_frame_write (writer, frame);

	if (!retval) {
		QuicSentFrame *sent = &packet->frames[packet->n_frames];
		(void) memset (sent, 0, sizeof (QuicSentFrame));
		sent->type = frame->type;
		sent->offset = sequence;
		packet->n_frames += 1;
	}

	return retval;

}

void quic_ids_write (QuicIds *ids, QuicWriter *writer, QuicSentPacket *packet) {

	QuicFrame frame;

	for (size_t i = 0; i < QUIC_IDS_RETIRED_MAX; i++) {
		QuicRetiredId *retired = &ids->retired[i];
		if (retired->due) {
			(void) memset (&frame, 0, sizeof (QuicFrame));
			frame.type = QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID;
			frame.as.value.value = retired->sequence;
			if (!quic_ids_write_frame (writer, packet, &frame, retired->sequence)) retired->due = false;
		}
	}

	for (size_t i = 0; i < QUIC_IDS_MAX; i++) {
		QuicOwnId *own = &ids->own[i];
		if (own->due) {
			(void) memset (&frame, 0, sizeof (QuicFrame));
			frame.type = QUIC_FRAME_TYPE_NEW_CONNECTION_ID;
			frame.as.id.sequence = own->sequence;
			frame.as.id.id = own->id;
			(void) memcpy (frame.as.id.token, own->token, QUIC_RESET_TOKEN_SIZE);
			if (!quic_ids_write_frame (writer, packet, &frame, own->sequence)) own->due = false;
		}
	}

}

void quic_ids_done (QuicIds *ids, const QuicSentFrame *frame, const bool lost) {

	if (frame->type == QUIC_FRAME_TYPE_NEW_CONNECTION_ID) {
		for (size_t i = 0; i < QUIC_IDS_MAX; i++) {
			QuicOwnId *own = &ids->own[i];
			if (own->active && (own->sequence == frame->offset)) {
				own->acknowledged = own->acknowledged || !lost;
				own->due = !own->acknowledged;
			}
		}
	}

	else {
		for (size_t i = 0; i < QUIC_IDS_RETIRED_MAX; i++) {
			QuicRetiredId *retired = &ids->retired[i];
			if (retired->active && (retired->sequence == frame->offset)) {
				retired->active = lost;
				retired->due = lost;
			}
		}
	}

}

#pragma endregion
