#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/crypto/random.h"

#include "cerver/network/datagram.h"

#include "cerver/quic/internal.h"

// the fewest bytes of a datagram that another packet can use: its header, an ACK of one range and its tag
#define QUIC_CONNECTION_ROOM_MIN			128

// the largest token of a Retry: with a larger one its Initial packets have little room for the handshake
#define QUIC_CONNECTION_TOKEN_MAX			768

// a side that only acknowledges can not change its keys: it asks for an ACK every these packets, and ends the connection
// while it can still say it
#define QUIC_CONNECTION_PING_PACKETS		65536
#define QUIC_CONNECTION_LAST_PACKETS		8

// the packets that a datagram adds to the ones that were sent: one, and a number that is skipped
#define QUIC_CONNECTION_SENT_ROOM			2

// the room that only the probes use: a peer that takes it all acknowledges nothing, and the connection ends
#define QUIC_CONNECTION_PROBES_ROOM			512

// the ACK frames of a packet that are read: one is enough for all the numbers, and each one is work
#define QUIC_CONNECTION_ACKS_MAX			4

// the numbers of 1-RTT from one that is skipped to the next one
#define QUIC_CONNECTION_SKIP_MIN			64
#define QUIC_CONNECTION_SKIP_RANGE			1024

#pragma region levels

static bool quic_level_of_packet (const QuicPacketType type, QuicLevel *level) {

	bool found = true;

	switch (type) {
		case QUIC_PACKET_TYPE_INITIAL: *level = QUIC_LEVEL_INITIAL; break;
		case QUIC_PACKET_TYPE_HANDSHAKE: *level = QUIC_LEVEL_HANDSHAKE; break;
		case QUIC_PACKET_TYPE_SHORT: *level = QUIC_LEVEL_APPLICATION; break;

		default: found = false; break;
	}

	return found;

}

static QuicPacketType quic_level_packet (const QuicLevel level) {

	QuicPacketType type = QUIC_PACKET_TYPE_SHORT;

	if (level == QUIC_LEVEL_INITIAL) type = QUIC_PACKET_TYPE_INITIAL;
	else if (level == QUIC_LEVEL_HANDSHAKE) type = QUIC_PACKET_TYPE_HANDSHAKE;

	return type;

}

void quic_connection_discard (QuicConnection *connection, const QuicLevel level) {

	QuicSpace *space = &connection->spaces[level];
	if (!space->discarded) {
		quic_keys_end (&space->read);
		quic_keys_end (&space->write);
		quic_crypto_end (&space->crypto);

		quic_sent_end (&space->sent, &connection->recovery);

		space->ack_due = false;
		space->ack_time = QUIC_TIME_NEVER;
		space->probes_due = 0;
		space->discarded = true;

		connection->recovery.probes = 0;
	}

}

bool quic_connection_is_open (const QuicConnection *connection) {

	return connection->state < QUIC_CONNECTION_STATE_CLOSING;

}

// three probe timeouts: what was sent before them does not come anymore
static u64 quic_connection_long_time (const QuicConnection *connection) {

	return QUIC_TIMEOUTS_LONG * quic_rtt_timeout (&connection->recovery.rtt, connection->recovery.max_delay);

}

// how long what is old stays: the peer has a part in the round trip, so it has a limit
static u64 quic_connection_end_time (const QuicConnection *connection) {

	const u64 time = quic_connection_long_time (connection);

	return connection->now + ((time < QUIC_END_TIME_MAX) ? time : QUIC_END_TIME_MAX);

}

void quic_connection_fail (QuicConnection *connection, const u64 error, const u64 frame) {

	if (quic_connection_is_open (connection)) {
		connection->error = error;
		connection->error_frame = frame;

		connection->state = QUIC_CONNECTION_STATE_CLOSING;
		connection->close_due = true;

		// it counts since the next time that the caller gives: this one can be of long ago
		connection->close_time = 0;
	}

}

void quic_connection_close (QuicConnection *connection, const u64 error) {

	if (quic_connection_is_open (connection)) {
		quic_connection_fail (connection, error, 0);
		connection->error_application = true;
	}

}

#pragma endregion

#pragma region start

// a frame was acknowledged, or must be sent again
static void quic_connection_done (void *owner, const QuicLevel level, const QuicSentFrame *frame, const bool lost) {

	QuicConnection *connection = (QuicConnection *) owner;

	u8 failed = 0;

	switch (frame->type) {
		case QUIC_FRAME_TYPE_CRYPTO: {
			QuicOutput *output = &connection->spaces[level].crypto.output;

			if (lost) failed = quic_output_lost (output, frame->offset, frame->length);
			else failed = quic_output_acknowledged (output, frame->offset, frame->length);
		} break;

		case QUIC_FRAME_TYPE_HANDSHAKE_DONE:
			connection->done_acknowledged = connection->done_acknowledged || !lost;
			connection->done_due = !connection->done_acknowledged;
			break;

		case QUIC_FRAME_TYPE_NEW_CONNECTION_ID:
		case QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID:
			quic_ids_done (&connection->ids, frame, lost);
			break;

		default:
			failed = quic_streams_done (&connection->streams, frame, lost);
			connection->streams_room = connection->streams_room || !lost;
			break;
	}

	if (failed) quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);

}

static u32 quic_connection_random (QuicConnection *connection) {

	u32 value = 0;

	if (connection->skip_seed) {
		connection->skip_seed = (connection->skip_seed * 1664525) + 1013904223;
		value = connection->skip_seed >> 8;
	}

	else (void) cerver_crypto_random_bytes (&value, sizeof (value));

	return value;

}

static void quic_connection_choose_skip (QuicConnection *connection) {

	connection->skip_number = connection->spaces[QUIC_LEVEL_APPLICATION].next_number + QUIC_CONNECTION_SKIP_MIN
		+ (quic_connection_random (connection) % QUIC_CONNECTION_SKIP_RANGE);

}

void quic_connection_prepare (QuicConnection *connection, const QuicConnectionOptions *options) {

	const QuicParameters *parameters = options->parameters;

	quic_recovery_init (&connection->recovery, quic_connection_done, connection);
	quic_streams_init (&connection->streams, options->server, parameters);

	for (int level = 0; level < QUIC_LEVEL_COUNT; level++) {
		quic_sent_init (&connection->spaces[level].sent, (QuicLevel) level);
		connection->spaces[level].ack_time = QUIC_TIME_NEVER;
	}

	connection->idle_time = parameters->idle_timeout * QUIC_TIME_GRANULARITY;
	connection->ack_exponent = parameters->ack_delay_exponent;

	// the clock of the caller can be late
	connection->ack_delay = parameters->ack_delay * QUIC_TIME_GRANULARITY;
	if (connection->ack_delay > QUIC_TIME_GRANULARITY) connection->ack_delay -= QUIC_TIME_GRANULARITY;

	connection->forget_time = QUIC_TIME_NEVER;
	connection->pace_time = QUIC_TIME_NEVER;

	connection->skip_seed = options->skip_seed;
	quic_connection_choose_skip (connection);

}

#pragma endregion

#pragma region paths

// the time of a path that nobody measured: the longest one of the two (RFC 9000 section 8.2.4)
static u64 quic_connection_path_timeout (const QuicConnection *connection) {

	QuicRtt rtt;
	quic_rtt_init (&rtt);

	const u64 first = quic_rtt_timeout (&rtt, connection->recovery.max_delay);
	const u64 current = quic_rtt_timeout (&connection->recovery.rtt, connection->recovery.max_delay);

	return (first > current) ? first : current;

}

// the id of the peer is not used anymore, unless another path has it
static void quic_connection_leave_id (QuicConnection *connection, QuicPath *path) {

	bool shared = false;
	for (size_t i = 0; i < QUIC_PATHS_MAX; i++) {
		const QuicPath *other = &connection->paths[i];
		shared = shared || ((other != path) && other->used && other->has_id && (other->id_sequence == path->id_sequence));
	}

	if (path->has_id && path->id.length && !shared && quic_ids_leave (&connection->ids, path->id_sequence)) {
		quic_connection_fail (connection, QUIC_ERROR_CONNECTION_ID_LIMIT, 0);
	}

	path->has_id = false;

}

static void quic_connection_set_id (QuicConnection *connection, QuicPath *path) {

	// without one the last one stays, only to know that the peer has ids
	if ((path == connection->path) && path->has_id) {
		connection->peer_id = path->id;
		connection->peer_sequence = path->id_sequence;
	}

}

