#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"

#define RECOVERY_TEST_SIZE				1200
#define RECOVERY_TEST_RANGES_SIZE		64
#define RECOVERY_TEST_MILLISECOND		1000

typedef struct Recovery {

	QuicRecovery recovery;
	QuicSent sent;

	unsigned int acknowledged;
	unsigned int lost;
	// a bit for each number of the last frames that were lost
	u64 lost_numbers;

} Recovery;

static void recovery_done (void *owner, const QuicLevel level, const QuicSentFrame *frame, const bool lost) {

	Recovery *test = (Recovery *) owner;

	test_check_int_eq (level, QUIC_LEVEL_APPLICATION, NULL);

	if (lost) {
		test->lost += 1;
		test->lost_numbers |= ((u64) 1) << (frame->offset % 64);
	}

	else test->acknowledged += 1;

}

static void recovery_start (Recovery *test) {

	(void) memset (test, 0, sizeof (Recovery));
	quic_recovery_init (&test->recovery, recovery_done, test);
	quic_sent_init (&test->sent, QUIC_LEVEL_APPLICATION);

}

static void recovery_add (Recovery *test, const u64 number, const u64 time, const QuicSentState state) {

	QuicSentPacket packet;
	(void) memset (&packet, 0, sizeof (QuicSentPacket));
	packet.number = number;
	packet.time = time;
	packet.state = state;
	packet.generation = test->recovery.generation;
	if (state == QUIC_SENT_STATE_SENT) {
		packet.size = RECOVERY_TEST_SIZE;
		packet.eliciting = true;
		packet.acknowledged = number * 2;
		packet.n_frames = 1;
		packet.frames[0].type = QUIC_FRAME_TYPE_STREAM;
		packet.frames[0].offset = number;
	}

	test_check_unsigned_eq (quic_sent_reserve (&test->sent, 1), 0, NULL);
	quic_sent_add (&test->sent, &test->recovery, &packet);

}

static u8 recovery_ack (Recovery *test, const u64 first, const u64 last, const u64 now) {

	QuicAckFrame ack;
	(void) memset (&ack, 0, sizeof (QuicAckFrame));
	ack.largest = last;
	ack.first = last - first;

	u64 heard = 0;
	return quic_recovery_ack (&test->recovery, &test->sent, &ack, 0, now, &heard);

}

static void recovery_check (const u64 value, const u64 expected) {

	test_check_true (value == expected);

}

// the numbers were done by hand with RFC 9002 sections 5 and 6.2
static void test_recovery_rtt (void) {

	QuicRtt rtt;
	quic_rtt_init (&rtt);
	recovery_check (quic_rtt_timeout (&rtt, 0), 333000 + (4 * 166500));

	quic_rtt_sample (&rtt, 100000, 40000, 7);
	recovery_check (rtt.smoothed, 100000);
	recovery_check (rtt.variation, 50000);
	recovery_check (rtt.min, 100000);
	recovery_check (rtt.first_time, 7);
	recovery_check (quic_rtt_timeout (&rtt, 25000), 325000);

	quic_rtt_sample (&rtt, 120000, 10000, 8);
	recovery_check (rtt.variation, 40000);
	recovery_check (rtt.smoothed, 101250);
	recovery_check (rtt.first_time, 7);

	// a delay that leaves less than the smallest one is not believed
	quic_rtt_sample (&rtt, 109250, 10000, 9);
	recovery_check (rtt.variation, 32000);
	recovery_check (rtt.smoothed, 102250);

	quic_rtt_sample (&rtt, 80000, 0, 10);
	recovery_check (rtt.min, 80000);
	recovery_check (rtt.latest, 80000);

	// the margin is never less than the precision of the timers
	quic_rtt_init (&rtt);
	quic_rtt_sample (&rtt, 100, 0, 1);
	recovery_check (quic_rtt_timeout (&rtt, 0), 1100);

}

