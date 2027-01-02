#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"

// a packet is lost after 9/8 of a round trip (RFC 9002 section 6.1.2)
#define QUIC_RECOVERY_LOSS_NUMERATOR		9
#define QUIC_RECOVERY_LOSS_DENOMINATOR		8

#pragma region rtt

void quic_rtt_init (QuicRtt *rtt) {

	(void) memset (rtt, 0, sizeof (QuicRtt));

	rtt->smoothed = QUIC_RTT_INITIAL;
	rtt->variation = QUIC_RTT_INITIAL / 2;

}

void quic_rtt_sample (QuicRtt *rtt, const u64 latest, const u64 delay, const u64 now) {

	rtt->latest = latest;

	if (!rtt->sampled) {
		rtt->min = latest;
		rtt->smoothed = latest;
		rtt->variation = latest / 2;

		rtt->first_time = now;
		rtt->sampled = true;
	}

	else {
		if (latest < rtt->min) rtt->min = latest;

		// the delay is not believed when it leaves less than the smallest round trip
		const u64 adjusted = ((latest - rtt->min) >= delay) ? (latest - delay) : latest;
		const u64 difference = (rtt->smoothed > adjusted) ? (rtt->smoothed - adjusted) : (adjusted - rtt->smoothed);

		rtt->variation = ((3 * rtt->variation) + difference) / 4;
		rtt->smoothed = ((7 * rtt->smoothed) + adjusted) / 8;
	}

}

u64 quic_rtt_timeout (const QuicRtt *rtt, const u64 max_delay) {

	u64 margin = 4 * rtt->variation;
	if (margin < QUIC_TIME_GRANULARITY) margin = QUIC_TIME_GRANULARITY;

	return rtt->smoothed + margin + max_delay;

}

#pragma endregion

#pragma region sent

void quic_sent_init (QuicSent *sent, const QuicLevel level) {

	(void) memset (sent, 0, sizeof (QuicSent));

	sent->level = level;
	sent->loss_time = QUIC_TIME_NEVER;

}

static QuicSentPacket *quic_sent_at (const QuicSent *sent, const size_t index) {

	return &sent->packets[(sent->start + index) & (sent->size - 1)];

}

void quic_sent_end (QuicSent *sent, QuicRecovery *recovery) {

	for (size_t i = 0; i < sent->count; i++) {
		const QuicSentPacket *packet = quic_sent_at (sent, i);
		if ((packet->state == QUIC_SENT_STATE_SENT) && (packet->generation == recovery->generation)) {
			quic_congestion_removed (&recovery->congestion, packet->size);
		}
	}

	free (sent->packets);

	quic_sent_init (sent, sent->level);

}

u8 quic_sent_reserve (QuicSent *sent, const size_t count) {

	u8 retval = 0;

	const size_t needed = sent->count + count;
	if (needed > sent->size) {
		size_t size = sent->size ? sent->size : QUIC_SENT_PACKETS_MIN;
		while (size < needed) size *= 2;

		QuicSentPacket *packets = NULL;
		if (size <= QUIC_SENT_PACKETS_MAX) packets = (QuicSentPacket *) malloc (size * sizeof (QuicSentPacket));

		if (packets) {
			for (size_t i = 0; i < sent->count; i++) packets[i] = *quic_sent_at (sent, i);

			free (sent->packets);
			sent->packets = packets;
			sent->size = size;
			sent->start = 0;
		}

		else retval = 1;
	}

	return retval;

}

void quic_sent_add (QuicSent *sent, QuicRecovery *recovery, const QuicSentPacket *packet) {

	*quic_sent_at (sent, sent->count) = *packet;
	sent->count += 1;
	sent->states[packet->state] += 1;

	if (packet->state == QUIC_SENT_STATE_SENT) {
		if (packet->generation == recovery->generation) quic_congestion_sent (&recovery->congestion, packet->size);

		if (packet->eliciting) {
			sent->waiting += 1;
			sent->last_time = packet->time;
		}
	}

}

static void quic_sent_change (QuicSent *sent, QuicSentPacket *packet, const QuicSentState state) {

	sent->states[packet->state] -= 1;
	packet->state = state;
	sent->states[state] += 1;

}

// the index of the first packet whose number is not less than this one
static size_t quic_sent_find (const QuicSent *sent, const u64 number) {

	size_t low = 0;
	size_t high = sent->count;

	while (low < high) {
		const size_t middle = low + ((high - low) / 2);
		if (quic_sent_at (sent, middle)->number < number) low = middle + 1;
		else high = middle;
	}

	return low;

}

#pragma endregion

#pragma region recovery

void quic_recovery_init (QuicRecovery *recovery, QuicSentDone done, void *owner) {

	(void) memset (recovery, 0, sizeof (QuicRecovery));

	quic_rtt_init (&recovery->rtt);
	quic_congestion_init (&recovery->congestion);

	recovery->generation = 1;
	recovery->max_delay = QUIC_ACK_DELAY_DEFAULT * QUIC_TIME_GRANULARITY;
	recovery->done = done;
	recovery->owner = owner;

}

