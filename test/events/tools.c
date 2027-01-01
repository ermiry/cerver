#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/filter.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/events/events.h>

#include "cerver/events/internal.h"

#include "../handler.h"
#include "../test.h"
#include "events.h"

// what is not a test: the binary runs one of these instead of its tests when CERVER_TEST_EVENTS_TOOL names it
//   precise     how late the precise clocks of a loop expire, with 1, 100 and 1000 of them at 60 for each second;
//               with CERVER_TEST_EVENTS_PORT the loop is the first one of a web cerver in that port, that another
//               process loads meanwhile, with the clocks of CERVER_TEST_EVENTS_CLOCKS; CERVER_TEST_EVENTS_SECONDS
//               is how long each round lasts
//   reuseport   whether the kernel gives each datagram to the socket that a byte of it names
//               (SO_ATTACH_REUSEPORT_CBPF), with the rule of QUIC: the byte after the first one of a short packet,
//               the sixth one after it of a long packet

#define TOOLS_VARIABLE						"CERVER_TEST_EVENTS_TOOL"
#define TOOLS_PRECISE						"precise"
#define TOOLS_REUSEPORT						"reuseport"

#define TOOLS_PORT_VARIABLE					"CERVER_TEST_EVENTS_PORT"
#define TOOLS_SECONDS_VARIABLE				"CERVER_TEST_EVENTS_SECONDS"
#define TOOLS_CLOCKS_VARIABLE				"CERVER_TEST_EVENTS_CLOCKS"
#define TOOLS_NUMBER_BASE					10

#pragma region precise

#define DELAY_NANOSECONDS_PER_SECOND		1000000000ULL
#define DELAY_NANOSECONDS_PER_MICROSECOND	1000ULL

// the steps of each second, and the seconds of each round without the variable
#define DELAY_RATE							60ULL
#define DELAY_PERIOD						(DELAY_NANOSECONDS_PER_SECOND / DELAY_RATE)
#define DELAY_SECONDS						5ULL

#define DELAY_CLOCKS_MOST					1000
#define DELAY_ROUNDS						3

// the clocks of the round of a cerver without CERVER_TEST_EVENTS_CLOCKS
#define DELAY_CLOCKS						100

// the delays are counted by their microseconds, the last place is of all the ones past it
#define DELAY_BUCKETS						(1u << 16)

#define DELAY_WAIT							1000

#define DELAY_PERCENT						100ULL
#define DELAY_HALF							50ULL
#define DELAY_MOST							99ULL

#define DELAY_CERVER_NAME					"delay-cerver"

static const unsigned int delay_rounds[DELAY_ROUNDS] = { 1, 100, DELAY_CLOCKS_MOST };

typedef struct DelayRound {

	EventSource source;

	EventLoop *loop;

	EventPrecise clocks[DELAY_CLOCKS_MOST];
	unsigned int n_clocks;

	// how many delays had each count of microseconds
	u32 buckets[DELAY_BUCKETS];
	u64 samples;
	u64 worst;

	u64 end;

	// the round ended: no clock is armed; atomic
	bool done;

} DelayRound;

static DelayRound delay_round;

// each one goes on at its own rate, from its deadline and not from when it was told: a late step does not move
// the ones after it
static void delay_expired (EventPrecise *precise, const u64 now) {

	DelayRound *round = (DelayRound *) precise->owner;

	const u64 late = (now - precise->deadline) / DELAY_NANOSECONDS_PER_MICROSECOND;

	round->buckets[(late < DELAY_BUCKETS) ? late : (DELAY_BUCKETS - 1)] += 1;
	round->samples += 1;
	if (late > round->worst) round->worst = late;

	if (now < round->end) (void) event_loop_precise_set (round->loop, precise, precise->deadline + DELAY_PERIOD);

	else if (!event_loop_precise_armed (round->loop)) __atomic_store_n (&round->done, true, __ATOMIC_SEQ_CST);

}