// a peer that also changed the id that it uses does not want to be followed from one address to the other one
// (RFC 9000 section 9.5)
static void quic_connection_choose_id (QuicConnection *connection, QuicPath *path) {

	const QuicPath *current = connection->path;

	if (!connection->peer_id.length || (current->has_id && (current->own_sequence == path->own_sequence))) {
		path->id = current->id;
		path->id_sequence = current->id_sequence;
		path->has_id = current->has_id;
	}

	else path->has_id = quic_ids_take (&connection->ids, &path->id, &path->id_sequence);

}

// the ids that the peer took away, or that it did not have for a path
static void quic_connection_check_ids (QuicConnection *connection) {

	for (size_t i = 0; i <= QUIC_PATHS_MAX; i++) {
		// the one in use is the first one
		QuicPath *path = i ? &connection->paths[i - 1] : connection->path;

		if (path->used && connection->peer_id.length && (!path->has_id || !quic_ids_has (&connection->ids, path->id_sequence))) {
			path->has_id = quic_ids_take (&connection->ids, &path->id, &path->id_sequence);
			if (path->has_id) quic_connection_set_id (connection, path);
		}
	}

}

static QuicPath *quic_connection_find_path (QuicConnection *connection, const Datagram *datagram) {

	QuicPath *found = NULL;
	for (size_t i = 0; (i < QUIC_PATHS_MAX) && !found; i++) {
		QuicPath *path = &connection->paths[i];

		// a client only has the address of its server
		const bool same = path->used && quic_address_equal (&path->peer, &datagram->peer)
			&& (!connection->server || quic_address_equal (&path->local, &datagram->local));

		if (same) found = path;
	}

	return found;

}

// a path that was not known gets a place, only once one of its packets was opened
static u8 quic_connection_adopt_path (QuicConnection *connection) {

	u8 retval = 1;

	QuicPath *place = NULL;
	for (size_t i = 0; i < QUIC_PATHS_MAX; i++) {
		QuicPath *path = &connection->paths[i];
		const bool needed = path->used && ((path == connection->path) || (path == connection->proved));

		if (!needed && (!place || (place->used && !path->used) || (place->used && place->validating && !path->validating))) place = path;
	}

	// a peer that changes without end waits
	if (place && (!place->used || (connection->now >= connection->path_time))) {
		if (place->used) quic_connection_leave_id (connection, place);

		*place = *connection->from;
		place->used = true;
		place->own_sequence = connection->own_sequence;
		connection->from = place;
		connection->path_time = connection->now
			+ quic_rtt_timeout (&connection->recovery.rtt, connection->recovery.max_delay);

		quic_connection_choose_id (connection, place);
		quic_path_challenge (place, connection->now, quic_connection_path_timeout (connection));

		retval = 0;
	}

	return retval;

}

// what was measured is of another network (RFC 9000 section 9.4)
static void quic_connection_check_measured (QuicConnection *connection) {

	if ((connection->path->state == QUIC_PATH_STATE_VALID) && !quic_path_same_network (connection->path, &connection->measured)) {
		quic_recovery_restart (&connection->recovery);
		connection->measured = connection->path->peer;
	}

}

// the ones that the peer left are not needed once the one in use is proved; the one of the datagram that is read stays
// one that did not answer also stays, unless another one did: its challenges could be lost, and with its id the peer
// would not have others to give (it only knows that they are needed by what this side can not send)
static void quic_connection_clean_paths (QuicConnection *connection, const bool answered) {

	for (size_t i = 0; i < QUIC_PATHS_MAX; i++) {
		QuicPath *path = &connection->paths[i];

		if (
			path->used && path->left && !path->validating && (answered || (path->state == QUIC_PATH_STATE_VALID))
			&& (path != connection->from)
			&& (path != connection->path) && (path != connection->proved)
		) {
			quic_connection_leave_id (connection, path);
			path->used = false;
		}
	}

}

static void quic_connection_use_path (QuicConnection *connection, QuicPath *path) {

	connection->path->left = true;
	connection->path = path;
	connection->recovery.moves += 1;
	path->left = false;

	quic_connection_set_id (connection, path);
	if (path->state == QUIC_PATH_STATE_VALID) connection->proved = path;

	quic_connection_check_measured (connection);

}

// the peer is in another address (RFC 9000 section 9.3)
static void quic_connection_move (QuicConnection *connection, QuicPath *path) {

	QuicPath *last = connection->path;

	quic_connection_use_path (connection, path);
	path->use = connection->recovery.moves;

	const u64 timeout = quic_connection_path_timeout (connection);
	if ((path->state != QUIC_PATH_STATE_VALID) && !path->validating) quic_path_challenge (path, connection->now, timeout);

	// who copied the packets of the peer from another place loses against the true path (RFC 9000 section 9.3.3)
	if ((last->state == QUIC_PATH_STATE_VALID) && !last->validating) quic_path_challenge (last, connection->now, timeout);

	quic_connection_clean_paths (connection, false);

}

static void quic_connection_path_response (QuicConnection *connection, const u8 *data) {

	bool found = false;
	for (size_t i = 0; (i < QUIC_PATHS_MAX) && !found; i++) {
		QuicPath *path = &connection->paths[i];
		found = path->used && quic_path_answered (path, data);

		if (found) {
			if (path->small) quic_path_challenge (path, connection->now, quic_connection_path_timeout (connection));

			// the peer can already be in another one, that maybe is false: this one is newer than the last one that was proved.
			// one that the peer only asks about was never used
			if ((path == connection->path) || (connection->proved && (path->use > connection->proved->use))) connection->proved = path;
			if (path == connection->path) quic_connection_check_measured (connection);
		}
	}

	if (found) quic_connection_clean_paths (connection, true);

}

// the peer did not answer in a path
static void quic_connection_lost_path (QuicConnection *connection, QuicPath *path) {

	path->validating = false;
	path->challenge_due = false;

	if ((path == connection->path) && (path->state != QUIC_PATH_STATE_VALID)) {
		// back to the last address that was proved, or nobody is told (RFC 9000 section 9.3.2)
		if (connection->proved) {
			quic_connection_use_path (connection, connection->proved);

			// the last ACK went to who did not answer, and the peer can be waiting for it more each time
			QuicSpace *space = &connection->spaces[QUIC_LEVEL_APPLICATION];
			if (!space->ack_packets) space->ack_packets = 1;
			space->ack_due = true;
		}

		else connection->state = QUIC_CONNECTION_STATE_CLOSED;
	}

	quic_connection_clean_paths (connection, false);

}

static void quic_connection_check_paths (QuicConnection *connection) {

	for (size_t i = 0; (i < QUIC_PATHS_MAX) && quic_connection_is_open (connection); i++) {
		QuicPath *path = &connection->paths[i];

		if (path->used && path->validating) {
			if (connection->now >= path->challenge_end) quic_connection_lost_path (connection, path);
			else if (connection->now >= path->challenge_time) path->challenge_due = true;
		}
	}

}

#pragma endregion

#pragma region frames

// what a level can hold: the connection has one limit for all of them
static size_t quic_connection_crypto_limit (const QuicConnection *connection, const QuicLevel level) {

	size_t others = 0;
	for (int i = 0; i < QUIC_LEVEL_COUNT; i++) {
		if (i != (int) level) others += quic_crypto_held (&connection->spaces[i].crypto);
	}

	const size_t left = (others < QUIC_CRYPTO_MAX_SIZE) ? (QUIC_CRYPTO_MAX_SIZE - others) : 0;
	const size_t most = (level == QUIC_LEVEL_INITIAL) ? QUIC_CRYPTO_INITIAL_MAX_SIZE : QUIC_CRYPTO_MAX_SIZE;

	return (left < most) ? left : most;

}

static bool quic_ack_has (const QuicAckFrame *ack, const u64 number) {

	QuicReader reader;
	QuicRange range;
	quic_ack_first (ack, &reader, &range);

	bool more = true;
	while (more && (number < range.first)) more = !quic_ack_next (&reader, &range);

	return more && (number >= range.first) && (number <= range.last);

}

// how long the peer waited to acknowledge, in microseconds and with its limits (RFC 9002 section 5.3)
static u64 quic_connection_ack_delay (const QuicConnection *connection, const QuicLevel level, const QuicAckFrame *ack) {

	u64 delay = 0;

	if ((level == QUIC_LEVEL_APPLICATION) && (connection->state != QUIC_CONNECTION_STATE_HANDSHAKE)) {
		const u64 exponent = connection->peer_parameters.ack_delay_exponent;

		delay = (ack->delay < (connection->recovery.max_delay >> exponent))
			? (ack->delay << exponent) : connection->recovery.max_delay;
	}

	return delay;

}

