#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"

// a mailbox of a loop: any thread sends to it and only its loop receives. It keeps what was sent in a ring of
// cells with a fixed size, without a lock: a cell tells with its sequence whether it is free for the position
// that wants it. Its source is its bell: who sends gives it to the loop only when it is not on its way already

// what a loop receives from a mailbox before it goes on with its other work: what is left rings again
#define EVENT_MAILBOX_BATCH					(1u << 8)

// the least places of a mailbox
#define EVENT_MAILBOX_CAPACITY_LEAST		2

typedef struct EventMailboxCell {

	// the position that can write the cell; one more when it was written and waits to be read; atomic
	u64 sequence;
	void *data;
	u64 value;

} EventMailboxCell;

struct EventMailbox {

	// first: the loop gives it back as its source
	EventSource source;

	EventMailboxCell *cells;
	// the places of the ring minus one, they are a power of two
	u64 mask;

	// the next position that is written, of the ones that send; atomic
	u64 tail;
	// the next position that is read, of the loop
	u64 head;

	// its source is in the queue of its loop, or who rang gives it now; atomic
	bool ringing;
	// it takes nothing more; atomic
	bool closed;
	// its source does not count for its loop anymore: it can be deleted; atomic
	bool removed;
	// its loop is giving what it received: a close that its method asks for waits until it returns
	bool receiving;

	EventMailboxReceived received;
	EventMailboxDiscarded discarded;
	void *owner;

	// what it took, what it refused because it was full, and the times that its bell rang; atomic
	u64 n_sent;
	u64 n_full;
	u64 n_rings;

};

#pragma region ring

// the least power of two that holds the capacity
static u64 event_mailbox_size (const unsigned int capacity) {

	u64 size = EVENT_MAILBOX_CAPACITY_LEAST;

	while (size < capacity) size <<= 1;

	return size;

}

// a cell is free for a position when its sequence is that position; one that is behind was not read yet: the
// ring is full. Another thread that took the position first moves the tail, and the next one is tried
static bool event_mailbox_push (EventMailbox *mailbox, void *data, const u64 value) {

	bool pushed = false;
	bool full = false;

	EventMailboxCell *cell = NULL;

	u64 position = __atomic_load_n (&mailbox->tail, __ATOMIC_RELAXED);

	while (!pushed && !full) {
		cell = &mailbox->cells[position & mailbox->mask];

		const u64 sequence = __atomic_load_n (&cell->sequence, __ATOMIC_SEQ_CST);

		if (sequence == position) {
			pushed = __atomic_compare_exchange_n (
				&mailbox->tail, &position, position + 1, true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED
			);
		}

		else if (sequence < position) {
			full = true;
		}

		else {
			position = __atomic_load_n (&mailbox->tail, __ATOMIC_RELAXED);
		}
	}

	if (pushed) {
		cell->data = data;
		cell->value = value;

		// in one order with the bell: who sends writes this and then looks at the bell, its loop lowers the bell
		// and then looks at this, so one of the two sees the other
		__atomic_store_n (&cell->sequence, position + 1, __ATOMIC_SEQ_CST);
	}

	return pushed;

}

// only the thread that receives: the cell of its position was written when its sequence is one more
static bool event_mailbox_pop (EventMailbox *mailbox, void **data, u64 *value) {

	bool popped = false;

	EventMailboxCell *cell = &mailbox->cells[mailbox->head & mailbox->mask];

	if (__atomic_load_n (&cell->sequence, __ATOMIC_SEQ_CST) == (mailbox->head + 1)) {
		*data = cell->data;
		*value = cell->value;

		// free for the position that comes one turn of the ring later
		__atomic_store_n (&cell->sequence, mailbox->head + mailbox->mask + 1, __ATOMIC_RELEASE);

		mailbox->head += 1;

		popped = true;
	}

	return popped;

}

static bool event_mailbox_has_mail (const EventMailbox *mailbox) {

	const EventMailboxCell *cell = &mailbox->cells[mailbox->head & mailbox->mask];

	return __atomic_load_n (&cell->sequence, __ATOMIC_SEQ_CST) == (mailbox->head + 1);

}

#pragma endregion

#pragma region bell

// the source is given only by who changed the bell: it is never in the queue of its loop twice
static void event_mailbox_ring (EventMailbox *mailbox) {

	if (!__atomic_exchange_n (&mailbox->ringing, true, __ATOMIC_SEQ_CST)) {
		(void) __atomic_add_fetch (&mailbox->n_rings, 1, __ATOMIC_RELAXED);

		event_loop_source_give (&mailbox->source);
	}

}

// what it has and nobody will receive goes back to its owner, each one once
static void event_mailbox_discard (EventMailbox *mailbox) {

	void *data = NULL;
	u64 value = 0;

	while (event_mailbox_pop (mailbox, &data, &value)) {
		if (mailbox->discarded) mailbox->discarded (mailbox->owner, data, value);
	}

}

// its bell stays rung: nobody gives its source again, and it leaves its loop. Saying that it left is the last
// thing: its owner can release it from then on
static void event_mailbox_remove (EventMailbox *mailbox) {

	event_mailbox_discard (mailbox);

	event_loop_source_remove (&mailbox->source);

	__atomic_store_n (&mailbox->removed, true, __ATOMIC_SEQ_CST);

}

// with its bell down nobody has its source: it leaves now. With its bell rung its source is in the queue of
// its loop, or on its way to it, and a source in the queue is never released: it leaves when it is given.
// The bell that this rings stays rung, so no one gives the source after it left
static void event_mailbox_leave (EventMailbox *mailbox) {

	if (!__atomic_exchange_n (&mailbox->ringing, true, __ATOMIC_SEQ_CST)) event_mailbox_remove (mailbox);

}