// the clocks of a round start out of phase, so their steps do not fall together
static void delay_arm (DelayRound *round, const u64 seconds) {

	const u64 now = event_clock_nanoseconds ();

	round->end = now + (seconds * DELAY_NANOSECONDS_PER_SECOND);

	for (unsigned int idx = 0; idx < round->n_clocks; idx++) {
		EventPrecise *precise = &round->clocks[idx];

		precise->owner = round;
		precise->expired = delay_expired;

		(void) event_loop_precise_set (
			round->loop, precise, now + DELAY_PERIOD + ((DELAY_PERIOD * idx) / round->n_clocks)
		);
	}

}

// the delay that this part of the samples did not pass, in microseconds
static u64 delay_percentile (const DelayRound *round, const u64 percent) {

	const u64 target = (round->samples * percent) / DELAY_PERCENT;

	u64 seen = 0;
	u64 bucket = 0;
	while ((bucket < (DELAY_BUCKETS - 1)) && ((seen + round->buckets[bucket]) < target)) {
		seen += round->buckets[bucket];

		bucket += 1;
	}

	return bucket;

}

static void delay_report (const DelayRound *round) {

	(void) printf (
		"%u clocks: %llu samples - p50 %llu us - p99 %llu us - worst %llu us\n",
		round->n_clocks, (unsigned long long) round->samples,
		(unsigned long long) delay_percentile (round, DELAY_HALF),
		(unsigned long long) delay_percentile (round, DELAY_MOST),
		(unsigned long long) round->worst
	);

}

static void delay_round_init (DelayRound *round, EventLoop *loop, const unsigned int n_clocks) {

	(void) memset (round, 0, sizeof (DelayRound));

	round->loop = loop;
	round->n_clocks = n_clocks;

}

static u64 delay_seconds (void) {

	const char *seconds = getenv (TOOLS_SECONDS_VARIABLE);
	const u64 value = seconds ? strtoull (seconds, NULL, TOOLS_NUMBER_BASE) : 0;

	return value ? value : DELAY_SECONDS;

}

// a loop alone, that has nothing else to do, in this thread
static int delay_alone (void) {

	int retval = 1;

	EventLoop *loop = event_loop_create_alone (test_events_backend ());
	if (loop) {
		(void) printf ("The delay of the precise clocks of a loop alone (%s)\n", loop->backend->name);

		for (unsigned int idx = 0; idx < DELAY_ROUNDS; idx++) {
			DelayRound *round = &delay_round;

			delay_round_init (round, loop, delay_rounds[idx]);
			delay_arm (round, delay_seconds ());

			while (!__atomic_load_n (&round->done, __ATOMIC_SEQ_CST)) (void) event_loop_step (loop, DELAY_WAIT);

			delay_report (round);
		}

		event_loop_delete (loop);

		retval = 0;
	}

	return retval;

}

// in the thread of the loop of the cerver: the round starts
static void delay_source_given (EventSource *source) {

	DelayRound *round = (DelayRound *) source;

	if (!source->attached) event_loop_source_attach (source);

	delay_arm (round, delay_seconds ());

}

static void delay_source_stopped (EventSource *source) {

	DelayRound *round = (DelayRound *) source;

	for (unsigned int idx = 0; idx < round->n_clocks; idx++) event_loop_precise_clear (round->loop, &round->clocks[idx]);

	event_loop_source_remove (source);

}

static const EventSourceMethods delay_source_methods = {
	.completed = NULL,
	.expired = NULL,
	.given = delay_source_given,
	.stopped = delay_source_stopped
};

static void *delay_cerver_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static void delay_sleep (void) {

	const struct timespec interval = { 0, DELAY_NANOSECONDS_PER_SECOND / DELAY_RATE };

	(void) nanosleep (&interval, NULL);

}

// the clocks of the round of a cerver: its source stays in its loop until the cerver ends, so each process
// runs one round
static unsigned int delay_clocks (void) {

	const char *clocks = getenv (TOOLS_CLOCKS_VARIABLE);
	const unsigned long value = clocks ? strtoul (clocks, NULL, TOOLS_NUMBER_BASE) : 0;

	return (value && (value <= DELAY_CLOCKS_MOST)) ? (unsigned int) value : DELAY_CLOCKS;

}

