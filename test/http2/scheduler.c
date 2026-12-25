#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/priority.h>
#include <cerver/http/http2/scheduler.h>

#include "../test.h"
#include "http2.h"

#define SCHEDULER_TEST_ENTRIES				24
#define SCHEDULER_TEST_STEPS				200000
#define SCHEDULER_TEST_SEED					98

// the operations of the comparison with the model
#define SCHEDULER_TEST_OPERATIONS			8
#define SCHEDULER_TEST_ADD					0
#define SCHEDULER_TEST_REMOVE				1
#define SCHEDULER_TEST_UPDATE				2

static void scheduler_test_entry (
	Http2ScheduleEntry *entry, const u32 stream_id, const u8 urgency, const bool incremental
) {

	(void) memset (entry, 0, sizeof (Http2ScheduleEntry));
	entry->stream_id = stream_id;
	entry->priority.urgency = urgency;
	entry->priority.incremental = incremental;

}

// takes the next turns, that must be of these streams
static void scheduler_test_turns (Http2Scheduler *scheduler, const u32 *expected, const size_t n_expected) {

	for (size_t index = 0; index < n_expected; index++) {
		Http2ScheduleEntry *entry = http2_scheduler_next (scheduler);
		test_check_ptr (entry);
		test_check_unsigned_eq (entry->stream_id, expected[index], NULL);

		http2_scheduler_served (scheduler, entry);
	}

}

static void test_scheduler_empty (void) {

	Http2Scheduler scheduler;
	http2_scheduler_init (&scheduler);
	test_check_null_ptr (http2_scheduler_next (&scheduler));

	Http2ScheduleEntry entry;
	scheduler_test_entry (&entry, 1, HTTP2_PRIORITY_DEFAULT_URGENCY, false);

	// an entry that is not queued
	http2_scheduler_remove (&scheduler, &entry);
	http2_scheduler_served (&scheduler, &entry);
	test_check_unsigned_eq (scheduler.n_queued, 0, NULL);

	http2_scheduler_add (&scheduler, &entry);
	http2_scheduler_add (&scheduler, &entry);
	test_check_unsigned_eq (scheduler.n_queued, 1, NULL);
	test_check_ptr_eq (http2_scheduler_next (&scheduler), &entry);

	http2_scheduler_remove (&scheduler, &entry);
	test_check_unsigned_eq (scheduler.n_queued, 0, NULL);
	test_check_null_ptr (http2_scheduler_next (&scheduler));

}

// the most urgent one goes first, also when it arrives last
static void test_scheduler_urgency (void) {

	Http2Scheduler scheduler;
	http2_scheduler_init (&scheduler);

	Http2ScheduleEntry entries[HTTP2_PRIORITY_URGENCIES];
	for (unsigned int index = 0; index < HTTP2_PRIORITY_URGENCIES; index++) {
		scheduler_test_entry (
			&entries[index], (index * 2) + 1, (u8) (HTTP2_PRIORITY_URGENCIES - 1 - index), (index % 2) != 0
		);

		http2_scheduler_add (&scheduler, &entries[index]);
		test_check_ptr_eq (http2_scheduler_next (&scheduler), &entries[index]);
	}

	for (unsigned int index = HTTP2_PRIORITY_URGENCIES; index > 0; index--) {
		test_check_ptr_eq (http2_scheduler_next (&scheduler), &entries[index - 1]);
		http2_scheduler_remove (&scheduler, &entries[index - 1]);
	}

}

// an urgency out of its range goes with the least urgent ones, never before them
static void test_scheduler_range (void) {

	Http2Scheduler scheduler;
	http2_scheduler_init (&scheduler);

	Http2ScheduleEntry entries[2];
	scheduler_test_entry (&entries[0], 1, HTTP2_PRIORITY_URGENCIES, false);
	scheduler_test_entry (&entries[1], 3, HTTP2_PRIORITY_URGENCIES - 2, false);
	for (unsigned int index = 0; index < 2; index++) http2_scheduler_add (&scheduler, &entries[index]);

	test_check_ptr_eq (http2_scheduler_next (&scheduler), &entries[1]);

	http2_scheduler_remove (&scheduler, &entries[1]);
	test_check_ptr_eq (http2_scheduler_next (&scheduler), &entries[0]);

	http2_scheduler_remove (&scheduler, &entries[0]);
	test_check_unsigned_eq (scheduler.n_queued, 0, NULL);

}

