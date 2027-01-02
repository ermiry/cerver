#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <unistd.h>

#include <sys/timerfd.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/backend.h"
#include "cerver/events/internal.h"

// the precise clocks of a loop: a heap of their deadlines and one timerfd that the kernel fires at the first
// one. A clock that is moved goes up or down in the heap, and the kernel is told of the first deadline at most
// once for each step of the loop, before its wait. A loop without clocks has no timerfd and no heap

#define EVENT_PRECISE_NANOSECONDS_PER_SECOND		1000000000ULL

// the places of a heap when it has its first clock, and how much it grows
#define EVENT_PRECISE_HEAP_SIZE						(1u << 4)
#define EVENT_PRECISE_HEAP_BRANCHES					2

// the timerfd takes 0 as no deadline: a clock that asks for it is due at once anyway
#define EVENT_PRECISE_DEADLINE_LEAST				1

#pragma region clock

u64 event_clock_nanoseconds (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * EVENT_PRECISE_NANOSECONDS_PER_SECOND) + (u64) now.tv_nsec;

}

#pragma endregion

#pragma region heap

static void event_precise_heap_place (EventPreciseHeap *heap, EventPrecise *precise, const u32 position) {

	heap->items[position] = precise;
	precise->position = position;

}

// towards the first place while its deadline is before the one of its parent
static u32 event_precise_heap_up (EventPreciseHeap *heap, EventPrecise *precise, u32 position) {

	while (
		(position > EVENT_PRECISE_FIRST)
		&& (precise->deadline < heap->items[position / EVENT_PRECISE_HEAP_BRANCHES]->deadline)
	) {
		event_precise_heap_place (heap, heap->items[position / EVENT_PRECISE_HEAP_BRANCHES], position);

		position /= EVENT_PRECISE_HEAP_BRANCHES;
	}

	return position;

}

// the child of a place whose deadline is first, 0 when it has no children
static u32 event_precise_heap_child (const EventPreciseHeap *heap, const u32 position) {

	u32 child = position * EVENT_PRECISE_HEAP_BRANCHES;

	if (child > heap->count) child = 0;
	else if ((child < heap->count) && (heap->items[child + 1]->deadline < heap->items[child]->deadline)) child += 1;

	return child;

}

// away from the first place while its deadline is after the one of a child
static u32 event_precise_heap_down (EventPreciseHeap *heap, EventPrecise *precise, u32 position) {

	u32 child = event_precise_heap_child (heap, position);
	while (child && (heap->items[child]->deadline < precise->deadline)) {
		event_precise_heap_place (heap, heap->items[child], position);

		position = child;

		child = event_precise_heap_child (heap, position);
	}

	return position;

}

// a clock whose deadline changed, or that took the place of another, finds its place from the one that it has
static void event_precise_heap_sift (EventPreciseHeap *heap, EventPrecise *precise, const u32 position) {

	u32 place = event_precise_heap_up (heap, precise, position);

	if (place == position) place = event_precise_heap_down (heap, precise, position);

	event_precise_heap_place (heap, precise, place);

}

// a place more than its clocks: the first one is not used, the position of a clock that is not armed
// returns 0 on success, 1 on error
static unsigned int event_precise_heap_reserve (EventPreciseHeap *heap) {

	unsigned int retval = 0;

	if ((heap->count + 1) >= heap->size) {
		const u32 size = heap->size ? (heap->size * EVENT_PRECISE_HEAP_BRANCHES) : EVENT_PRECISE_HEAP_SIZE;

		EventPrecise **items = (EventPrecise **) realloc (heap->items, (size_t) size * sizeof (EventPrecise *));
		if (items) {
			heap->items = items;
			heap->size = size;
		}

		else {
			retval = 1;
		}
	}

	return retval;

}

// returns 0 on success, 1 on error
static unsigned int event_precise_heap_open (EventPreciseHeap *heap) {

	if (heap->fd < 0) {
		heap->fd = timerfd_create (CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);

		heap->handle.fd = heap->fd;
	}

	return (heap->fd < 0) ? 1 : 0;

}

void event_precise_heap_init (EventPreciseHeap *heap, void *owner) {

	(void) memset (heap, 0, sizeof (EventPreciseHeap));

	heap->fd = -1;

	event_handle_init (&heap->handle, EVENT_HANDLE_TYPE_PRECISE, -1, owner);

}

void event_precise_heap_end (EventPreciseHeap *heap) {

	if (heap->fd > -1) (void) close (heap->fd);

	free (heap->items);

	heap->items = NULL;
	heap->count = 0;
	heap->size = 0;
	heap->fd = -1;

}

#pragma endregion

#pragma region clocks

// a deadline that is asked for while the clocks expire is always after the time of that pass: a clock that is
// armed again with one that passed is not due in the pass that armed it, so it expires once for each step of
// its loop and it never takes the turn of the ones that were already due
static u64 event_precise_heap_deadline (const EventPreciseHeap *heap, const u64 deadline) {

	return (heap->now && (deadline <= heap->now)) ? (heap->now + 1) : deadline;

}