// ten packets leave together, and after them a window for each 4/5 of a round trip
static void test_recovery_pace (void) {

	const u64 trip = 100000;
	const u64 start = 50000000;

	QuicCongestion congestion;
	quic_congestion_init (&congestion);
	congestion.window = 100 * QUIC_DATAGRAM_SIZE_MIN;
	quic_congestion_pace (&congestion, trip, start);

	unsigned int together = 0;
	while (quic_congestion_is_paced (&congestion) && (together < 1000)) {
		quic_congestion_sent (&congestion, QUIC_DATAGRAM_SIZE_MIN);
		together += 1;
	}
	test_check_unsigned_eq (together, QUIC_WINDOW_PACKETS_INITIAL, NULL);

	// at the time that it says there is one more packet, and not much before it
	const u64 end = quic_congestion_pace_end (&congestion, trip);
	test_check_true ((end > start) && (end <= (start + 1000)));
	QuicCongestion early = congestion;
	quic_congestion_pace (&early, trip, end - 10);
	test_check_false (quic_congestion_is_paced (&early));

	unsigned int count = 0;
	u64 now = start;
	while (now < (start + trip)) {
		now = quic_congestion_pace_end (&congestion, trip);
		quic_congestion_pace (&congestion, trip, now);
		test_check_true (quic_congestion_is_paced (&congestion));
		quic_congestion_sent (&congestion, QUIC_DATAGRAM_SIZE_MIN);
		count += 1;
	}
	test_check_true ((count >= 122) && (count <= 126));

	// looking at the clock many times does not lose what is less than a byte
	congestion.window = 2 * QUIC_DATAGRAM_SIZE_MIN;
	congestion.pace = 0;
	for (u64 i = 1; i <= 90000; i++) quic_congestion_pace (&congestion, trip * 2, now + i);
	test_check_true (congestion.pace > (QUIC_DATAGRAM_SIZE_MIN / 2));

	// a long silence is not more than ten packets
	quic_congestion_pace (&congestion, trip, now + (u64) 3600000000);
	test_check_true (congestion.pace == (QUIC_WINDOW_PACKETS_INITIAL * QUIC_DATAGRAM_SIZE_MIN));

}

static void test_recovery_window (void) {

	QuicCongestion congestion;
	quic_congestion_init (&congestion);
	recovery_check (congestion.window, 12000);

	// it only grows when it is what limits
	quic_congestion_sent (&congestion, 1200);
	quic_congestion_acknowledged (&congestion, 1200, 1);
	recovery_check (congestion.window, 12000);
	recovery_check (congestion.in_flight, 0);

	for (unsigned int i = 0; i < 10; i++) {
		test_check_true (quic_congestion_has_room (&congestion));
		quic_congestion_sent (&congestion, 1200);
	}
	test_check_false (quic_congestion_has_room (&congestion));

	quic_congestion_acknowledged (&congestion, 1200, 1);
	recovery_check (congestion.window, 13200);

	// a loss leaves half of it, once for each round trip
	quic_congestion_removed (&congestion, 1200);
	quic_congestion_event (&congestion, 5, 10);
	recovery_check (congestion.window, 6600);
	quic_congestion_event (&congestion, 10, 12);
	recovery_check (congestion.window, 6600);

	// a packet of before the recovery does not make it grow, one of after it adds one packet for each window
	quic_congestion_acknowledged (&congestion, 1200, 10);
	recovery_check (congestion.window, 6600);
	for (unsigned int i = 0; i < 5; i++) quic_congestion_acknowledged (&congestion, 1200, 11);
	recovery_check (congestion.window, 6600);
	quic_congestion_acknowledged (&congestion, 1200, 11);
	recovery_check (congestion.window, 7800);
	recovery_check (congestion.credit, 600);

	quic_congestion_event (&congestion, 11, 20);
	recovery_check (congestion.window, 3900);
	quic_congestion_event (&congestion, 21, 30);
	recovery_check (congestion.window, 2400);

	quic_congestion_init (&congestion);
	quic_congestion_collapse (&congestion);
	recovery_check (congestion.window, 2400);

	congestion.window = QUIC_WINDOW_MAX;
	congestion.threshold = QUIC_WINDOW_MAX + 1;
	congestion.full = true;
	congestion.in_flight = 1200;
	quic_congestion_acknowledged (&congestion, 1200, 1);
	recovery_check (congestion.window, QUIC_WINDOW_MAX);

}