static void event_mailbox_receive (EventMailbox *mailbox) {

	void *data = NULL;
	u64 value = 0;

	// the bell goes down before the look: what is sent after it rings again
	__atomic_store_n (&mailbox->ringing, false, __ATOMIC_SEQ_CST);

	mailbox->receiving = true;

	for (
		unsigned int left = EVENT_MAILBOX_BATCH;
		left && !__atomic_load_n (&mailbox->closed, __ATOMIC_SEQ_CST) && event_mailbox_pop (mailbox, &data, &value);
		left--
	) {
		mailbox->received (mailbox->owner, data, value);
	}

	mailbox->receiving = false;

	// its method closed it: it leaves here, once nothing of it is used anymore
	if (__atomic_load_n (&mailbox->closed, __ATOMIC_SEQ_CST)) event_mailbox_leave (mailbox);

	else if (event_mailbox_has_mail (mailbox)) event_mailbox_ring (mailbox);

}

// the first time is the one of its creation: the source is put in the list of its loop by its thread
static void event_mailbox_given (EventSource *source) {

	EventMailbox *mailbox = (EventMailbox *) source;

	if (!source->attached && !__atomic_load_n (&mailbox->removed, __ATOMIC_SEQ_CST)) event_loop_source_attach (source);

	// closed with its bell on its way: this is the bell, nothing else can give its source
	if (__atomic_load_n (&mailbox->closed, __ATOMIC_SEQ_CST)) event_mailbox_remove (mailbox);

	else event_mailbox_receive (mailbox);

}

static void event_mailbox_stopped (EventSource *source) {

	event_mailbox_close ((EventMailbox *) source);

}

static const EventSourceMethods event_mailbox_methods = {
	.completed = NULL,
	.expired = NULL,
	.given = event_mailbox_given,
	.stopped = event_mailbox_stopped
};

#pragma endregion

#pragma region mailbox

EventMailbox *event_mailbox_create (
	EventLoop *loop, const unsigned int capacity,
	const EventMailboxReceived received, const EventMailboxDiscarded discarded, void *owner
) {

	EventMailbox *mailbox = (loop && received) ? (EventMailbox *) calloc (1, sizeof (EventMailbox)) : NULL;
	if (mailbox) {
		const u64 size = event_mailbox_size (capacity);

		event_source_init (&mailbox->source, &event_mailbox_methods);

		mailbox->cells = (EventMailboxCell *) calloc ((size_t) size, sizeof (EventMailboxCell));
		mailbox->mask = size - 1;

		mailbox->received = received;
		mailbox->discarded = discarded;
		mailbox->owner = owner;

		for (u64 idx = 0; mailbox->cells && (idx < size); idx++) mailbox->cells[idx].sequence = idx;

		// a loop that ends takes no more sources
		if (mailbox->cells && !event_loop_source_add (loop, &mailbox->source)) {
			event_mailbox_ring (mailbox);
		}

		else {
			free (mailbox->cells);
			free (mailbox);

			mailbox = NULL;
		}
	}

	return mailbox;

}

EventMailboxResult event_mailbox_send (EventMailbox *mailbox, void *data, const u64 value) {

	EventMailboxResult result = EVENT_MAILBOX_RESULT_CLOSED;

	if (mailbox && !__atomic_load_n (&mailbox->closed, __ATOMIC_SEQ_CST)) {
		if (event_mailbox_push (mailbox, data, value)) {
			(void) __atomic_add_fetch (&mailbox->n_sent, 1, __ATOMIC_RELAXED);

			event_mailbox_ring (mailbox);

			result = EVENT_MAILBOX_RESULT_NONE;
		}

		else {
			(void) __atomic_add_fetch (&mailbox->n_full, 1, __ATOMIC_RELAXED);

			result = EVENT_MAILBOX_RESULT_FULL;
		}
	}

	return result;

}

// a close that the method that receives asks for only marks it: the mailbox is still used until that method
// returns, and it leaves then (event_mailbox_receive ())
void event_mailbox_close (EventMailbox *mailbox) {

	if (mailbox && !__atomic_load_n (&mailbox->closed, __ATOMIC_SEQ_CST)) {
		__atomic_store_n (&mailbox->closed, true, __ATOMIC_SEQ_CST);

		if (!mailbox->receiving) event_mailbox_leave (mailbox);
	}

}

bool event_mailbox_is_removed (const EventMailbox *mailbox) {

	return mailbox ? __atomic_load_n (&mailbox->removed, __ATOMIC_SEQ_CST) : true;

}

unsigned int event_mailbox_delete (EventMailbox *mailbox) {

	unsigned int retval = 1;

	if (mailbox && __atomic_load_n (&mailbox->removed, __ATOMIC_SEQ_CST)) {
		// what was sent between its close and its last look
		event_mailbox_discard (mailbox);

		free (mailbox->cells);
		free (mailbox);

		retval = 0;
	}

	return retval;

}

unsigned int event_mailbox_capacity (const EventMailbox *mailbox) {

	return mailbox ? (unsigned int) (mailbox->mask + 1) : 0;

}

u64 event_mailbox_sent (const EventMailbox *mailbox) {

	return mailbox ? __atomic_load_n (&mailbox->n_sent, __ATOMIC_RELAXED) : 0;

}

u64 event_mailbox_full (const EventMailbox *mailbox) {

	return mailbox ? __atomic_load_n (&mailbox->n_full, __ATOMIC_RELAXED) : 0;

}

u64 event_mailbox_rings (const EventMailbox *mailbox) {

	return mailbox ? __atomic_load_n (&mailbox->n_rings, __ATOMIC_RELAXED) : 0;

}

#pragma endregion