unsigned int event_loop_precise_set (EventLoop *loop, EventPrecise *precise, const u64 deadline) {

	unsigned int retval = 1;

	EventPreciseHeap *heap = (loop && precise) ? &loop->precise : NULL;

	if (heap && !heap->ended && precise->position) {
		const bool was_first = (precise->position == EVENT_PRECISE_FIRST);

		precise->deadline = event_precise_heap_deadline (heap, deadline);

		event_precise_heap_sift (heap, precise, precise->position);

		if (was_first || (precise->position == EVENT_PRECISE_FIRST)) heap->changed = true;

		retval = 0;
	}

	else if (heap && !heap->ended && !event_precise_heap_open (heap) && !event_precise_heap_reserve (heap)) {
		heap->count += 1;

		precise->deadline = event_precise_heap_deadline (heap, deadline);

		event_precise_heap_place (heap, precise, event_precise_heap_up (heap, precise, heap->count));

		if (precise->position == EVENT_PRECISE_FIRST) heap->changed = true;

		retval = 0;
	}

	return retval;

}

void event_loop_precise_clear (EventLoop *loop, EventPrecise *precise) {

	EventPreciseHeap *heap = (loop && precise) ? &loop->precise : NULL;

	if (heap && precise->position) {
		const u32 position = precise->position;

		EventPrecise *last = heap->items[heap->count];

		heap->count -= 1;

		precise->position = 0;

		if (last != precise) event_precise_heap_sift (heap, last, position);

		if (position == EVENT_PRECISE_FIRST) heap->changed = true;
	}

}

unsigned int event_loop_precise_armed (const EventLoop *loop) {

	return loop ? loop->precise.count : 0;

}

u64 event_loop_precise_arms (const EventLoop *loop) {

	return loop ? loop->precise.n_arms : 0;

}

void event_loop_set_precise_clock (EventLoop *loop, u64 (*clock) (void)) {

	if (loop && clock) loop->precise_clock = clock;

}

#pragma endregion

#pragma region loop

// the kernel is told of the first deadline when it is not the one that it has; without clocks its timer is
// cleared, so the loop is not woken up for a clock that was removed
static void event_precise_heap_arm (EventPreciseHeap *heap) {

	u64 first = heap->count ? heap->items[EVENT_PRECISE_FIRST]->deadline : 0;
	if (heap->count && !first) first = EVENT_PRECISE_DEADLINE_LEAST;

	if (first != heap->armed) {
		struct itimerspec value;
		(void) memset (&value, 0, sizeof (struct itimerspec));
		value.it_value.tv_sec = (time_t) (first / EVENT_PRECISE_NANOSECONDS_PER_SECOND);
		value.it_value.tv_nsec = (long) (first % EVENT_PRECISE_NANOSECONDS_PER_SECOND);

		if (!timerfd_settime (heap->fd, TFD_TIMER_ABSTIME, &value, NULL)) {
			heap->armed = first;

			heap->n_arms += 1;
		}
	}

	// a kernel that did not take the deadline is told again before the next wait
	heap->changed = (first != heap->armed);

}

void event_loop_precise_arm (EventLoop *loop) {

	EventPreciseHeap *heap = &loop->precise;

	if (heap->changed && !heap->ended) event_precise_heap_arm (heap);

	// asked again after each time that its timer fired: a loop that has clocks always waits for it
	if (heap->count && !heap->ended && !(heap->handle.operations & EVENT_OPERATION_READABLE)) {
		(void) event_backend_readable (loop->backend, &heap->handle);
	}

}

// the timer fired: its count is taken, the kernel has no deadline anymore and the clocks that are due expire
// in this same step
void event_loop_precise_completed (EventLoop *loop, const EventCompletion *completion) {

	EventPreciseHeap *heap = &loop->precise;

	if ((completion->operation == EVENT_OPERATION_READABLE) && !heap->ended) {
		u64 expirations = 0;
		if (read (heap->fd, &expirations, sizeof (expirations)) < 0) {
			// its timer was set again before the loop got here
		}

		else {
			heap->armed = 0;
		}

		heap->changed = true;
	}

}

unsigned int event_loop_precise_expire (EventLoop *loop) {

	unsigned int expired = 0;

	EventPreciseHeap *heap = &loop->precise;

	if (heap->count) {
		const u64 now = loop->precise_clock ();

		// what is armed or moved from here on is due after this pass (event_precise_heap_deadline ()): the pass
		// ends, and the loop does not sleep until the next one, its timer is in the past
		heap->now = now ? now : EVENT_PRECISE_DEADLINE_LEAST;

		while (heap->count && (heap->items[EVENT_PRECISE_FIRST]->deadline <= now)) {
			EventPrecise *precise = heap->items[EVENT_PRECISE_FIRST];

			// it is not armed when it is told: it can be armed again, or released
			event_loop_precise_clear (loop, precise);

			precise->expired (precise, now);

			expired += 1;
		}

		heap->now = 0;
	}

	return expired;

}

// a loop that ends has no one that waits for its clocks: its timer is stopped, and the loop ends when its
// backend let it go
void event_loop_precise_stop (EventLoop *loop) {

	EventPreciseHeap *heap = &loop->precise;

	if (!heap->ended) {
		heap->ended = true;

		// the ones that were left armed are of nobody: none of them expires in the steps that the loop still takes
		for (u32 position = EVENT_PRECISE_FIRST; position <= heap->count; position++) {
			heap->items[position]->position = 0;
		}

		heap->count = 0;

		if (heap->handle.operations) (void) event_backend_stop (loop->backend, &heap->handle);
	}

}

bool event_loop_precise_is_busy (const EventLoop *loop) {

	return loop->precise.handle.operations != EVENT_OPERATION_NONE;

}

#pragma endregion