// the first loop of a web cerver, that serves what another process asks meanwhile
static int delay_cerver (const u16 port) {

	int retval = 1;

	pthread_t thread;

	Cerver *cerver = cerver_create_web (DELAY_CERVER_NAME, port, CERVER_DEFAULT_CONNECTION_QUEUE);
	if (cerver) {
		cerver_set_events_backend (cerver, test_events_backend ());

		if (test_io_threads ()) cerver_set_io_threads (cerver, test_io_threads ());

		if (!pthread_create (&thread, NULL, delay_cerver_thread, cerver)) {
			while (!event_loop_group_loops (cerver) && cerver_is_running (cerver)) delay_sleep ();

			EventLoop *loop = event_loop_group_loop (cerver, 0);

			(void) printf (
				"The delay of the precise clocks of the first loop of a web cerver in port %u (%s)\n",
				(unsigned int) port, loop ? loop->backend->name : "no loop"
			);

			DelayRound *round = &delay_round;

			delay_round_init (round, loop, delay_clocks ());

			event_source_init (&round->source, &delay_source_methods);

			if (loop && !event_loop_source_add (loop, &round->source)) {
				event_loop_source_give (&round->source);

				while (!__atomic_load_n (&round->done, __ATOMIC_SEQ_CST)) delay_sleep ();

				delay_report (round);

				retval = 0;
			}

			(void) cerver_shutdown (cerver);
			(void) pthread_join (thread, NULL);
		}

		(void) cerver_teardown (cerver);
	}

	return retval;

}

static int tools_precise (void) {

	const char *port = getenv (TOOLS_PORT_VARIABLE);

	return (port && port[0]) ? delay_cerver ((u16) strtoul (port, NULL, TOOLS_NUMBER_BASE)) : delay_alone ();

}

#pragma endregion

#pragma region reuseport

#ifndef SO_ATTACH_REUSEPORT_CBPF
	#define SO_ATTACH_REUSEPORT_CBPF		51
#endif

#define REUSEPORT_SOCKETS					4u

// a short packet and a long one for each socket
#define REUSEPORT_KINDS						2u
#define REUSEPORT_PACKETS					(REUSEPORT_KINDS * REUSEPORT_SOCKETS)
#define REUSEPORT_PORT						7497

#define REUSEPORT_PACKET_SIZE				16

// the first byte of a long packet of QUIC has this bit, and where the byte that names the loop is in each one
#define REUSEPORT_LONG						0x80
#define REUSEPORT_SHORT_POSITION			1
#define REUSEPORT_LONG_POSITION				6

// where the datagram starts in what the filter sees: at its bytes, or after the header of UDP
#define REUSEPORT_BASES						2
#define REUSEPORT_HEADER_SIZE				8

#define REUSEPORT_WAIT_MICROSECONDS			200000

static const unsigned int reuseport_bases[REUSEPORT_BASES] = { 0, REUSEPORT_HEADER_SIZE };

static const char *reuseport_loopback = { "127.0.0.1" };

// the socket of the position that the byte names: the byte after the first of a short packet, the sixth after
// it of a long one, modulo the sockets
static int reuseport_attach (const int fd, const unsigned int base) {

	struct sock_filter code[] = {
		BPF_STMT (BPF_LD | BPF_B | BPF_ABS, base),
		BPF_JUMP (BPF_JMP | BPF_JSET | BPF_K, REUSEPORT_LONG, 0, 2),
		BPF_STMT (BPF_LD | BPF_B | BPF_ABS, base + REUSEPORT_LONG_POSITION),
		BPF_JUMP (BPF_JMP | BPF_JA, 1, 0, 0),
		BPF_STMT (BPF_LD | BPF_B | BPF_ABS, base + REUSEPORT_SHORT_POSITION),
		BPF_STMT (BPF_ALU | BPF_MOD | BPF_K, REUSEPORT_SOCKETS),
		BPF_STMT (BPF_RET | BPF_A, 0)
	};

	struct sock_fprog program;
	(void) memset (&program, 0, sizeof (struct sock_fprog));
	program.len = (unsigned short) (sizeof (code) / sizeof (code[0]));
	program.filter = code;

	return setsockopt (fd, SOL_SOCKET, SO_ATTACH_REUSEPORT_CBPF, &program, sizeof (program));

}