// the marks of ECN that arrived, or did not (RFC 9000 section 13.4.2.1)
static void quic_connection_ack_ecn (
	QuicConnection *connection, QuicSpace *space, const QuicAckFrame *ack, const bool counts
) {

	const u64 marked = space->sent.ack_marked;

	bool valid = counts || !marked;
	u64 congested = 0;

	if (valid && counts) {
		for (size_t i = 0; i < QUIC_ECN_COUNTS; i++) valid = valid && (ack->ecn[i] >= space->ecn_acknowledged[i]);

		if (valid) {
			congested = ack->ecn[2] - space->ecn_acknowledged[2];
			const u64 arrived = (ack->ecn[0] - space->ecn_acknowledged[0]) + congested;

			// ECT(1) is never sent
			valid = (arrived >= marked) && (ack->ecn[0] <= space->ecn_sent) && (ack->ecn[2] <= space->ecn_sent) && !ack->ecn[1];
		}
	}

	if (valid) {
		if (counts) (void) memcpy (space->ecn_acknowledged, ack->ecn, sizeof (space->ecn_acknowledged));
		if (marked && (connection->path->ecn == QUIC_PATH_ECN_TESTING)) connection->path->ecn = QUIC_PATH_ECN_CAPABLE;

		if (congested && space->sent.ack_time && (connection->path->ecn == QUIC_PATH_ECN_CAPABLE)) {
			quic_congestion_event (&connection->recovery.congestion, space->sent.ack_time, connection->now);
		}
	}

	else connection->path->ecn = QUIC_PATH_ECN_FAILED;

}

static void quic_connection_ack (
	QuicConnection *connection, const QuicLevel level, const QuicAckFrame *ack, const bool ecn
) {

	QuicSpace *space = &connection->spaces[level];

	// a number that was never sent (RFC 9000 section 13.1)
	bool valid = (ack->largest < space->next_number);

	if (valid) {
		const u64 before = space->sent.acknowledged;
		const size_t waiting = space->sent.waiting;

		u64 heard = 0;
		valid = !quic_recovery_ack (
			&connection->recovery, &space->sent, ack, quic_connection_ack_delay (connection, level, ack), connection->now, &heard
		);

		for (size_t i = 0; i < QUIC_ACKS_MAX; i++) {
			QuicAckSent *sent = &space->acks[i];
			if (sent->acknowledged && quic_ack_has (ack, sent->number)) {
				if (sent->acknowledged > heard) heard = sent->acknowledged;
				sent->acknowledged = 0;
			}
		}

		quic_streams_set_window (&connection->streams, connection->recovery.congestion.window);

		// an old ACK that comes late has old counts
		if (space->sent.acknowledged > before) quic_connection_ack_ecn (connection, space, ack, ecn);

		if (heard) quic_ranges_forget (&space->received, heard);

		if (level == QUIC_LEVEL_HANDSHAKE) connection->validated = true;

		// a client waits less only once its server can send (RFC 9002 section 6.2.1)
		const bool news = (space->sent.acknowledged > before) || (space->sent.waiting < waiting);
		if (news && (connection->server || connection->validated || (connection->state == QUIC_CONNECTION_STATE_CONFIRMED))) {
			connection->recovery.probes = 0;
		}
	}

	if (!valid) quic_connection_fail (connection, QUIC_ERROR_PROTOCOL_VIOLATION, QUIC_FRAME_TYPE_ACK);

}

static void quic_connection_closed (QuicConnection *connection, const QuicFrame *frame) {

	connection->error = frame->as.close.error;
	connection->error_frame = frame->as.close.frame;
	connection->error_application = (frame->type == QUIC_FRAME_TYPE_APPLICATION_CLOSE);
	connection->closed_by_peer = true;
	connection->state = QUIC_CONNECTION_STATE_DRAINING;
	connection->close_time = quic_connection_end_time (connection);

}

// the ids that the peer lacks; before the handshake is confirmed it can not use them
void quic_connection_give_ids (QuicConnection *connection) {

	if (connection->state == QUIC_CONNECTION_STATE_CONFIRMED) quic_ids_give (
		&connection->ids, connection->peer_parameters.active_ids, connection->now,
		quic_rtt_timeout (&connection->recovery.rtt, connection->recovery.max_delay)
	);

}

// the peer gave an id, and can ask to stop to use the one in use
static void quic_connection_new_id (QuicConnection *connection, const QuicIdFrame *frame) {

	const QuicError error = quic_ids_receive (&connection->ids, &connection->peer_id, frame);

	if (error != QUIC_ERROR_NONE) quic_connection_fail (connection, error, QUIC_FRAME_TYPE_NEW_CONNECTION_ID);
	else quic_connection_check_ids (connection);

}

static void quic_connection_retired_id (QuicConnection *connection, const u64 sequence) {

	const QuicError error = quic_ids_retired (&connection->ids, sequence, connection->own_sequence);

	if (error != QUIC_ERROR_NONE) quic_connection_fail (connection, error, QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID);
	else quic_connection_give_ids (connection);

}

static void quic_connection_frame (
	QuicConnection *connection, const QuicLevel level, const QuicFrame *frame, bool *refused
) {

	switch (frame->type) {
		case QUIC_FRAME_TYPE_ACK:
		case QUIC_FRAME_TYPE_ACK_ECN:
			quic_connection_ack (connection, level, &frame->as.ack, frame->type == QUIC_FRAME_TYPE_ACK_ECN);
			break;

		case QUIC_FRAME_TYPE_CRYPTO: {
			const QuicError error = quic_crypto_receive (
				&connection->spaces[level].crypto,
				frame->as.data.offset, frame->as.data.data, frame->as.data.length,
				quic_connection_crypto_limit (connection, level)
			);

			if (error != QUIC_ERROR_NONE) quic_connection_fail (connection, error, frame->type);
		} break;

		// only a server sends these two (RFC 9000 sections 19.7 and 19.20)
		case QUIC_FRAME_TYPE_NEW_TOKEN:
			if (connection->server) quic_connection_fail (connection, QUIC_ERROR_PROTOCOL_VIOLATION, frame->type);
			break;

		case QUIC_FRAME_TYPE_HANDSHAKE_DONE:
			if (connection->server) quic_connection_fail (connection, QUIC_ERROR_PROTOCOL_VIOLATION, frame->type);
			else quic_connection_confirm (connection);
			break;

		case QUIC_FRAME_TYPE_CONNECTION_CLOSE:
		case QUIC_FRAME_TYPE_APPLICATION_CLOSE:
			quic_connection_closed (connection, frame);
			break;

		case QUIC_FRAME_TYPE_NEW_CONNECTION_ID:
			quic_connection_new_id (connection, &frame->as.id);
			break;

		case QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID:
			quic_connection_retired_id (connection, frame->as.value.value);
			break;

		// the answers leave by the path of the challenges, together: one datagram for each one that asked
		case QUIC_FRAME_TYPE_PATH_CHALLENGE:
			quic_path_asked (connection->from, frame->as.path);
			break;

		case QUIC_FRAME_TYPE_PATH_RESPONSE:
			quic_connection_path_response (connection, frame->as.path);
			break;

		// nothing to do
		case QUIC_FRAME_TYPE_PADDING:
		case QUIC_FRAME_TYPE_PING:
			break;

		default: {
			const QuicError error = quic_streams_receive (&connection->streams, frame, refused);
			connection->streams_news = true;
			if (error != QUIC_ERROR_NONE) quic_connection_fail (connection, error, frame->type);
		} break;
	}

}

// a packet was taken: when its acknowledgement leaves (RFC 9000 section 13.2.1)
static void quic_connection_taken (QuicConnection *connection, const QuicLevel level, const u64 number, const bool eliciting) {

	QuicSpace *space = &connection->spaces[level];

	const bool ordered = (number == space->expected);

	// ECT(1) is 1, ECT(0) is 2 and CE is 3
	if (connection->from_ecn == QUIC_ECN_MARK) space->ecn_received[0] += 1;
	else if (connection->from_ecn) space->ecn_received[(connection->from_ecn < QUIC_ECN_MARK) ? 1 : 2] += 1;

	quic_ranges_add (&space->received, number);
	if (number >= space->expected) {
		space->expected = number + 1;
		space->largest_time = connection->now;
	}

	if (eliciting) {
		space->ack_packets += 1;

		if ((level != QUIC_LEVEL_APPLICATION) || !ordered || (space->ack_packets >= QUIC_ACK_PACKETS)) space->ack_due = true;
		else if (space->ack_time == QUIC_TIME_NEVER) space->ack_time = connection->now + connection->ack_delay;
	}

}