void quic_recovery_restart (QuicRecovery *recovery) {

	quic_rtt_init (&recovery->rtt);
	quic_congestion_init (&recovery->congestion);

	recovery->generation += 1;
	recovery->probes = 0;

}

static u64 quic_recovery_max_delay (const QuicRecovery *recovery, const QuicLevel level) {

	return (level == QUIC_LEVEL_APPLICATION) ? recovery->max_delay : 0;

}

u64 quic_recovery_timeout (const QuicRecovery *recovery, const QuicLevel level) {

	const unsigned int shift = (recovery->probes < QUIC_PROBES_SHIFT_MAX) ? recovery->probes : QUIC_PROBES_SHIFT_MAX;

	return quic_rtt_timeout (&recovery->rtt, quic_recovery_max_delay (recovery, level)) << shift;

}

static void quic_recovery_done (QuicRecovery *recovery, const QuicSent *sent, const QuicSentPacket *packet, const bool lost) {

	for (u8 i = 0; i < packet->n_frames; i++) recovery->done (recovery->owner, sent->level, &packet->frames[i], lost);

}

static size_t quic_sent_over (const size_t count, const size_t limit) {

	return (count > limit) ? (count - limit) : 0;

}

// the packets that are not needed also leave from behind one that still is: a single lost one does not keep the ones of
// a whole transfer. The newest one stays, to know what is between it and the next one
static void quic_sent_compact (QuicSent *sent) {

	size_t lost = 0;
	size_t skipped = 0;

	size_t next = quic_sent_find (sent, sent->acknowledged);
	if (next == sent->count) next -= 1;

	for (size_t i = next; i > 0; i--) {
		QuicSentPacket *packet = quic_sent_at (sent, i - 1);

		bool stays = false;
		switch (packet->state) {
			case QUIC_SENT_STATE_ACKNOWLEDGED: break;
			case QUIC_SENT_STATE_LOST: stays = (lost < QUIC_SENT_LOST_MAX); lost += 1; break;
			case QUIC_SENT_STATE_SKIPPED: stays = (skipped < QUIC_SENT_SKIPPED_MAX); skipped += 1; break;
			default: stays = true; break;
		}

		if (stays) {
			next -= 1;
			if (next != (i - 1)) *quic_sent_at (sent, next) = *packet;
		}

		else {
			if (packet->separated || (packet->state == QUIC_SENT_STATE_ACKNOWLEDGED)) quic_sent_at (sent, next)->separated = true;
			sent->states[packet->state] -= 1;
		}
	}

	sent->start = (sent->start + next) & (sent->size - 1);
	sent->count -= next;

}

// the oldest packets leave when nothing else can come from them
static void quic_recovery_clean (const QuicRecovery *recovery, QuicSent *sent, const u64 now) {

	const u64 patience = QUIC_TIMEOUTS_LONG
		* quic_rtt_timeout (&recovery->rtt, quic_recovery_max_delay (recovery, sent->level));

	bool done = true;
	while (done && sent->count) {
		const QuicSentPacket *packet = quic_sent_at (sent, 0);

		switch (packet->state) {
			case QUIC_SENT_STATE_ACKNOWLEDGED: break;
			case QUIC_SENT_STATE_SKIPPED: done = (packet->number < sent->acknowledged); break;
			case QUIC_SENT_STATE_LOST: done = ((now - packet->time) > patience); break;

			default: done = false; break;
		}

		if (done) {
			sent->states[packet->state] -= 1;
			sent->start = (sent->start + 1) & (sent->size - 1);
			sent->count -= 1;
		}
	}

	// all of them are visited, so there have to be enough
	const size_t spare = sent->states[QUIC_SENT_STATE_ACKNOWLEDGED]
		+ quic_sent_over (sent->states[QUIC_SENT_STATE_LOST], QUIC_SENT_LOST_MAX)
		+ quic_sent_over (sent->states[QUIC_SENT_STATE_SKIPPED], QUIC_SENT_SKIPPED_MAX);

	if ((spare > QUIC_SENT_PACKETS_MIN) && ((spare * QUIC_SENT_SPARE_PART) > sent->count)) quic_sent_compact (sent);

}

// whether everything that was sent for a long time was lost (RFC 9002 section 7.6.2)
static bool quic_recovery_is_persistent (const QuicRecovery *recovery, const QuicSent *sent) {

	const u64 duration = QUIC_TIMEOUTS_LONG * quic_rtt_timeout (&recovery->rtt, recovery->max_delay);

	bool persistent = false;
	bool started = false;
	u64 start = 0;

	for (size_t i = 0; (i < sent->count) && !persistent; i++) {
		const QuicSentPacket *packet = quic_sent_at (sent, i);

		if (packet->separated) started = false;

		if ((packet->state == QUIC_SENT_STATE_LOST) && packet->eliciting) {
			if (started) persistent = ((packet->time - start) > duration);

			else if (recovery->rtt.sampled && (packet->time > recovery->rtt.first_time)) {
				started = true;
				start = packet->time;
			}
		}

		else if ((packet->state == QUIC_SENT_STATE_ACKNOWLEDGED) || (packet->state == QUIC_SENT_STATE_SENT)) started = false;
	}

	return persistent;

}

