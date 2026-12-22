#ifndef _CERVER_BENCH_THROUGHPUT_H_
#define _CERVER_BENCH_THROUGHPUT_H_

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <cerver/types/types.h>

// the MB/s of a method over some bytes, for the benchmarks that measure it with inputs of many sizes

#define THROUGHPUT_BYTES_PER_MEGABYTE		(1024.0 * 1024.0)
#define THROUGHPUT_NANOSECONDS_PER_SECOND	1e9

// a run takes at least this time, so the clock and the first calls do not count
#define THROUGHPUT_RUN_SECONDS				0.05

// the best of some runs is the one that the rest of the system disturbed the least
#define THROUGHPUT_RUNS						3

#define THROUGHPUT_ROUNDS_GROWTH			2

// the constants of xorshift64
#define THROUGHPUT_SEED						0x9E3779B97F4A7C15ULL
#define THROUGHPUT_FIRST_SHIFT				13
#define THROUGHPUT_SECOND_SHIFT				7
#define THROUGHPUT_THIRD_SHIFT				17

static const size_t throughput_sizes[] = { 16, 64, 256, 1024, 16384, 1048576 };

#define THROUGHPUT_SIZES		(sizeof (throughput_sizes) / sizeof (throughput_sizes[0]))
#define THROUGHPUT_SIZE_MAX		1048576

typedef void (*ThroughputWork) (void *data);

static double throughput_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) now.tv_sec + ((double) now.tv_nsec / THROUGHPUT_NANOSECONDS_PER_SECOND);

}

static void *throughput_allocate (const size_t size) {

	void *buffer = malloc (size);
	if (!buffer) {
		(void) fprintf (stderr, "failed to allocate %zu bytes\n", size);
		exit (EXIT_FAILURE);
	}

	return buffer;

}

// the same bytes in every run, without a pattern that a branch predictor learns
static void throughput_fill (u8 *data, const size_t size) {

	u64 state = THROUGHPUT_SEED;

	for (size_t i = 0; i < size; i++) {
		state ^= state << THROUGHPUT_FIRST_SHIFT;
		state ^= state >> THROUGHPUT_SECOND_SHIFT;
		state ^= state << THROUGHPUT_THIRD_SHIFT;

		data[i] = (u8) state;
	}

}

static double throughput_run (const ThroughputWork work, void *data, const u64 rounds) {

	const double start = throughput_now ();
	for (u64 i = 0; i < rounds; i++) work (data);

	return throughput_now () - start;

}

// the MB/s of a work that takes size bytes in each call
static double throughput_measure (const ThroughputWork work, void *data, const size_t size) {

	u64 rounds = 1;
	double best = throughput_run (work, data, rounds);
	while (best < THROUGHPUT_RUN_SECONDS) {
		rounds *= THROUGHPUT_ROUNDS_GROWTH;
		best = throughput_run (work, data, rounds);
	}

	for (unsigned int i = 1; i < THROUGHPUT_RUNS; i++) {
		const double elapsed = throughput_run (work, data, rounds);
		if (elapsed < best) best = elapsed;
	}

	return (((double) rounds * (double) size) / THROUGHPUT_BYTES_PER_MEGABYTE) / best;

}

static void throughput_print (const char *name, const char *kernel, const size_t size, const double rate) {

	(void) printf ("%-18s %-14s %8zu bytes: %10.2f MB/s\n", name, kernel, size, rate);

}

#endif
