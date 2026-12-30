#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/collections/htab.h"

#include "cerver/core/cerver.h"

#include "cerver/http/core/http.h"
#include "cerver/http/events.h"
#include "cerver/http/events/internal.h"

// a comment, that a client ignores
static const char http_events_beat[] = ":\n\n";

#pragma region registry

// a channel of the index, it has no streams when the registry is released
static void http_events_channel_delete (void *channel_ptr) {

	HttpEventChannel *channel = (HttpEventChannel *) channel_ptr;
	if (channel) {
		free (channel->name);
		free (channel);
	}

}

HttpEventsRegistry *http_events_registry_create (void) {

	HttpEventsRegistry *registry = (HttpEventsRegistry *) calloc (1, sizeof (HttpEventsRegistry));
	if (registry) {
		registry->references = 1;

		(void) pthread_mutex_init (&registry->mutex, NULL);

		registry->max_streams = HTTP_EVENTS_DEFAULT_MAX_STREAMS;
		registry->max_queue = HTTP_EVENTS_DEFAULT_MAX_QUEUE;
		registry->heartbeat = HTTP_EVENTS_DEFAULT_HEARTBEAT;
		registry->max_age = HTTP_EVENTS_DEFAULT_MAX_AGE;

		registry->channels = htab_create (0, NULL, http_events_channel_delete);
		registry->beat = http_event_message_raw (http_events_beat, sizeof (http_events_beat) - 1);
		registry->last = http_event_message_raw (NULL, 0);

		if (!registry->channels || !registry->beat || !registry->last) {
			http_events_registry_release (registry);
			registry = NULL;
		}
	}

	return registry;

}

HttpEventsRegistry *http_events_registry_retain (HttpEventsRegistry *registry) {

	(void) __atomic_add_fetch (&registry->references, 1, __ATOMIC_RELAXED);

	return registry;

}

void http_events_registry_release (HttpEventsRegistry *registry) {

	if (registry && !__atomic_sub_fetch (&registry->references, 1, __ATOMIC_ACQ_REL)) {
		if (registry->channels) htab_destroy (registry->channels);

		http_event_message_release (registry->beat);
		http_event_message_release (registry->last);

		(void) pthread_mutex_destroy (&registry->mutex);

		free (registry);
	}

}

u8 http_events_registry_add (HttpEventsRegistry *registry, HttpEventStream *stream) {

	u8 retval = 1;

	(void) pthread_mutex_lock (&registry->mutex);

	if (!registry->stopping && (registry->count < registry->max_streams)) {
		stream->previous = NULL;
		stream->next = registry->first;
		if (registry->first) registry->first->previous = stream;
		registry->first = stream;

		stream->registered = true;
		registry->count += 1;

		retval = 0;
	}

	(void) pthread_mutex_unlock (&registry->mutex);

	if (retval) CERVER_STATS_ADD (registry->n_rejected, 1);

	return retval;

}

unsigned int http_events_registry_count (HttpEventsRegistry *registry) {

	(void) pthread_mutex_lock (&registry->mutex);
	const unsigned int count = registry->count;
	(void) pthread_mutex_unlock (&registry->mutex);

	return count;

}

void http_events_registry_go_away (HttpEventsRegistry *registry) {

	(void) pthread_mutex_lock (&registry->mutex);

	registry->stopping = true;

	for (HttpEventStream *stream = registry->first; stream; stream = stream->next) {
		(void) http_event_stream_end (stream, HTTP_EVENTS_CLOSE_STOP);
	}

	(void) pthread_mutex_unlock (&registry->mutex);

}