// a packet always has a frame (RFC 9000 section 12.4)
static void quic_connection_frames (
	QuicConnection *connection, const QuicLevel level, const QuicPacketType type, const QuicPayload *payload
) {

	QuicReader reader;
	quic_reader_init (&reader, payload->data, payload->length);

	if (!payload->length) quic_connection_fail (connection, QUIC_ERROR_PROTOCOL_VIOLATION, 0);

	const bool newest = (payload->number >= connection->spaces[level].expected);

	bool eliciting = false;
	bool crypto = false;
	bool refused = false;
	bool probing = true;
	unsigned int acks = 0;

	while (quic_connection_is_open (connection) && !refused && quic_reader_left (&reader)) {
		QuicFrame frame;
		const QuicError error = quic_frame_read (&reader, type, &frame);

		if (error != QUIC_ERROR_NONE) quic_connection_fail (connection, error, frame.type);
		else {
			const bool ack = (frame.type == QUIC_FRAME_TYPE_ACK) || (frame.type == QUIC_FRAME_TYPE_ACK_ECN);
			if (ack) acks += 1;

			if (!ack || (acks <= QUIC_CONNECTION_ACKS_MAX)) quic_connection_frame (connection, level, &frame, &refused);

			eliciting = eliciting || quic_frame_is_eliciting (frame.type);
			crypto = crypto || (frame.type == QUIC_FRAME_TYPE_CRYPTO);

			// the other ones say that the peer moved (RFC 9000 section 9.1)
			probing = probing && (
				(frame.type == QUIC_FRAME_TYPE_PADDING) || (frame.type == QUIC_FRAME_TYPE_NEW_CONNECTION_ID)
				|| (frame.type == QUIC_FRAME_TYPE_PATH_CHALLENGE) || (frame.type == QUIC_FRAME_TYPE_PATH_RESPONSE)
			);
		}
	}

	// a packet that was refused comes again: what was already taken from it can be taken twice
	if (quic_connection_is_open (connection) && !connection->spaces[level].discarded && !refused) {
		quic_connection_taken (connection, level, payload->number, eliciting);

		// one that comes late can have an id of before
		if (newest) connection->from->own_sequence = connection->own_sequence;
		if (newest && !probing && (connection->from != connection->path)) quic_connection_move (connection, connection->from);

		if (crypto) quic_connection_advance (connection);
	}

}

#pragma endregion

#pragma region receive

static void quic_connection_set_time (QuicConnection *connection, const u64 now) {

	if (!connection->started) {
		connection->started = true;
		connection->idle_start = now;
		connection->probe_start = now;
	}

	if (now > connection->now) connection->now = now;

}

// a server that only has other versions; a client that already heard from it, or that was given its own, ignores it
// (RFC 9000 section 6.2)
static void quic_connection_negotiation (QuicConnection *connection, const QuicPacket *packet) {

	const bool ours = !connection->server && !connection->heard && !connection->retried
		&& quic_connection_id_equal (&packet->destination, &connection->own_id)
		&& quic_connection_id_equal (&packet->source, &connection->peer_id);

	if (ours) {
		bool known = false;
		for (size_t i = 0; i < packet->token_length; i += sizeof (u32)) {
			const u8 *bytes = packet->token + i;
			known = known || (!bytes[0] && !bytes[1] && !bytes[2] && (bytes[3] == QUIC_VERSION_1));
		}

		if (!known) {
			// nothing that is sent would be read
			quic_connection_fail (connection, QUIC_ERROR_VERSION_NEGOTIATION, 0);
			connection->state = QUIC_CONNECTION_STATE_CLOSED;
		}
	}

}

// a Retry is taken once, and only before any other packet (RFC 9000 section 17.2.5.2)
static void quic_connection_retry (QuicConnection *connection, const QuicPacket *packet, const u8 *datagram) {

	const bool ours = !connection->server && !connection->heard && !connection->retried
		&& quic_connection_id_equal (&packet->destination, &connection->own_id)
		&& !quic_connection_id_equal (&packet->source, &connection->original_id)
		&& (packet->token_length <= QUIC_CONNECTION_TOKEN_MAX)
		&& quic_retry_is_valid (&connection->original_id, datagram + packet->offset, packet->length);

	if (ours) {
		connection->token = (u8 *) malloc (packet->token_length);
		if (connection->token && !quic_connection_initial_keys (connection, &packet->source)) {
			(void) memcpy (connection->token, packet->token, packet->token_length);
			connection->token_length = packet->token_length;

			connection->peer_id = packet->source;
			connection->retry_id = packet->source;
			connection->retried = true;

			// the same ClientHello is sent again, and what was sent before does not count (RFC 9002 section 6.3)
			QuicSpace *space = &connection->spaces[QUIC_LEVEL_INITIAL];
			quic_sent_end (&space->sent, &connection->recovery);
			space->crypto.output.sent = 0;
			quic_spans_end (&space->crypto.output.lost);
			connection->recovery.probes = 0;
		}

		else quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
	}

}

// the packets of a connection come from the ids that it knows; the first one of a server says its own
static bool quic_connection_is_from_peer (const QuicConnection *connection, const QuicPacket *packet) {

	const bool first = !connection->server && !connection->heard;

	return (packet->type == QUIC_PACKET_TYPE_SHORT) || first
		|| quic_connection_id_equal (&packet->source, &connection->peer_id);

}

// the first Initial packets of a client go to the id that it chose
static bool quic_connection_is_for_us (QuicConnection *connection, const QuicPacket *packet) {

	return quic_ids_find (&connection->ids, &packet->destination, &connection->own_sequence)
		|| (
			connection->server && (packet->type == QUIC_PACKET_TYPE_INITIAL)
			&& quic_connection_id_equal (&packet->destination, quic_connection_first_id (connection))
		);

}

// a copy of a packet does not move the connection, and neither does a peer that has no place for another address
static bool quic_connection_is_placed (QuicConnection *connection, const QuicLevel level, const QuicPayload *payload) {

	return connection->from->used || (
		!quic_ranges_has (&connection->spaces[level].received, payload->number) && !quic_connection_adopt_path (connection)
	);

}

// the peer started a phase: this side follows it before it acknowledges the packet (RFC 9001 section 6.2)
static void quic_connection_follow (QuicConnection *connection, const QuicLevel level, const QuicPayload *payload) {

	if (payload->updated) {
		QuicSpace *space = &connection->spaces[level];

		connection->forget_time = quic_connection_end_time (connection);

		if (space->write.phase != space->read.phase) {
			if (!quic_keys_update (&space->write, space->next_number)) connection->phase_number = space->next_number;
		}

		if (quic_keys_prepare (&space->read) || quic_keys_prepare (&space->write)) {
			quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
		}
	}

}

// the packet is authentic
static void quic_connection_opened (
	QuicConnection *connection, const QuicPacket *packet, const QuicLevel level, const QuicPayload *payload
) {

	QuicSpace *space = &connection->spaces[level];

	// who copied a packet does not keep alive a connection whose peer is not there
	const bool repeated = quic_ranges_has (&space->received, payload->number);

	connection->opened += 1;
	if (!repeated) {
		connection->idle_start = connection->now;
		connection->idle_sent = false;
		connection->keep_sent = false;
		connection->probe_start = connection->now;
	}

	if (!connection->heard) {
		connection->heard = true;
		if (!connection->server) connection->peer_id = packet->source;
	}

	// a client that has the keys of the handshake proved its address, and does not need the first ones
	if (connection->server && (level == QUIC_LEVEL_HANDSHAKE)) {
		connection->path->state = QUIC_PATH_STATE_VALID;
		connection->proved = connection->path;
		quic_connection_discard (connection, QUIC_LEVEL_INITIAL);
	}

	if (quic_connection_is_open (connection) && !repeated) {
		quic_connection_frames (connection, level, packet->type, payload);
	}

}