static int reuseport_socket (const struct sockaddr_in *address) {

	int fd = socket (AF_INET, SOCK_DGRAM, 0);

	const int enable = 1;
	const struct timeval timeout = { 0, REUSEPORT_WAIT_MICROSECONDS };

	if (
		(fd > -1)
		&& (
			setsockopt (fd, SOL_SOCKET, SO_REUSEPORT, &enable, sizeof (enable))
			|| setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout))
			|| bind (fd, (const struct sockaddr *) address, sizeof (struct sockaddr_in))
		)
	) {
		(void) close (fd);
		fd = -1;
	}

	return fd;

}

// returns the position of the socket that got the datagram, -1 when none of them did
static int reuseport_receiver (const int *fds) {

	int receiver = -1;

	u8 packet[REUSEPORT_PACKET_SIZE];

	for (unsigned int idx = 0; (idx < REUSEPORT_SOCKETS) && (receiver < 0); idx++) {
		if (recv (fds[idx], packet, sizeof (packet), MSG_DONTWAIT) > 0) receiver = (int) idx;
	}

	// it may still be on its way: one wait in the socket that should get it is enough
	return receiver;

}

// sends a packet of each kind for each socket and counts the ones that the right socket got
static unsigned int reuseport_round (const int *fds, const int sender, const struct sockaddr_in *address) {

	unsigned int right = 0;

	for (unsigned int kind = 0; kind < REUSEPORT_KINDS; kind++) {
		for (unsigned int idx = 0; idx < REUSEPORT_SOCKETS; idx++) {
			u8 packet[REUSEPORT_PACKET_SIZE] = { 0 };

			packet[0] = kind ? REUSEPORT_LONG : 0;
			packet[kind ? REUSEPORT_LONG_POSITION : REUSEPORT_SHORT_POSITION] = (u8) idx;

			(void) sendto (
				sender, packet, sizeof (packet), 0, (const struct sockaddr *) address, sizeof (struct sockaddr_in)
			);

			// the socket that should get it waits for it, then the others are looked at
			u8 received[REUSEPORT_PACKET_SIZE];
			int receiver = (recv (fds[idx], received, sizeof (received), 0) > 0) ? (int) idx : reuseport_receiver (fds);

			if (receiver == (int) idx) right += 1;

			else {
				(void) printf (
					"a %s packet for socket %u went to socket %d\n", kind ? "long" : "short", idx, receiver
				);
			}
		}
	}

	return right;

}

static int tools_reuseport (void) {

	int retval = 1;

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (REUSEPORT_PORT);
	(void) inet_pton (AF_INET, reuseport_loopback, &address.sin_addr);

	for (unsigned int base = 0; base < REUSEPORT_BASES; base++) {
		int fds[REUSEPORT_SOCKETS];
		bool opened = true;

		for (unsigned int idx = 0; idx < REUSEPORT_SOCKETS; idx++) {
			fds[idx] = reuseport_socket (&address);

			if (fds[idx] < 0) opened = false;
		}

		const int sender = socket (AF_INET, SOCK_DGRAM, 0);

		if (!opened || (sender < 0)) {
			(void) printf ("the sockets could not be opened - errno %d\n", errno);
		}

		else if (reuseport_attach (fds[0], reuseport_bases[base])) {
			(void) printf ("the filter could not be attached - errno %d (%s)\n", errno, strerror (errno));
		}

		else {
			const unsigned int right = reuseport_round (fds, sender, &address);

			(void) printf (
				"the datagram starts at %u in what the filter sees: %u of %u packets went to their socket\n",
				reuseport_bases[base], right, REUSEPORT_PACKETS
			);

			if (right == REUSEPORT_PACKETS) retval = 0;
		}

		if (sender > -1) (void) close (sender);

		for (unsigned int idx = 0; idx < REUSEPORT_SOCKETS; idx++) {
			if (fds[idx] > -1) (void) close (fds[idx]);
		}
	}

	(void) printf ("%s\n", retval ? "the filter does NOT choose the socket" : "the filter chooses the socket");

	return retval;

}

#pragma endregion

bool events_tools_run (int *result) {

	bool ran = true;

	const char *tool = getenv (TOOLS_VARIABLE);

	if (tool && !strcmp (tool, TOOLS_PRECISE)) *result = tools_precise ();
	else if (tool && !strcmp (tool, TOOLS_REUSEPORT)) *result = tools_reuseport ();
	else ran = false;

	return ran;

}
