#include <stddef.h>
#include <stdlib.h>

#include "cerver/types/types.h"

#include "cerver/http/events/internal.h"

#define HTTP_EVENTS_QUEUE_INITIAL_CAPACITY		(1u << 3)

// an empty queue that grew more than this gives its memory back
#define HTTP_EVENTS_QUEUE_KEPT_CAPACITY			(1u << 4)

// returns 0 when the queue has places for more messages, 1 without memory
static u8 http_event_queue_reserve (HttpEventQueue *queue, const unsigned int more) {

	u8 retval = 0;

	const unsigned int needed = queue->count + more;
	if (needed > queue->capacity) {
		unsigned int capacity = queue->capacity ? queue->capacity : HTTP_EVENTS_QUEUE_INITIAL_CAPACITY;
		while (capacity < needed) capacity *= 2;

		HttpEventMessage **messages = (HttpEventMessage **) malloc (capacity * sizeof (HttpEventMessage *));
		if (messages) {
			for (unsigned int idx = 0; idx < queue->count; idx++) messages[idx] = http_event_queue_get (queue, idx);

			free (queue->messages);

			queue->messages = messages;
			queue->capacity = capacity;
			queue->first = 0;
		}

		else retval = 1;
	}

	return retval;

}

static void http_event_queue_push (HttpEventQueue *queue, HttpEventMessage *message) {

	queue->messages[(queue->first + queue->count) % queue->capacity] = message;
	queue->count += 1;
	queue->cost += http_event_message_cost (message);

}

u8 http_event_queue_add (HttpEventQueue *queue, HttpEventMessage *message) {

	const u8 retval = http_event_queue_reserve (queue, 1);
	if (!retval) http_event_queue_push (queue, http_event_message_retain (message));

	return retval;

}

HttpEventMessage *http_event_queue_get (const HttpEventQueue *queue, const unsigned int position) {

	return queue->messages[(queue->first + position) % queue->capacity];

}

void http_event_queue_pop (HttpEventQueue *queue) {

	if (queue->count) {
		HttpEventMessage *message = http_event_queue_get (queue, 0);

		queue->first = (queue->first + 1) % queue->capacity;
		queue->count -= 1;
		queue->cost -= http_event_message_cost (message);

		http_event_message_release (message);

		if (!queue->count && (queue->capacity > HTTP_EVENTS_QUEUE_KEPT_CAPACITY)) http_event_queue_clear (queue);
	}

}

u8 http_event_queue_move (HttpEventQueue *queue, HttpEventQueue *destination) {

	const u8 retval = http_event_queue_reserve (destination, queue->count);
	if (!retval) {
		for (unsigned int idx = 0; idx < queue->count; idx++) {
			http_event_queue_push (destination, http_event_queue_get (queue, idx));
		}

		// its references are of the other queue now
		queue->count = 0;
		http_event_queue_clear (queue);
	}

	return retval;

}

void http_event_queue_clear (HttpEventQueue *queue) {

	for (unsigned int idx = 0; idx < queue->count; idx++) {
		http_event_message_release (http_event_queue_get (queue, idx));
	}

	free (queue->messages);

	queue->messages = NULL;
	queue->capacity = 0;
	queue->first = 0;
	queue->count = 0;
	queue->cost = 0;

}