static void quic_connection_protected (QuicConnection *connection, const QuicPacket *packet, u8 *datagram) {

	QuicLevel level = QUIC_LEVEL_INITIAL;

	// 1-RTT is never opened before the handshake is complete, also with its keys (RFC 9001 section 5.7)
	const bool usable = quic_level_of_packet (packet->type, &level)
		&& connection->spaces[level].read.ready
		&& ((level != QUIC_LEVEL_APPLICATION) || (connection->state != QUIC_CONNECTION_STATE_HANDSHAKE));

	// the Initial packets of a server never have a token (RFC 9000 section 17.2.2)
	const bool tokened = !connection->server && (packet->type == QUIC_PACKET_TYPE_INITIAL) && packet->token_length;

	if (usable && !tokened && quic_connection_is_for_us (connection, packet) && quic_connection_is_from_peer (connection, packet)) {
		QuicSpace *space = &connection->spaces[level];

		QuicPayload payload;
		switch (quic_protection_open (&space->read, packet, datagram, space->expected, &payload)) {
			case QUIC_OPEN_RESULT_DONE:
				// also when its address has no place: the keys to read already changed
				quic_connection_follow (connection, level, &payload);
				if (quic_connection_is_placed (connection, level, &payload)) quic_connection_opened (connection, packet, level, &payload);
				break;

			case QUIC_OPEN_RESULT_VIOLATION: quic_connection_fail (connection, QUIC_ERROR_PROTOCOL_VIOLATION, 0); break;
			case QUIC_OPEN_RESULT_LIMIT: quic_connection_fail (connection, QUIC_ERROR_AEAD_LIMIT_REACHED, 0); break;

			default: break;
		}
	}

}

// the close is said again, each time less often (RFC 9000 section 10.2.1)
static void quic_connection_answer_close (QuicConnection *connection) {

	connection->close_datagrams += 1;

	if (!(connection->close_datagrams & (connection->close_datagrams - 1))) connection->close_due = true;

}

// the peer does not know the connection anymore: nothing that is sent to it would be read (RFC 9000 section 10.3.1)
static void quic_connection_forgotten (QuicConnection *connection) {

	connection->reset = true;
	connection->closed_by_peer = true;
	connection->state = QUIC_CONNECTION_STATE_DRAINING;
	connection->close_time = quic_connection_end_time (connection);

}

// reads a datagram whose path is known, or can be a new one
static void quic_connection_read (QuicConnection *connection, const Datagram *received) {

	u8 *datagram = received->data;
	const size_t length = received->length;

	connection->from->received += length;
	connection->from_ecn = received->ecn & DATAGRAM_ECN_MASK;

	// who closes only answers to the address that it knows
	if ((connection->state == QUIC_CONNECTION_STATE_CLOSING) && (connection->from == connection->path)) {
		quic_connection_answer_close (connection);
	}

	// the packets are opened in their place, so the end of the datagram is kept before
	const u64 opened = connection->opened;
	u8 tail[QUIC_RESET_TOKEN_SIZE];
	(void) memset (tail, 0, sizeof (tail));
	if (length >= sizeof (tail)) (void) memcpy (tail, datagram + length - sizeof (tail), sizeof (tail));

	QuicPacket packet;
	QuicConnectionId first;
	(void) memset (&first, 0, sizeof (QuicConnectionId));

	size_t offset = 0;
	while (
		quic_connection_is_open (connection) && (offset < length)
		&& !quic_packet_parse (&packet, datagram, length, offset, connection->own_id.length)
	) {
		if (!offset) first = packet.destination;

		// the packets of a datagram are all for the same id (RFC 9000 section 12.2)
		const bool same = quic_connection_id_equal (&packet.destination, &first);

		// a server drops the first packets of a small datagram (RFC 9000 section 14.1)
		const bool small = connection->server
			&& (packet.type == QUIC_PACKET_TYPE_INITIAL) && (length < QUIC_DATAGRAM_SIZE_MIN);

		if (same && !small) {
			if (packet.type == QUIC_PACKET_TYPE_NEGOTIATION) quic_connection_negotiation (connection, &packet);
			else if (packet.type == QUIC_PACKET_TYPE_RETRY) quic_connection_retry (connection, &packet, datagram);
			else quic_connection_protected (connection, &packet, datagram);
		}

		offset += packet.length;
	}

	if (
		quic_connection_is_open (connection) && (connection->opened == opened)
		&& quic_ids_is_reset (&connection->ids, tail, length)
	) quic_connection_forgotten (connection);

}

void quic_connection_receive (QuicConnection *connection, Datagram *received, const u64 now) {

	quic_connection_set_time (connection, now);

	QuicPath other;
	connection->from = quic_connection_find_path (connection, received);

	// a client can only move once its handshake is confirmed, and never to inside from outside; a server never does
	const bool possible = connection->server && (connection->state == QUIC_CONNECTION_STATE_CONFIRMED)
		&& (!quic_address_is_inner (&received->peer) || quic_address_is_inner (&connection->path->peer));

	if (!connection->from && possible) {
		quic_path_init (&other, &received->peer, &received->local, false);
		other.used = false;
		connection->from = &other;
	}

	if (connection->from) quic_connection_read (connection, received);

	connection->from = NULL;
	if (quic_connection_is_open (connection)) quic_connection_clean_paths (connection, false);

}

#pragma endregion

#pragma region time

// the longest time without packets, never less than three probe timeouts (RFC 9000 section 10.1)
static u64 quic_connection_idle_time (const QuicConnection *connection) {

	u64 time = connection->idle_time;

	if (connection->state == QUIC_CONNECTION_STATE_HANDSHAKE) {
		if (!time || (time > QUIC_IDLE_TIME_HANDSHAKE)) time = QUIC_IDLE_TIME_HANDSHAKE;
	}

	else {
		const u64 limit = QUIC_IDLE_TIME_MAX / QUIC_TIME_GRANULARITY;
		const u64 peer = connection->peer_parameters.idle_timeout;

		if (peer && (peer < limit) && (!time || ((peer * QUIC_TIME_GRANULARITY) < time))) time = peer * QUIC_TIME_GRANULARITY;
		if (!time || (time > QUIC_IDLE_TIME_MAX)) time = QUIC_IDLE_TIME_MAX;
	}

	// without the backoff: with it, a peer that is gone would always have more time
	const u64 least = quic_connection_long_time (connection);

	return (time > least) ? time : ((least < QUIC_IDLE_TIME_MAX) ? least : QUIC_IDLE_TIME_MAX);

}

// when a level probes, and which one (RFC 9002 section 6.2)
static u64 quic_connection_probe_time_of (const QuicConnection *connection, QuicLevel *level) {

	u64 time = QUIC_TIME_NEVER;

	const bool confirmed = (connection->state == QUIC_CONNECTION_STATE_CONFIRMED);

	for (int i = 0; i < QUIC_LEVEL_COUNT; i++) {
		const QuicSent *sent = &connection->spaces[i].sent;

		if (sent->waiting && ((i != QUIC_LEVEL_APPLICATION) || confirmed)) {
			const u64 end = sent->last_time + quic_recovery_timeout (&connection->recovery, (QuicLevel) i);
			if (end < time) {
				time = end;
				*level = (QuicLevel) i;
			}
		}
	}

	// what was lost of the handshake, or did not go out yet, is in no packet, and the ones of 1-RTT can take all the window: nobody acknowledges them
	// before the handshake ends, so only a probe takes it out
	if ((time == QUIC_TIME_NEVER) && !confirmed) {
		for (int i = 0; (i < QUIC_LEVEL_APPLICATION) && (time == QUIC_TIME_NEVER); i++) {
			const QuicSpace *space = &connection->spaces[i];

			if (space->write.ready && quic_crypto_waits (&space->crypto)) {
				const u64 start = space->sent.last_time ? space->sent.last_time : connection->probe_start;
				time = start + quic_recovery_timeout (&connection->recovery, (QuicLevel) i);
				*level = (QuicLevel) i;
			}
		}
	}

	// a server that does not know the address of its client can wait for it to send more
	if ((time == QUIC_TIME_NEVER) && !connection->server && !confirmed && !connection->validated) {
		*level = connection->spaces[QUIC_LEVEL_HANDSHAKE].write.ready ? QUIC_LEVEL_HANDSHAKE : QUIC_LEVEL_INITIAL;
		time = connection->probe_start + quic_recovery_timeout (&connection->recovery, *level);
	}

	return time;

}

// a side that can not send does not probe: more has to come first (RFC 9002 section 6.2.2.1)
static u64 quic_connection_probe_time (const QuicConnection *connection, QuicLevel *level) {

	return quic_path_has_room (connection->path, QUIC_DATAGRAM_SIZE_MIN)
		? quic_connection_probe_time_of (connection, level) : QUIC_TIME_NEVER;

}