// the ones that are not incremental are sent one after another by their ids, not by their arrival
static void test_scheduler_serial (void) {

	Http2Scheduler scheduler;
	http2_scheduler_init (&scheduler);

	Http2ScheduleEntry entries[3];
	scheduler_test_entry (&entries[0], 5, 3, false);
	scheduler_test_entry (&entries[1], 1, 3, false);
	scheduler_test_entry (&entries[2], 3, 3, false);
	for (unsigned int index = 0; index < 3; index++) http2_scheduler_add (&scheduler, &entries[index]);

	const u32 first[] = { 1, 1, 1 };
	scheduler_test_turns (&scheduler, first, 3);

	http2_scheduler_remove (&scheduler, &entries[1]);
	const u32 second[] = { 3, 3 };
	scheduler_test_turns (&scheduler, second, 2);

	// one that waited for its window takes its place again
	http2_scheduler_add (&scheduler, &entries[1]);
	scheduler_test_turns (&scheduler, first, 2);

}

static void test_scheduler_turns (void) {

	Http2Scheduler scheduler;
	http2_scheduler_init (&scheduler);

	Http2ScheduleEntry entries[3];
	for (unsigned int index = 0; index < 3; index++) {
		scheduler_test_entry (&entries[index], (index * 2) + 1, 3, true);
		http2_scheduler_add (&scheduler, &entries[index]);
	}

	const u32 all[] = { 1, 3, 5, 1, 3 };
	scheduler_test_turns (&scheduler, all, 5);

	http2_scheduler_remove (&scheduler, &entries[2]);
	const u32 two[] = { 1, 3, 1 };
	scheduler_test_turns (&scheduler, two, 3);

	// one that comes back goes after the other ones
	http2_scheduler_add (&scheduler, &entries[2]);
	const u32 again[] = { 3, 1, 5, 3 };
	scheduler_test_turns (&scheduler, again, 4);

}

// a response that never ends does not stop the incremental ones of its urgency, and they do not stop it
static void test_scheduler_both (void) {

	Http2Scheduler scheduler;
	http2_scheduler_init (&scheduler);

	Http2ScheduleEntry entries[4];
	scheduler_test_entry (&entries[0], 1, 3, false);
	scheduler_test_entry (&entries[1], 3, 3, false);
	scheduler_test_entry (&entries[2], 5, 3, true);
	scheduler_test_entry (&entries[3], 7, 3, true);
	for (unsigned int index = 0; index < 4; index++) http2_scheduler_add (&scheduler, &entries[index]);

	const u32 expected[] = { 1, 5, 1, 7, 1, 5 };
	scheduler_test_turns (&scheduler, expected, 6);

}

static void test_scheduler_update (void) {

	Http2Scheduler scheduler;
	http2_scheduler_init (&scheduler);

	Http2ScheduleEntry entries[3];
	for (unsigned int index = 0; index < 3; index++) {
		scheduler_test_entry (&entries[index], (index * 2) + 1, 3, true);
		http2_scheduler_add (&scheduler, &entries[index]);
	}

	// the same priority keeps the place
	const Http2Priority same = { 3, true };
	http2_scheduler_update (&scheduler, &entries[0], &same);
	test_check_ptr_eq (http2_scheduler_next (&scheduler), &entries[0]);

	const Http2Priority urgent = { 0, false };
	http2_scheduler_update (&scheduler, &entries[2], &urgent);
	test_check_ptr_eq (http2_scheduler_next (&scheduler), &entries[2]);
	test_check_unsigned_eq (scheduler.n_queued, 3, NULL);

	const Http2Priority last = { 7, false };
	http2_scheduler_update (&scheduler, &entries[2], &last);
	test_check_ptr_eq (http2_scheduler_next (&scheduler), &entries[0]);

	// one that is not queued only changes its priority
	http2_scheduler_remove (&scheduler, &entries[1]);
	http2_scheduler_update (&scheduler, &entries[1], &urgent);
	test_check_false (entries[1].queued);
	test_check_unsigned_eq (entries[1].priority.urgency, 0, NULL);
	test_check_ptr_eq (http2_scheduler_next (&scheduler), &entries[0]);

}

// the scheduler written again as an array without lists: when each entry got its place, and the last kind that
// was served in each urgency
typedef struct SchedulerTestModel {

	u64 places[SCHEDULER_TEST_ENTRIES];
	bool serial_served[HTTP2_PRIORITY_URGENCIES];
	u64 clock;

} SchedulerTestModel;