void http_cerver_set_events_limits (
	HttpCerver *http_cerver, const unsigned int max_streams, const size_t max_queue,
	const u32 heartbeat, const u32 max_age
) {

	HttpEventsRegistry *registry = http_cerver ? http_cerver->events : NULL;
	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		registry->max_streams = max_streams ? max_streams : HTTP_EVENTS_DEFAULT_MAX_STREAMS;
		registry->max_queue = max_queue ? max_queue : HTTP_EVENTS_DEFAULT_MAX_QUEUE;
		registry->heartbeat = heartbeat ? heartbeat : HTTP_EVENTS_DEFAULT_HEARTBEAT;
		registry->max_age = max_age ? max_age : HTTP_EVENTS_DEFAULT_MAX_AGE;

		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

#pragma endregion

#pragma region channels

// the bytes of the name of a channel, 0 for one that is not valid
static size_t http_events_channel_length (const char *channel) {

	const size_t length = channel ? strnlen (channel, HTTP_EVENTS_CHANNEL_MAX_LENGTH + 1) : 0;

	return (length <= HTTP_EVENTS_CHANNEL_MAX_LENGTH) ? length : 0;

}

// the methods below are called with the mutex of the registry

static HttpEventChannel *http_events_channel_find (
	const HttpEventsRegistry *registry, const char *name, const size_t length
) {

	return (HttpEventChannel *) htab_get (registry->channels, name, length);

}

static HttpEventChannel *http_events_channel_create (
	HttpEventsRegistry *registry, const char *name, const size_t length
) {

	HttpEventChannel *channel = (HttpEventChannel *) calloc (1, sizeof (HttpEventChannel));
	if (channel) {
		channel->name = strndup (name, length);
		channel->length = length;

		if (!channel->name || htab_insert (registry->channels, name, length, channel, sizeof (HttpEventChannel))) {
			http_events_channel_delete (channel);
			channel = NULL;
		}
	}

	return channel;

}

static void http_events_membership_link (HttpEventChannel *channel, HttpEventStream *stream) {

	HttpEventMembership *membership = &stream->memberships[stream->n_memberships];
	stream->n_memberships += 1;

	membership->channel = channel;
	membership->stream = stream;
	membership->previous = NULL;
	membership->next = channel->first;
	if (channel->first) channel->first->previous = membership;

	channel->first = membership;
	channel->count += 1;

}

// a channel is removed with its last stream
static void http_events_membership_unlink (HttpEventsRegistry *registry, HttpEventMembership *membership) {

	HttpEventChannel *channel = membership->channel;

	if (membership->previous) membership->previous->next = membership->next;
	else channel->first = membership->next;

	if (membership->next) membership->next->previous = membership->previous;

	channel->count -= 1;

	if (!channel->count) {
		(void) htab_remove (registry->channels, channel->name, channel->length);
		http_events_channel_delete (channel);
	}

}

static bool http_event_stream_in_channel (const HttpEventStream *stream, const HttpEventChannel *channel) {

	bool found = false;
	for (unsigned int idx = 0; !found && (idx < stream->n_memberships); idx++) {
		found = (stream->memberships[idx].channel == channel);
	}

	return found;

}

static bool http_event_stream_can_join (HttpEventStream *stream) {

	(void) pthread_mutex_lock (&stream->mutex);
	const bool joins = !stream->ready && !stream->reason;
	(void) pthread_mutex_unlock (&stream->mutex);

	return joins && stream->registered;

}

static u8 http_events_channel_join (
	HttpEventsRegistry *registry, HttpEventStream *stream, const char *name, const size_t length
) {

	u8 retval = 1;

	HttpEventChannel *channel = http_events_channel_find (registry, name, length);

	if (channel && http_event_stream_in_channel (stream, channel)) retval = 0;

	else if (stream->n_memberships < HTTP_EVENTS_MAX_CHANNELS) {
		if (!channel) channel = http_events_channel_create (registry, name, length);

		if (channel) {
			http_events_membership_link (channel, stream);
			retval = 0;
		}
	}

	return retval;

}

u8 http_event_stream_join (HttpEventStream *stream, const char *channel) {

	u8 retval = 1;

	const size_t length = http_events_channel_length (channel);
	if (stream && length) {
		HttpEventsRegistry *registry = stream->registry;

		(void) pthread_mutex_lock (&registry->mutex);

		if (http_event_stream_can_join (stream)) {
			retval = http_events_channel_join (registry, stream, channel, length);
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return retval;

}

void http_events_registry_remove (HttpEventsRegistry *registry, HttpEventStream *stream) {

	(void) pthread_mutex_lock (&registry->mutex);

	for (unsigned int idx = 0; idx < stream->n_memberships; idx++) {
		http_events_membership_unlink (registry, &stream->memberships[idx]);
	}

	stream->n_memberships = 0;

	if (stream->registered) {
		if (stream->previous) stream->previous->next = stream->next;
		else registry->first = stream->next;

		if (stream->next) stream->next->previous = stream->previous;

		stream->registered = false;
		registry->count -= 1;
	}

	(void) pthread_mutex_unlock (&registry->mutex);

}

#pragma endregion

#pragma region publish

// every stream of the channel gets the events in the same order: the mutex of the registry is held
static unsigned int http_events_channel_publish (const HttpEventChannel *channel, HttpEventMessage *message) {

	unsigned int taken = 0;

	for (HttpEventMembership *member = channel->first; member; member = member->next) {
		if (http_event_stream_take (member->stream, message)) taken += 1;
	}

	return taken;

}

static HttpEventPublish http_events_registry_publish (
	HttpEventsRegistry *registry, const char *name, const size_t length,
	HttpEventMessage *message, unsigned int *streams
) {

	HttpEventPublish result = HTTP_EVENT_PUBLISH_ERROR;

	(void) pthread_mutex_lock (&registry->mutex);

	if (http_event_message_cost (message) > registry->max_queue) result = HTTP_EVENT_PUBLISH_TOO_LARGE;

	else if (!registry->stopping) {
		const HttpEventChannel *channel = http_events_channel_find (registry, name, length);
		if (channel) *streams = http_events_channel_publish (channel, message);

		result = HTTP_EVENT_PUBLISH_TAKEN;
	}

	(void) pthread_mutex_unlock (&registry->mutex);

	if (result == HTTP_EVENT_PUBLISH_TAKEN) CERVER_STATS_ADD (registry->n_published, 1);

	return result;

}

HttpEventPublish http_cerver_events_publish (
	HttpCerver *http_cerver, const char *channel, const HttpEvent *event, unsigned int *streams
) {

	HttpEventPublish result = HTTP_EVENT_PUBLISH_ERROR;
	unsigned int taken = 0;

	const size_t length = http_events_channel_length (channel);
	if (http_cerver && http_cerver->events && length && event) {
		if (!http_event_is_valid (event)) result = HTTP_EVENT_PUBLISH_INVALID;

		else {
			HttpEventMessage *message = http_event_message_create (event);
			if (message) {
				result = http_events_registry_publish (http_cerver->events, channel, length, message, &taken);

				http_event_message_release (message);
			}
		}
	}

	if (streams) *streams = taken;

	return result;

}

unsigned int http_cerver_events_close (HttpCerver *http_cerver, const char *channel) {

	unsigned int closed = 0;

	const size_t length = http_events_channel_length (channel);
	if (http_cerver && http_cerver->events && length) {
		HttpEventsRegistry *registry = http_cerver->events;

		(void) pthread_mutex_lock (&registry->mutex);

		const HttpEventChannel *found = http_events_channel_find (registry, channel, length);
		for (HttpEventMembership *member = found ? found->first : NULL; member; member = member->next) {
			if (http_event_stream_end (member->stream, HTTP_EVENTS_CLOSE_APPLICATION)) closed += 1;
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return closed;

}

unsigned int http_cerver_events_count (HttpCerver *http_cerver, const char *channel) {

	unsigned int count = 0;

	const size_t length = http_events_channel_length (channel);
	if (http_cerver && http_cerver->events && length) {
		HttpEventsRegistry *registry = http_cerver->events;

		(void) pthread_mutex_lock (&registry->mutex);

		const HttpEventChannel *found = http_events_channel_find (registry, channel, length);
		if (found) count = found->count;

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return count;

}

#pragma endregion