static u64 quic_connection_loss_time (const QuicConnection *connection) {

	u64 time = QUIC_TIME_NEVER;
	for (int i = 0; i < QUIC_LEVEL_COUNT; i++) {
		if (connection->spaces[i].sent.loss_time < time) time = connection->spaces[i].sent.loss_time;
	}

	return time;

}

// a peer that waits for the answer of a request says nothing, and it is not idle: it is asked in the middle of the time
static u64 quic_connection_keep_time (const QuicConnection *connection) {

	const bool ready = (connection->state == QUIC_CONNECTION_STATE_COMPLETE)
		|| (connection->state == QUIC_CONNECTION_STATE_CONFIRMED);

	const bool keeps = ready && !connection->keep_sent && quic_streams_has_requests (&connection->streams);

	return keeps ? (connection->idle_start + (quic_connection_idle_time (connection) / 2)) : QUIC_TIME_NEVER;

}

u64 quic_connection_deadline (const QuicConnection *connection) {

	u64 time = QUIC_TIME_NEVER;

	if ((connection->state == QUIC_CONNECTION_STATE_CLOSING) || (connection->state == QUIC_CONNECTION_STATE_DRAINING)) {
		time = connection->close_time;
	}

	else if (quic_connection_is_open (connection)) {
		time = connection->idle_start + quic_connection_idle_time (connection);

		for (int i = 0; i < QUIC_LEVEL_COUNT; i++) {
			const QuicSpace *space = &connection->spaces[i];
			if (!space->ack_due && (space->ack_time < time)) time = space->ack_time;
		}

		const u64 keep_time = quic_connection_keep_time (connection);
		if (keep_time < time) time = keep_time;

		if (connection->forget_time < time) time = connection->forget_time;
		if (connection->ids.give_time < time) time = connection->ids.give_time;
		if (connection->pace_time < time) time = connection->pace_time;

		for (size_t i = 0; i < QUIC_PATHS_MAX; i++) {
			const u64 path_time = quic_path_deadline (&connection->paths[i]);
			if (path_time < time) time = path_time;
		}

		// a probe waits for the losses
		QuicLevel level = QUIC_LEVEL_INITIAL;
		u64 end = quic_connection_loss_time (connection);
		if (end == QUIC_TIME_NEVER) end = quic_connection_probe_time (connection, &level);
		if (end < time) time = end;
	}

	return time;

}

static void quic_connection_probe (QuicConnection *connection, const QuicLevel level) {

	QuicSpace *space = &connection->spaces[level];

	if ((space->sent.count + QUIC_CONNECTION_SENT_ROOM) > QUIC_SENT_PACKETS_MAX) {
		quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
	}

	// the same probe is not started again before its first packet goes out
	else if (space->probes_due < QUIC_PROBE_PACKETS) {
		space->probes_due = QUIC_PROBE_PACKETS;
		quic_recovery_probe (&connection->recovery, &space->sent, QUIC_PROBE_PACKETS);

		// the peer can need the other levels of the handshake to read this one (RFC 9002 section 6.2.4)
		for (int i = 0; i < QUIC_LEVEL_APPLICATION; i++) {
			QuicSpace *other = &connection->spaces[i];

			if ((i != (int) level) && other->write.ready && (other->sent.waiting || quic_crypto_waits (&other->crypto))) {
				other->probes_due = QUIC_PROBE_PACKETS;
				quic_recovery_probe (&connection->recovery, &other->sent, QUIC_PROBE_PACKETS);
			}
		}

		connection->recovery.probes += 1;
		connection->probe_start = connection->now;
	}

}

static void quic_connection_check_time (QuicConnection *connection) {

	const u64 now = connection->now;

	if ((connection->state == QUIC_CONNECTION_STATE_CLOSING) || (connection->state == QUIC_CONNECTION_STATE_DRAINING)) {
		if (!connection->close_time) connection->close_time = quic_connection_end_time (connection);
		else if (now >= connection->close_time) connection->state = QUIC_CONNECTION_STATE_CLOSED;
	}

	// nobody hears a close after so long
	else if (quic_connection_is_open (connection) && (now >= (connection->idle_start + quic_connection_idle_time (connection)))) {
		connection->state = QUIC_CONNECTION_STATE_CLOSED;
	}

	else if (quic_connection_is_open (connection)) {
		for (int i = 0; i < QUIC_LEVEL_COUNT; i++) {
			if (connection->spaces[i].ack_time <= now) connection->spaces[i].ack_due = true;
		}

		if (quic_connection_keep_time (connection) <= now) {
			connection->keep_sent = true;
			connection->ping_due = true;
		}

		if (connection->forget_time <= now) {
			quic_keys_forget (&connection->spaces[QUIC_LEVEL_APPLICATION].read);
			connection->forget_time = QUIC_TIME_NEVER;
		}

		if (connection->ids.give_time <= now) quic_connection_give_ids (connection);

		// the caller asks for datagrams after this: if they still have to wait, the time is set again
		if (connection->pace_time <= now) connection->pace_time = QUIC_TIME_NEVER;

		quic_connection_check_paths (connection);

		QuicLevel level = QUIC_LEVEL_INITIAL;
		const u64 loss_time = quic_connection_loss_time (connection);

		if (loss_time <= now) {
			for (int i = 0; i < QUIC_LEVEL_COUNT; i++) {
				QuicSent *sent = &connection->spaces[i].sent;
				if (sent->loss_time <= now) quic_recovery_detect (&connection->recovery, sent, now);
			}
		}

		else if ((loss_time == QUIC_TIME_NEVER) && (quic_connection_probe_time (connection, &level) <= now)) {
			quic_connection_probe (connection, level);
		}
	}

}

void quic_connection_expire (QuicConnection *connection, const u64 now) {

	quic_connection_set_time (connection, now);
	quic_connection_check_time (connection);

}

#pragma endregion

#pragma region send

// whether a level can send what counts in the network: a probe always can (RFC 9002 section 7.5)
static bool quic_connection_level_has_room (const QuicConnection *connection, const QuicLevel level) {

	const QuicSpace *space = &connection->spaces[level];

	const size_t room = QUIC_CONNECTION_SENT_ROOM + (space->probes_due ? 0 : QUIC_CONNECTION_PROBES_ROOM);

	return ((space->sent.count + room) <= QUIC_SENT_PACKETS_MAX)
		&& (space->probes_due || (
			quic_congestion_has_room (&connection->recovery.congestion)
			&& quic_congestion_is_paced (&connection->recovery.congestion)
		));

}

static bool quic_connection_level_has_data (const QuicConnection *connection, const QuicLevel level) {

	return quic_crypto_waits (&connection->spaces[level].crypto) || ((level == QUIC_LEVEL_APPLICATION) && (
		connection->done_due || connection->ping_due
		|| quic_ids_wait (&connection->ids) || quic_streams_wait (&connection->streams)
	));

}

// whether a level has something to say
static bool quic_connection_level_waits (const QuicConnection *connection, const QuicLevel level) {

	const QuicSpace *space = &connection->spaces[level];

	bool waits = false;

	if (space->write.ready) {
		if (connection->state == QUIC_CONNECTION_STATE_CLOSING) waits = connection->close_due;

		else waits = space->ack_due || (
			quic_connection_level_has_room (connection, level)
			&& (space->probes_due || quic_connection_level_has_data (connection, level))
		);
	}

	return waits;

}

static void quic_connection_write_close (const QuicConnection *connection, const QuicLevel level, QuicWriter *writer) {

	QuicFrame frame;
	(void) memset (&frame, 0, sizeof (QuicFrame));
	frame.type = QUIC_FRAME_TYPE_CONNECTION_CLOSE;
	frame.as.close.error = connection->error;
	frame.as.close.frame = connection->error_frame;

	if (connection->error_application) {
		if (level == QUIC_LEVEL_APPLICATION) frame.type = QUIC_FRAME_TYPE_APPLICATION_CLOSE;

		// the error of the application is not said before 1-RTT (RFC 9000 section 10.2.3)
		else frame.as.close.error = QUIC_ERROR_APPLICATION;
	}

	(void) quic_frame_write (writer, &frame);

}