// three packets after it tell a loss, two do not
static void test_recovery_packets (void) {

	Recovery test;
	recovery_start (&test);

	for (u64 i = 0; i < 6; i++) recovery_add (&test, i, 1000 + i, QUIC_SENT_STATE_SENT);
	recovery_check (test.recovery.congestion.in_flight, 6 * RECOVERY_TEST_SIZE);

	test_check_unsigned_eq (recovery_ack (&test, 2, 2, 51000), 0, NULL);
	test_check_unsigned_eq (test.lost, 0, NULL);
	recovery_check (test.sent.loss_time, 1000 + ((50000 - 2) * 9 / 8));

	test_check_unsigned_eq (recovery_ack (&test, 3, 3, 51001), 0, NULL);
	recovery_check (test.lost_numbers, 1);
	test_check_unsigned_eq (recovery_ack (&test, 4, 4, 51002), 0, NULL);
	recovery_check (test.lost_numbers, 3);
	recovery_check (test.recovery.congestion.in_flight, RECOVERY_TEST_SIZE);
	recovery_check (test.recovery.congestion.window, 6000);
	recovery_check (test.sent.waiting, 1);
	recovery_check (test.sent.loss_time, QUIC_TIME_NEVER);

	// one of them was only late: what it carried is there, and nothing counts twice
	test_check_unsigned_eq (recovery_ack (&test, 0, 0, 51003), 0, NULL);
	test_check_unsigned_eq (recovery_ack (&test, 0, 0, 51004), 0, NULL);
	test_check_unsigned_eq (test.acknowledged, 4, NULL);
	recovery_check (test.recovery.congestion.in_flight, RECOVERY_TEST_SIZE);

	quic_sent_end (&test.sent, &test.recovery);
	recovery_check (test.recovery.congestion.in_flight, 0);

}

// a packet is lost when 9/8 of a round trip passed
static void test_recovery_time (void) {

	Recovery test;
	recovery_start (&test);

	recovery_add (&test, 0, 1000, QUIC_SENT_STATE_SENT);
	recovery_add (&test, 1, 1000, QUIC_SENT_STATE_SENT);
	test_check_unsigned_eq (recovery_ack (&test, 1, 1, 81000), 0, NULL);
	recovery_check (test.sent.loss_time, 91000);

	quic_recovery_detect (&test.recovery, &test.sent, 90999);
	test_check_unsigned_eq (test.lost, 0, NULL);
	quic_recovery_detect (&test.recovery, &test.sent, 91000);
	test_check_unsigned_eq (test.lost, 1, NULL);

	// it is forgotten after some time
	test_check_unsigned_eq ((unsigned int) test.sent.count, 2, NULL);
	quic_recovery_detect (&test.recovery, &test.sent, 91000 + (RECOVERY_TEST_MILLISECOND * RECOVERY_TEST_MILLISECOND));
	test_check_unsigned_eq ((unsigned int) test.sent.count, 0, NULL);

	quic_sent_end (&test.sent, &test.recovery);

}

// a number that was not sent is not a packet that came, and nobody can acknowledge it
static void test_recovery_skipped (void) {

	Recovery test;
	recovery_start (&test);

	recovery_add (&test, 0, 1000, QUIC_SENT_STATE_SENT);
	recovery_add (&test, 1, 1000, QUIC_SENT_STATE_SKIPPED);
	for (u64 i = 2; i < 5; i++) recovery_add (&test, i, 1000, QUIC_SENT_STATE_SENT);
	recovery_check (test.recovery.congestion.in_flight, 4 * RECOVERY_TEST_SIZE);

	test_check_unsigned_eq (recovery_ack (&test, 2, 3, 2000), 0, NULL);
	test_check_unsigned_eq (test.lost, 0, NULL);
	test_check_unsigned_eq (recovery_ack (&test, 4, 4, 2001), 0, NULL);
	recovery_check (test.lost_numbers, 1);

	test_check_unsigned_eq (recovery_ack (&test, 0, 4, 2002), 1, NULL);

	quic_sent_end (&test.sent, &test.recovery);

}

// everything was lost for more than three probe timeouts
static void test_recovery_persistent (void) {

	for (unsigned int middle = 0; middle < 2; middle++) {
		Recovery test;
		recovery_start (&test);

		recovery_add (&test, 0, 1000, QUIC_SENT_STATE_SENT);
		test_check_unsigned_eq (recovery_ack (&test, 0, 0, 101000), 0, NULL);

		// three times 325 milliseconds
		recovery_add (&test, 1, 200000, QUIC_SENT_STATE_SENT);
		recovery_add (&test, 2, 600000, QUIC_SENT_STATE_SENT);
		recovery_add (&test, 3, 1175001, QUIC_SENT_STATE_SENT);
		recovery_add (&test, 4, 1500000, QUIC_SENT_STATE_SENT);

		if (middle) test_check_unsigned_eq (recovery_ack (&test, 2, 2, 700000), 0, NULL);
		test_check_unsigned_eq (recovery_ack (&test, 4, 4, 1600000), 0, NULL);

		recovery_check (test.lost_numbers, middle ? 0x0a : 0x0e);
		if (middle) test_check_true (test.recovery.congestion.window > 2400);
		else recovery_check (test.recovery.congestion.window, 2400);

		quic_sent_end (&test.sent, &test.recovery);
	}

}