// the first entry of a kind in an urgency, -1 without one
static int scheduler_test_model_first (
	const SchedulerTestModel *model, const Http2ScheduleEntry *entries, const u8 urgency, const bool incremental
) {

	int first = -1;

	for (int index = 0; index < SCHEDULER_TEST_ENTRIES; index++) {
		const Http2Priority *priority = &entries[index].priority;
		if (!model->places[index] || (priority->urgency != urgency) || (priority->incremental != incremental)) continue;

		const bool before = (first < 0) || (
			incremental ? (model->places[index] < model->places[first])
				: (entries[index].stream_id < entries[first].stream_id)
		);

		if (before) first = index;
	}

	return first;

}

static int scheduler_test_model_next (const SchedulerTestModel *model, const Http2ScheduleEntry *entries) {

	int next = -1;

	for (u8 urgency = 0; (next < 0) && (urgency < HTTP2_PRIORITY_URGENCIES); urgency++) {
		const int serial = scheduler_test_model_first (model, entries, urgency, false);
		const int turns = scheduler_test_model_first (model, entries, urgency, true);

		next = ((turns > -1) && ((serial < 0) || model->serial_served[urgency])) ? turns : serial;
	}

	return next;

}

static void scheduler_test_model_place (SchedulerTestModel *model, const int index) {

	model->clock += 1;
	model->places[index] = model->clock;

}

static void scheduler_test_step (
	Http2Scheduler *scheduler, Http2ScheduleEntry *entries, SchedulerTestModel *model
) {

	const int index = rand () % SCHEDULER_TEST_ENTRIES;
	Http2ScheduleEntry *entry = &entries[index];

	switch (rand () % SCHEDULER_TEST_OPERATIONS) {
		case SCHEDULER_TEST_ADD: {
			if (!model->places[index]) scheduler_test_model_place (model, index);
			http2_scheduler_add (scheduler, entry);
		} break;

		case SCHEDULER_TEST_REMOVE: {
			model->places[index] = 0;
			http2_scheduler_remove (scheduler, entry);
		} break;

		case SCHEDULER_TEST_UPDATE: {
			const Http2Priority priority = { (u8) (rand () % HTTP2_PRIORITY_URGENCIES), (rand () % 2) != 0 };
			const bool same = (priority.urgency == entry->priority.urgency)
				&& (priority.incremental == entry->priority.incremental);

			if (model->places[index] && !same) scheduler_test_model_place (model, index);
			http2_scheduler_update (scheduler, entry, &priority);
		} break;

		// most of the steps are turns
		default: {
			const int next = scheduler_test_model_next (model, entries);
			if (next > -1) {
				model->serial_served[entries[next].priority.urgency] = !entries[next].priority.incremental;
				scheduler_test_model_place (model, next);

				http2_scheduler_served (scheduler, &entries[next]);
			}
		} break;
	}

}

static void test_scheduler_model (void) {

	srand (SCHEDULER_TEST_SEED);

	Http2Scheduler scheduler;
	http2_scheduler_init (&scheduler);

	SchedulerTestModel model;
	(void) memset (&model, 0, sizeof (SchedulerTestModel));

	Http2ScheduleEntry entries[SCHEDULER_TEST_ENTRIES];
	for (u32 index = 0; index < SCHEDULER_TEST_ENTRIES; index++) {
		scheduler_test_entry (&entries[index], (index * 2) + 1, HTTP2_PRIORITY_DEFAULT_URGENCY, false);
	}

	for (unsigned int step = 0; step < SCHEDULER_TEST_STEPS; step++) {
		scheduler_test_step (&scheduler, entries, &model);

		const int next = scheduler_test_model_next (&model, entries);
		test_check_ptr_eq (http2_scheduler_next (&scheduler), (next > -1) ? &entries[next] : NULL);

		unsigned int n_queued = 0;
		for (unsigned int index = 0; index < SCHEDULER_TEST_ENTRIES; index++) n_queued += model.places[index] ? 1 : 0;
		test_check_unsigned_eq (scheduler.n_queued, n_queued, NULL);
	}

}

void http2_tests_scheduler (void) {

	(void) printf ("\nTesting HTTP/2 scheduler...\n");

	test_run (test_scheduler_empty);
	test_run (test_scheduler_urgency);
	test_run (test_scheduler_range);
	test_run (test_scheduler_serial);
	test_run (test_scheduler_turns);
	test_run (test_scheduler_both);
	test_run (test_scheduler_update);
	test_run (test_scheduler_model);

	(void) printf ("Done!\n");

}