static void quic_connection_write_ack (QuicConnection *connection, const QuicLevel level, QuicWriter *writer, QuicSentPacket *sent) {

	QuicSpace *space = &connection->spaces[level];

	const u64 delay = (level == QUIC_LEVEL_APPLICATION)
		? ((connection->now - space->largest_time) >> connection->ack_exponent) : 0;

	const bool marks = space->ecn_received[0] || space->ecn_received[1] || space->ecn_received[2];

	if (space->ack_packets && !quic_ranges_write (&space->received, delay, marks ? space->ecn_received : NULL, writer)) {
		sent->acknowledged = space->expected;

		space->ack_due = false;
		space->ack_packets = 0;
		space->ack_time = QUIC_TIME_NEVER;
	}

}

static void quic_connection_write_frames (
	QuicConnection *connection, const QuicLevel level, QuicWriter *writer, QuicSentPacket *sent
) {

	QuicSpace *space = &connection->spaces[level];

	if (connection->state == QUIC_CONNECTION_STATE_CLOSING) quic_connection_write_close (connection, level, writer);

	else {
		quic_connection_write_ack (connection, level, writer, sent);

		// each packet of a probe carries the data: a PING alone does not help a peer that waits for it
		if (space->probes_due && !quic_connection_level_has_data (connection, level)) {
			quic_recovery_probe (&connection->recovery, &space->sent, QUIC_PROBE_PACKETS);
		}

		if (quic_connection_level_has_room (connection, level)) {
			(void) quic_crypto_write (&space->crypto, writer, sent);

			if (level == QUIC_LEVEL_APPLICATION) {
				if (connection->done_due && !quic_writer_byte (writer, QUIC_FRAME_TYPE_HANDSHAKE_DONE)) {
					(void) memset (&sent->frames[sent->n_frames], 0, sizeof (QuicSentFrame));
					sent->frames[sent->n_frames].type = QUIC_FRAME_TYPE_HANDSHAKE_DONE;
					sent->n_frames += 1;
					connection->done_due = false;
				}

				quic_ids_write (&connection->ids, writer, sent);
				quic_streams_write (&connection->streams, writer, sent);
			}

			sent->eliciting = (sent->n_frames > 0);

			// a probe without data still asks for an answer
			const bool ping = (space->probes_due && !sent->eliciting)
				|| ((level == QUIC_LEVEL_APPLICATION) && connection->ping_due);
			if (ping && !quic_writer_byte (writer, QUIC_FRAME_TYPE_PING)) {
				if (level == QUIC_LEVEL_APPLICATION) connection->ping_due = false;
				sent->eliciting = true;
			}
		}
	}

}

// the payload grows with padding up to a size
static void quic_connection_pad (QuicWriter *writer, const size_t length) {

	if (writer->length < length) {
		(void) memset (writer->data + writer->length, QUIC_FRAME_TYPE_PADDING, length - writer->length);
		writer->length = length;
	}

}

// a packet left: the ones that count in the network are remembered until their answer
static void quic_connection_sent (QuicConnection *connection, const QuicLevel level, QuicSentPacket *sent, const bool padded) {

	QuicSpace *space = &connection->spaces[level];

	if (sent->eliciting || padded) {
		sent->state = QUIC_SENT_STATE_SENT;
		quic_sent_add (&space->sent, &connection->recovery, sent);

		if (sent->eliciting) {
			if (space->probes_due) space->probes_due -= 1;

			// the first packet that asks for an answer starts the time again (RFC 9000, section 10.1), but not the
			// question of whether the peer is there, nor its repetitions: one that left has the same time as without it
			if (!connection->idle_sent && (sent->n_frames || !connection->keep_sent)) {
				connection->idle_sent = true;
				connection->idle_start = connection->now;
			}
		}
	}

	else if (sent->acknowledged) {
		space->acks[space->next_ack].number = sent->number;
		space->acks[space->next_ack].acknowledged = sent->acknowledged;
		space->next_ack = (space->next_ack + 1) % QUIC_ACKS_MAX;
	}

}

// a number that is never sent finds a peer that acknowledges what it did not receive (RFC 9000 section 21.4)
static void quic_connection_skip (QuicConnection *connection) {

	QuicSpace *space = &connection->spaces[QUIC_LEVEL_APPLICATION];

	// a side that only acknowledges can wait for its own ACKs without end
	const bool enough = (space->sent.states[QUIC_SENT_STATE_SKIPPED] >= QUIC_SENT_SKIPPED_WAITING);

	if (!enough && (space->next_number >= connection->skip_number)) {
		QuicSentPacket skipped;
		(void) memset (&skipped, 0, sizeof (QuicSentPacket));
		skipped.number = space->next_number;
		skipped.time = connection->now;
		skipped.state = QUIC_SENT_STATE_SKIPPED;
		quic_sent_add (&space->sent, &connection->recovery, &skipped);

		space->next_number += 1;
		quic_connection_choose_skip (connection);
	}

}

// writes a packet at the start of some room; with fill it takes all of it when no other packet follows
// returns its bytes, 0 when it could not be written
static size_t quic_connection_write_packet (
	QuicConnection *connection, const QuicLevel level, u8 *bytes, const size_t room, const bool last, const bool fill
) {

	size_t length = 0;

	QuicSpace *space = &connection->spaces[level];

	// the room of the packet and of a number that is skipped: without it only an ACK or the close leave
	const bool closing = (connection->state == QUIC_CONNECTION_STATE_CLOSING);
	const bool counts = !closing && ((space->sent.count + QUIC_CONNECTION_SENT_ROOM) <= QUIC_SENT_PACKETS_MAX);
	if (counts && quic_sent_reserve (&space->sent, QUIC_CONNECTION_SENT_ROOM)) {
		quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
	}

	else if (counts && (level == QUIC_LEVEL_APPLICATION)) quic_connection_skip (connection);

	QuicSentPacket sent;
	(void) memset (&sent, 0, sizeof (QuicSentPacket));

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = quic_level_packet (level);
	packet.destination = connection->peer_id;
	packet.source = connection->own_id;
	if (level == QUIC_LEVEL_INITIAL) {
		packet.token = connection->token;
		packet.token_length = connection->token_length;
	}

	const size_t number_length = quic_number_size (space->next_number + 1 - space->sent.acknowledged);
	const size_t header_length = quic_packet_header_size (&packet, number_length);

	if ((header_length + QUIC_TAG_SIZE + QUIC_NUMBER_SIZE_MAX) < room) {
		QuicWriter payload;
		quic_writer_init (&payload, bytes + header_length, room - header_length - QUIC_TAG_SIZE);

		quic_connection_write_frames (connection, level, &payload, &sent);

		if (payload.length) {
			// the sample of the header needs these bytes
			quic_connection_pad (&payload, QUIC_NUMBER_SIZE_MAX - number_length);

			bool padded = false;
			const size_t used = header_length + payload.length + QUIC_TAG_SIZE;
			if (fill && (last || ((room - used) < QUIC_CONNECTION_ROOM_MIN))) {
				padded = (payload.length < payload.size);
				quic_connection_pad (&payload, payload.size);
			}

			QuicWriter header;
			quic_writer_init (&header, bytes, header_length);

			const u64 number = space->next_number;
			space->next_number += 1;

			const bool written = !quic_packet_header_write (
				&header, &packet, space->write.phase, number, number_length, payload.length
			) && !quic_protection_seal (
				&space->write, bytes, header_length - number_length, number_length, payload.length, number
			);

			if (written) {
				length = header_length + payload.length + QUIC_TAG_SIZE;

				sent.number = number;
				sent.time = connection->now;
				sent.size = (u16) length;
				sent.marked = connection->marks;
				sent.generation = connection->recovery.generation;
				sent.moves = connection->recovery.moves;
				if (connection->marks) space->ecn_sent += 1;
				if (quic_connection_is_open (connection)) quic_connection_sent (connection, level, &sent, padded && counts);
			}

			else quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
		}
	}

	return length;

}

// the keys change before they reach their limit, when the peer lets them
static void quic_connection_refresh_keys (QuicConnection *connection) {

	const QuicKeys *keys = &connection->spaces[QUIC_LEVEL_APPLICATION].write;

	const u64 left = quic_keys_left (keys);

	if (keys->ready && (left < (QUIC_SEAL_LIMIT_AES / 2)) && quic_connection_update_keys (connection)) {
		if (left <= QUIC_CONNECTION_LAST_PACKETS) quic_connection_fail (connection, QUIC_ERROR_AEAD_LIMIT_REACHED, 0);
		else if (!(left % QUIC_CONNECTION_PING_PACKETS)) connection->ping_due = true;
	}

}