// the ring grows, turns around and has an end
static void test_recovery_ring (void) {

	Recovery test;
	recovery_start (&test);

	u64 number = 0;
	u64 answered = 0;
	for (unsigned int turn = 0; turn < 200; turn++) {
		for (unsigned int i = 0; i < 7; i++) {
			QuicSentPacket packet;
			(void) memset (&packet, 0, sizeof (QuicSentPacket));
			packet.number = number;
			packet.time = number;
			packet.state = QUIC_SENT_STATE_SENT;
			packet.eliciting = true;
			packet.size = 1;
			packet.generation = test.recovery.generation;
			test_check_unsigned_eq (quic_sent_reserve (&test.sent, 1), 0, NULL);
			quic_sent_add (&test.sent, &test.recovery, &packet);
			number += 1;
		}

		test_check_unsigned_eq (recovery_ack (&test, answered, answered + 5, number), 0, NULL);
		answered += 6;
		test_check_unsigned_eq ((unsigned int) test.sent.count, turn + 1, NULL);
		recovery_check (test.recovery.congestion.in_flight, turn + 1);
	}

	test_check_unsigned_eq ((unsigned int) test.sent.size, 256, NULL);
	test_check_unsigned_eq (quic_sent_reserve (&test.sent, QUIC_SENT_PACKETS_MAX), 1, NULL);
	test_check_unsigned_eq (quic_sent_reserve (&test.sent, QUIC_SENT_PACKETS_MAX - 200), 0, NULL);
	test_check_unsigned_eq (recovery_ack (&test, answered, number - 1, number), 0, NULL);
	test_check_unsigned_eq ((unsigned int) test.sent.count, 0, NULL);

	quic_sent_end (&test.sent, &test.recovery);

}

// what the peer already has of the ACKs of this side, and the backoff of the probes
static void test_recovery_heard (void) {

	Recovery test;
	recovery_start (&test);

	for (u64 i = 0; i < 4; i++) recovery_add (&test, i, 1000, QUIC_SENT_STATE_SENT);

	// 0, 1 and 3
	const u8 ranges[] = { 0, 1 };
	QuicAckFrame ack;
	(void) memset (&ack, 0, sizeof (QuicAckFrame));
	ack.largest = 3;
	ack.ranges = ranges;
	ack.ranges_length = sizeof (ranges);
	ack.count = 1;

	u64 heard = 0;
	test_check_unsigned_eq (quic_recovery_ack (&test.recovery, &test.sent, &ack, 0, 101000, &heard), 0, NULL);
	recovery_check (heard, 6);
	test_check_unsigned_eq (test.acknowledged, 3, NULL);
	recovery_check (test.sent.waiting, 1);

	recovery_check (quic_recovery_timeout (&test.recovery, QUIC_LEVEL_HANDSHAKE), 300000);
	recovery_check (quic_recovery_timeout (&test.recovery, QUIC_LEVEL_APPLICATION), 325000);
	test.recovery.probes = 2;
	recovery_check (quic_recovery_timeout (&test.recovery, QUIC_LEVEL_APPLICATION), 1300000);
	test.recovery.probes = 1000;
	recovery_check (quic_recovery_timeout (&test.recovery, QUIC_LEVEL_APPLICATION), 325000 * 256);

	quic_sent_end (&test.sent, &test.recovery);

}

