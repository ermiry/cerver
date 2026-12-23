#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/http2/priority.h"
#include "cerver/http/http2/scheduler.h"

#pragma region lists

// the lists are circular: the previous entry of the first one is the last one
// adds an entry before another one of the list, or at its end without it
static void http2_schedule_list_insert (
	Http2ScheduleEntry **first, Http2ScheduleEntry *before, Http2ScheduleEntry *entry
) {

	if (*first) {
		Http2ScheduleEntry *following = before ? before : *first;

		entry->previous = following->previous;
		entry->next = following;
		following->previous->next = entry;
		following->previous = entry;

		if (before == *first) *first = entry;
	}

	else {
		entry->previous = entry;
		entry->next = entry;

		*first = entry;
	}

}

static void http2_schedule_list_remove (
	Http2ScheduleEntry **first, Http2ScheduleEntry *entry
) {

	if (entry->next == entry) *first = NULL;

	else {
		entry->previous->next = entry->next;
		entry->next->previous = entry->previous;

		if (*first == entry) *first = entry->next;
	}

	entry->previous = NULL;
	entry->next = NULL;

}

// returns the first entry of a stream that was opened after another one, NULL when there is none
static Http2ScheduleEntry *http2_schedule_list_after (
	Http2ScheduleEntry *first, const u32 stream_id
) {

	Http2ScheduleEntry *found = NULL;

	Http2ScheduleEntry *entry = first;
	while (entry && !found) {
		if (entry->stream_id > stream_id) found = entry;

		entry = (entry->next != first) ? entry->next : NULL;
	}

	return found;

}

#pragma endregion

#pragma region scheduler

void http2_scheduler_init (Http2Scheduler *scheduler) {

	(void) memset (scheduler, 0, sizeof (Http2Scheduler));

}

// an urgency out of its range is the least urgent one
static Http2ScheduleLevel *http2_scheduler_level (
	Http2Scheduler *scheduler, const Http2ScheduleEntry *entry
) {

	const u8 urgency = entry->priority.urgency;

	return &scheduler->levels[(urgency < HTTP2_PRIORITY_URGENCIES) ? urgency : (HTTP2_PRIORITY_URGENCIES - 1)];

}

void http2_scheduler_add (
	Http2Scheduler *scheduler, Http2ScheduleEntry *entry
) {

	if (!entry->queued) {
		Http2ScheduleLevel *level = http2_scheduler_level (scheduler, entry);

		if (entry->priority.incremental) http2_schedule_list_insert (&level->turns, NULL, entry);

		else {
			http2_schedule_list_insert (
				&level->serial, http2_schedule_list_after (level->serial, entry->stream_id), entry
			);
		}

		entry->queued = true;
		scheduler->n_queued += 1;
	}

}

void http2_scheduler_remove (
	Http2Scheduler *scheduler, Http2ScheduleEntry *entry
) {

	if (entry->queued) {
		Http2ScheduleLevel *level = http2_scheduler_level (scheduler, entry);

		http2_schedule_list_remove (entry->priority.incremental ? &level->turns : &level->serial, entry);

		entry->queued = false;
		scheduler->n_queued -= 1;
	}

}

void http2_scheduler_update (
	Http2Scheduler *scheduler, Http2ScheduleEntry *entry, const Http2Priority *priority
) {

	if (
		(entry->priority.urgency != priority->urgency)
		|| (entry->priority.incremental != priority->incremental)
	) {
		const bool queued = entry->queued;

		http2_scheduler_remove (scheduler, entry);

		entry->priority = *priority;

		if (queued) http2_scheduler_add (scheduler, entry);
	}

}

// both kinds of entries alternate, so a response that never ends does not stop the other ones of its urgency
static Http2ScheduleEntry *http2_schedule_level_next (const Http2ScheduleLevel *level) {

	const bool turns = level->turns && (!level->serial || level->serial_served);

	return turns ? level->turns : level->serial;

}

Http2ScheduleEntry *http2_scheduler_next (const Http2Scheduler *scheduler) {

	Http2ScheduleEntry *entry = NULL;

	for (unsigned int urgency = 0; !entry && (urgency < HTTP2_PRIORITY_URGENCIES); urgency++) {
		entry = http2_schedule_level_next (&scheduler->levels[urgency]);
	}

	return entry;

}

void http2_scheduler_served (
	Http2Scheduler *scheduler, Http2ScheduleEntry *entry
) {

	if (entry->queued) {
		Http2ScheduleLevel *level = http2_scheduler_level (scheduler, entry);

		level->serial_served = !entry->priority.incremental;

		if (entry->priority.incremental) {
			http2_schedule_list_remove (&level->turns, entry);
			http2_schedule_list_insert (&level->turns, NULL, entry);
		}
	}

}

#pragma endregion