// a datagram with only the frames of a path: it can be another one than the path in use, and its window is not of it
static size_t quic_connection_write_path (QuicConnection *connection, QuicPath *path, u8 *bytes) {

	size_t length = 0;

	QuicSpace *space = &connection->spaces[QUIC_LEVEL_APPLICATION];

	// it is filled when the limit of the address lets it (RFC 9000 sections 8.2.1 and 8.2.2)
	const size_t room = quic_path_room (path, QUIC_DATAGRAM_SIZE_MIN);

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = QUIC_PACKET_TYPE_SHORT;
	packet.destination = path->id;

	const size_t number_length = quic_number_size (space->next_number + 1 - space->sent.acknowledged);
	const size_t header_length = quic_packet_header_size (&packet, number_length);

	const bool counts = ((space->sent.count + QUIC_CONNECTION_SENT_ROOM) <= QUIC_SENT_PACKETS_MAX);

	if (counts && quic_sent_reserve (&space->sent, 1)) quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);

	else if (counts && ((header_length + QUIC_TAG_SIZE + QUIC_NUMBER_SIZE_MAX) < room)) {
		QuicWriter payload;
		quic_writer_init (&payload, bytes + header_length, room - header_length - QUIC_TAG_SIZE);

		const u8 failed = quic_path_write (
			path, &payload, (room < QUIC_DATAGRAM_SIZE_MIN), connection->now, quic_connection_path_timeout (connection)
		);

		if (!failed && payload.length) {
			quic_connection_pad (&payload, payload.size);

			QuicWriter header;
			quic_writer_init (&header, bytes, header_length);

			const u64 number = space->next_number;
			space->next_number += 1;

			if (!quic_packet_header_write (
				&header, &packet, space->write.phase, number, number_length, payload.length
			) && !quic_protection_seal (
				&space->write, bytes, header_length - number_length, number_length, payload.length, number
			)) {
				length = header_length + payload.length + QUIC_TAG_SIZE;

				// its loss is known by the clock of the path
				QuicSentPacket sent;
				(void) memset (&sent, 0, sizeof (QuicSentPacket));
				sent.number = number;
				sent.time = connection->now;
				sent.size = (u16) length;
				sent.state = QUIC_SENT_STATE_SENT;
				quic_sent_add (&space->sent, &connection->recovery, &sent);
			}

			else quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
		}

		else if (failed) quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
	}

	return length;

}

static size_t quic_connection_send_paths (QuicConnection *connection, u8 *bytes, QuicPath **from) {

	size_t length = 0;

	const bool possible = quic_connection_is_open (connection) && (connection->state != QUIC_CONNECTION_STATE_HANDSHAKE)
		&& connection->spaces[QUIC_LEVEL_APPLICATION].write.ready;

	for (size_t i = 0; possible && (i < QUIC_PATHS_MAX) && !length; i++) {
		QuicPath *path = &connection->paths[i];
		if (quic_path_waits (path)) {
			length = quic_connection_write_path (connection, path, bytes);
			*from = path;
		}
	}

	return length;

}

// something waits only for the rhythm: it is not that the application has nothing (RFC 9002 section 7.8)
static bool quic_connection_waits_rhythm (const QuicConnection *connection) {

	const QuicCongestion *congestion = &connection->recovery.congestion;

	bool waits = false;

	if (quic_connection_is_open (connection) && quic_congestion_has_room (congestion) && !quic_congestion_is_paced (congestion)) {
		for (int i = 0; i < QUIC_LEVEL_COUNT; i++) {
			waits = waits || (connection->spaces[i].write.ready && quic_connection_level_has_data (connection, (QuicLevel) i));
		}
	}

	return waits;

}

bool quic_connection_send (
	QuicConnection *connection, Datagram *sent, const size_t size, const u64 now
) {

	u8 *datagram = sent->data;
	QuicPath *path = NULL;
	size_t length = 0;

	quic_connection_expire (connection, now);

	const size_t room = (size < QUIC_DATAGRAM_SIZE_MIN) ? size : QUIC_DATAGRAM_SIZE_MIN;

	// the first flight of a client starts here
	if (
		!connection->server && (connection->state == QUIC_CONNECTION_STATE_HANDSHAKE)
		&& !connection->spaces[QUIC_LEVEL_INITIAL].discarded
		&& !connection->spaces[QUIC_LEVEL_INITIAL].crypto.output.end
	) quic_connection_advance (connection);

	quic_connection_refresh_keys (connection);
	quic_congestion_pace (&connection->recovery.congestion, connection->recovery.rtt.smoothed, connection->now);

	if (size >= QUIC_DATAGRAM_SIZE_MIN) length = quic_connection_send_paths (connection, datagram, &path);
	const bool alone = (length > 0);
	if (!alone) path = connection->path;

	// the limit of an address that is not proved stops everything, also the probes and the close
	const bool possible = !alone && (size >= QUIC_DATAGRAM_SIZE_MIN) && quic_path_has_room (path, QUIC_DATAGRAM_SIZE_MIN);
	// a network can drop the marked ones: what is sent again while it is not known goes without a mark
	connection->marks = possible && quic_path_marks (path)
		&& ((path->ecn == QUIC_PATH_ECN_CAPABLE) || !connection->recovery.probes);

	if (possible && (connection->state <= QUIC_CONNECTION_STATE_CLOSING)) {
		const bool closing = (connection->state == QUIC_CONNECTION_STATE_CLOSING);

		// a datagram with an Initial packet is filled by its last packet; a server does not fill the ones with only an ACK
		// (RFC 9000 section 14.1)
		const QuicSpace *initial = &connection->spaces[QUIC_LEVEL_INITIAL];
		const bool fill = quic_connection_level_waits (connection, QUIC_LEVEL_INITIAL) && (
			!connection->server || closing || initial->probes_due
			|| (
				quic_connection_level_has_room (connection, QUIC_LEVEL_INITIAL)
				&& quic_connection_level_has_data (connection, QUIC_LEVEL_INITIAL)
			)
		);

		for (int i = 0; i < QUIC_LEVEL_COUNT; i++) {
			const QuicLevel level = (QuicLevel) i;

			const bool fits = ((room - length) >= QUIC_CONNECTION_ROOM_MIN) || !length;
			if (fits && quic_connection_level_waits (connection, level)) {
				bool last = true;
				for (int next = i + 1; next < QUIC_LEVEL_COUNT; next++) {
					if (quic_connection_level_waits (connection, (QuicLevel) next)) last = false;
				}

				const size_t written = quic_connection_write_packet (
					connection, level, datagram + length, room - length, last, fill
				);

				length += written;

				// the server has the keys of the handshake once it reads this packet
				if (written && !connection->server && (level == QUIC_LEVEL_HANDSHAKE)) {
					quic_connection_discard (connection, QUIC_LEVEL_INITIAL);
				}
			}
		}

		if (closing) connection->close_due = false;

		// the application, not the window, is what limits: the window does not grow (RFC 9002 section 7.8)
		if (!length && quic_congestion_has_room (&connection->recovery.congestion)) {
			const bool waits = quic_connection_waits_rhythm (connection);

			connection->recovery.congestion.full = waits;
			connection->pace_time = waits ? quic_congestion_pace_end (
				&connection->recovery.congestion, connection->recovery.rtt.smoothed
			) : QUIC_TIME_NEVER;
		}
	}

	const bool marked = connection->marks && length;
	path->sent += length;
	if (marked) path->marked += 1;

	sent->peer = path->peer;
	sent->local = path->local;
	sent->length = length;
	sent->ecn = marked ? QUIC_ECN_MARK : 0;

	return (length > 0);

}

u8 quic_connection_ping (QuicConnection *connection) {

	const bool possible = (connection->state == QUIC_CONNECTION_STATE_COMPLETE)
		|| (connection->state == QUIC_CONNECTION_STATE_CONFIRMED);

	if (possible) connection->ping_due = true;

	return possible ? 0 : 1;

}

u8 quic_connection_update_keys (QuicConnection *connection) {

	u8 retval = 1;

	QuicSpace *space = &connection->spaces[QUIC_LEVEL_APPLICATION];

	// the peer has the keys in use when it acknowledged one of their packets, and answered with them: if not, the two
	// sides could be more than one phase apart
	const bool possible = (connection->state == QUIC_CONNECTION_STATE_CONFIRMED)
		&& (space->sent.acknowledged > connection->phase_number)
		&& (space->write.phase == space->read.phase);

	if (possible && !quic_keys_update (&space->write, space->next_number)) {
		connection->phase_number = space->next_number;

		retval = quic_keys_prepare (&space->write);
		if (retval) quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
	}

	return retval;

}

#pragma endregion