void quic_recovery_detect (QuicRecovery *recovery, QuicSent *sent, const u64 now) {

	const QuicRtt *rtt = &recovery->rtt;

	u64 delay = (rtt->latest > rtt->smoothed) ? rtt->latest : rtt->smoothed;
	delay = (delay * QUIC_RECOVERY_LOSS_NUMERATOR) / QUIC_RECOVERY_LOSS_DENOMINATOR;
	if (delay < QUIC_TIME_GRANULARITY) delay = QUIC_TIME_GRANULARITY;

	sent->loss_time = QUIC_TIME_NEVER;

	bool lost = false;
	u64 lost_time = 0;

	// from the newest one: the numbers that were skipped are not packets that came before
	u64 skipped = 0;
	for (size_t i = quic_sent_find (sent, sent->acknowledged); i > 0; i--) {
		QuicSentPacket *packet = quic_sent_at (sent, i - 1);

		if (packet->state == QUIC_SENT_STATE_SKIPPED) skipped += 1;

		else if (packet->state == QUIC_SENT_STATE_SENT) {
			const bool passed = ((sent->acknowledged - 1) >= (packet->number + QUIC_LOSS_PACKETS + skipped));

			if (passed || ((now - packet->time) >= delay)) {
				quic_sent_change (sent, packet, QUIC_SENT_STATE_LOST);
				if (packet->eliciting) sent->waiting -= 1;

				// what was sent in another window says nothing of this one
				if (packet->generation == recovery->generation) {
					if (!lost || (packet->time > lost_time)) lost_time = packet->time;
					lost = true;

					quic_congestion_removed (&recovery->congestion, packet->size);
				}

				quic_recovery_done (recovery, sent, packet, true);
			}

			else if ((packet->time + delay) < sent->loss_time) sent->loss_time = packet->time + delay;
		}
	}

	if (lost) {
		quic_congestion_event (&recovery->congestion, lost_time, now);
		if (quic_recovery_is_persistent (recovery, sent)) quic_congestion_collapse (&recovery->congestion);
	}

	quic_recovery_clean (recovery, sent, now);

}

void quic_recovery_probe (QuicRecovery *recovery, const QuicSent *sent, const unsigned int count) {

	unsigned int given = 0;
	for (size_t i = 0; (i < sent->count) && (given < count); i++) {
		const QuicSentPacket *packet = quic_sent_at (sent, i);

		if ((packet->state == QUIC_SENT_STATE_SENT) && packet->n_frames) {
			quic_recovery_done (recovery, sent, packet, true);
			given += 1;
		}
	}

}

u8 quic_recovery_ack (
	QuicRecovery *recovery, QuicSent *sent, const QuicAckFrame *ack, const u64 delay, const u64 now, u64 *heard
) {

	u8 retval = 0;

	*heard = 0;
	sent->ack_marked = 0;
	sent->ack_time = 0;

	if (ack->largest >= sent->acknowledged) sent->acknowledged = ack->largest + 1;

	bool any = false;
	bool eliciting = false;
	bool largest = false;
	u64 largest_time = 0;

	QuicReader reader;
	QuicRange range;
	quic_ack_first (ack, &reader, &range);

	bool more = true;
	while (more) {
		for (size_t i = quic_sent_find (sent, range.first); i < sent->count; i++) {
			QuicSentPacket *packet = quic_sent_at (sent, i);
			if (packet->number > range.last) break;

			if (packet->state == QUIC_SENT_STATE_SKIPPED) retval = 1;

			else if (packet->state != QUIC_SENT_STATE_ACKNOWLEDGED) {
				const bool known = (packet->generation == recovery->generation);

				if (packet->state == QUIC_SENT_STATE_SENT) {
					if (known) quic_congestion_acknowledged (&recovery->congestion, packet->size, packet->time);
					if (packet->eliciting) sent->waiting -= 1;
				}

				quic_sent_change (sent, packet, QUIC_SENT_STATE_ACKNOWLEDGED);

				any = true;
				eliciting = eliciting || packet->eliciting;
				if (packet->marked && (packet->moves == recovery->moves)) sent->ack_marked += 1;
				if (known && (packet->time > sent->ack_time)) sent->ack_time = packet->time;
				if (known && (packet->number == ack->largest)) {
					largest = true;
					largest_time = packet->time;
				}

				if (packet->acknowledged > *heard) *heard = packet->acknowledged;
				quic_recovery_done (recovery, sent, packet, false);
			}
		}

		more = !quic_ack_next (&reader, &range);
	}

	if (any) {
		if (largest && eliciting) quic_rtt_sample (&recovery->rtt, now - largest_time, delay, now);

		quic_recovery_detect (recovery, sent, now);
	}

	return retval;

}

#pragma endregion