// one packet that was lost does not keep all the ones after it, for as long as the peer says that it can wait
static void test_recovery_long (void) {

	Recovery test;
	recovery_start (&test);
	test.recovery.max_delay = 16383 * RECOVERY_TEST_MILLISECOND;

	recovery_add (&test, 0, 1000, QUIC_SENT_STATE_SENT);
	test_check_unsigned_eq (recovery_ack (&test, 0, 0, 2000), 0, NULL);

	recovery_add (&test, 1, 3000, QUIC_SENT_STATE_SENT);

	u64 now = 3000;
	for (u64 number = 2; number < (QUIC_SENT_PACKETS_MAX * 3); number++) {
		now += 10;
		if (!(number % 100)) recovery_add (&test, number, now, QUIC_SENT_STATE_SKIPPED);

		else {
			recovery_add (&test, number, now, QUIC_SENT_STATE_SENT);
			test_check_unsigned_eq (recovery_ack (&test, number, number, now + 1000), 0, NULL);
		}

		test_check_true (test.sent.count < 200);
	}

	test_check_unsigned_eq (test.lost, 1, NULL);
	recovery_check (test.recovery.congestion.in_flight, 0);

	// a skipped number that is remembered still tells a peer that lies
	const u64 last = ((QUIC_SENT_PACKETS_MAX * 3) / 100) * 100;
	test_check_unsigned_eq (recovery_ack (&test, last, last, now + 1000), 1, NULL);

	// the lost one only came late, and nothing waits for it anymore
	const unsigned int before = test.acknowledged;
	test_check_unsigned_eq (recovery_ack (&test, 1, 1, now + 1000), 0, NULL);
	test_check_unsigned_eq (test.acknowledged, before + 1, NULL);
	test_check_unsigned_eq ((unsigned int) test.sent.count, 0, NULL);

	quic_sent_end (&test.sent, &test.recovery);

}

// the packets that were acknowledged between two losses still count after they leave
static void test_recovery_separated (void) {

	Recovery test;
	recovery_start (&test);

	recovery_add (&test, 0, 1000, QUIC_SENT_STATE_SENT);
	test_check_unsigned_eq (recovery_ack (&test, 0, 0, 101000), 0, NULL);

	// the first loss is remembered longer than what a persistent congestion needs later
	test.recovery.max_delay = 16383 * RECOVERY_TEST_MILLISECOND;

	recovery_add (&test, 1, 200000, QUIC_SENT_STATE_SENT);
	for (u64 number = 2; number < 60; number++) recovery_add (&test, number, 201000, QUIC_SENT_STATE_SENT);
	test_check_unsigned_eq (recovery_ack (&test, 2, 59, 301000), 0, NULL);
	test_check_unsigned_eq (test.lost, 1, NULL);

	for (u64 number = 60; number < 120; number++) recovery_add (&test, number, 5000000, QUIC_SENT_STATE_SENT);
	test_check_unsigned_eq (recovery_ack (&test, 61, 119, 5100000), 0, NULL);
	test_check_unsigned_eq (test.lost, 2, NULL);
	test_check_unsigned_eq ((unsigned int) test.sent.count, 3, NULL);

	test.recovery.max_delay = 25 * RECOVERY_TEST_MILLISECOND;
	for (u64 number = 120; number < 124; number++) recovery_add (&test, number, 5200000, QUIC_SENT_STATE_SENT);
	test_check_unsigned_eq (recovery_ack (&test, 123, 123, 5300000), 0, NULL);
	test_check_unsigned_eq (test.lost, 3, NULL);
	test_check_true (test.recovery.congestion.window > 2400);

	quic_sent_end (&test.sent, &test.recovery);

}

// a whole window that is lost only leaves the newest ones
static void test_recovery_many_lost (void) {

	const u64 count = 8000;

	Recovery test;
	recovery_start (&test);

	for (u64 number = 0; number < count; number++) recovery_add (&test, number, 1000 + number, QUIC_SENT_STATE_SENT);
	test_check_unsigned_eq (recovery_ack (&test, count - 1, count - 1, 101000), 0, NULL);

	test_check_unsigned_eq (test.lost, (unsigned int) (count - QUIC_LOSS_PACKETS), NULL);
	test_check_true (test.sent.count <= (QUIC_SENT_LOST_MAX + QUIC_LOSS_PACKETS + 1));
	recovery_check (test.sent.waiting, QUIC_LOSS_PACKETS - 1);
	recovery_check (test.recovery.congestion.in_flight, (QUIC_LOSS_PACKETS - 1) * RECOVERY_TEST_SIZE);

	quic_sent_end (&test.sent, &test.recovery);

}

void quic_tests_recovery (void) {

	(void) printf ("Testing QUIC recovery...\n");

	test_run (test_recovery_rtt);
	test_run (test_recovery_window);
	test_run (test_recovery_pace);
	test_run (test_recovery_packets);
	test_run (test_recovery_time);
	test_run (test_recovery_skipped);
	test_run (test_recovery_persistent);
	test_run (test_recovery_ring);
	test_run (test_recovery_long);
	test_run (test_recovery_separated);
	test_run (test_recovery_many_lost);
	test_run (test_recovery_heard);

}
