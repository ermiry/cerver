#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"

// a loss leaves the window at half (RFC 9002 section 7.3.2)
#define QUIC_CONGESTION_REDUCTION		2

#define QUIC_CONGESTION_WINDOW_MIN		(QUIC_WINDOW_PACKETS_MIN * QUIC_DATAGRAM_SIZE_MIN)

// the window leaves in 4/5 of a round trip, and at most ten packets together (RFC 9002 section 7.7)
#define QUIC_CONGESTION_PACE_NUMERATOR		5
#define QUIC_CONGESTION_PACE_DENOMINATOR	4
#define QUIC_CONGESTION_PACE_MAX			(QUIC_WINDOW_PACKETS_INITIAL * QUIC_DATAGRAM_SIZE_MIN)
// after this time it is always full: a longer one would pass the integers
#define QUIC_CONGESTION_PACE_TIME_MAX		10000000

void quic_congestion_init (QuicCongestion *congestion) {

	(void) memset (congestion, 0, sizeof (QuicCongestion));

	congestion->window = QUIC_WINDOW_PACKETS_INITIAL * QUIC_DATAGRAM_SIZE_MIN;
	congestion->threshold = QUIC_WINDOW_MAX;
	congestion->pace = QUIC_CONGESTION_PACE_MAX;

}

void quic_congestion_pace (QuicCongestion *congestion, const u64 smoothed, const u64 now) {

	const u64 time = (now > congestion->pace_time) ? (now - congestion->pace_time) : 0;
	const u64 trip = smoothed ? smoothed : 1;

	const u64 bytes = (((time < QUIC_CONGESTION_PACE_TIME_MAX) ? time : QUIC_CONGESTION_PACE_TIME_MAX)
		* congestion->window * QUIC_CONGESTION_PACE_NUMERATOR) / (trip * QUIC_CONGESTION_PACE_DENOMINATOR);

	// less than a byte is not lost: the time stays
	if (bytes || (congestion->pace == QUIC_CONGESTION_PACE_MAX)) {
		congestion->pace += bytes;
		if (congestion->pace > QUIC_CONGESTION_PACE_MAX) congestion->pace = QUIC_CONGESTION_PACE_MAX;
		congestion->pace_time = now;
	}

}

bool quic_congestion_is_paced (const QuicCongestion *congestion) {

	return congestion->pace >= QUIC_DATAGRAM_SIZE_MIN;

}

u64 quic_congestion_pace_end (const QuicCongestion *congestion, const u64 smoothed) {

	const u64 missing = (congestion->pace < QUIC_DATAGRAM_SIZE_MIN) ? (QUIC_DATAGRAM_SIZE_MIN - congestion->pace) : 0;
	const u64 rate = congestion->window * QUIC_CONGESTION_PACE_NUMERATOR;

	// up, so the bytes are there when the time comes
	return congestion->pace_time + ((missing * smoothed * QUIC_CONGESTION_PACE_DENOMINATOR) / rate) + 1;

}

bool quic_congestion_has_room (const QuicCongestion *congestion) {

	return (congestion->in_flight + QUIC_DATAGRAM_SIZE_MIN) <= congestion->window;

}

void quic_congestion_sent (QuicCongestion *congestion, const size_t size) {

	congestion->in_flight += size;
	congestion->pace -= (size < congestion->pace) ? size : congestion->pace;

	if (!quic_congestion_has_room (congestion)) congestion->full = true;

}

void quic_congestion_removed (QuicCongestion *congestion, const size_t size) {

	congestion->in_flight -= size;

}

void quic_congestion_acknowledged (QuicCongestion *congestion, const size_t size, const u64 time) {

	congestion->in_flight -= size;

	const bool recovering = congestion->recovering && (time <= congestion->recovery_time);

	if (congestion->full && !recovering) {
		if (congestion->window < congestion->threshold) congestion->window += size;

		// one packet more for each window that was acknowledged
		else {
			congestion->credit += size;
			if (congestion->credit >= congestion->window) {
				congestion->credit -= congestion->window;
				congestion->window += QUIC_DATAGRAM_SIZE_MIN;
			}
		}

		if (congestion->window > QUIC_WINDOW_MAX) congestion->window = QUIC_WINDOW_MAX;
	}

}

void quic_congestion_event (QuicCongestion *congestion, const u64 time, const u64 now) {

	// the losses of a round trip count once
	if (!congestion->recovering || (time > congestion->recovery_time)) {
		congestion->recovering = true;
		congestion->recovery_time = now;

		congestion->window /= QUIC_CONGESTION_REDUCTION;
		if (congestion->window < QUIC_CONGESTION_WINDOW_MIN) congestion->window = QUIC_CONGESTION_WINDOW_MIN;

		congestion->threshold = congestion->window;
		congestion->credit = 0;
	}

}

void quic_congestion_collapse (QuicCongestion *congestion) {

	congestion->window = QUIC_CONGESTION_WINDOW_MIN;
	congestion->credit = 0;
	congestion->recovering = false;

}
