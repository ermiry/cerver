#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/client/client.h"
#include "cerver/connection/connection.h"
#include "cerver/core/cerver.h"
#include "cerver/handler/events.h"
#include "cerver/handler/internal.h"

#include "cerver/game/lobby.h"

#include "cerver/threads/thread.h"

u8 cerver_event_unregister (Cerver *cerver, const CerverEventType event_type);

// taken only to change the event of a type or to copy it for a trigger, no action runs with it
static pthread_mutex_t cerver_events_mutex = PTHREAD_MUTEX_INITIALIZER;

#pragma region types

// get the description for the current event type
const char *cerver_event_type_description (const CerverEventType type) {

	switch (type) {
		#define XX(num, name, description) case CERVER_EVENT_##name: return #description;
		CERVER_EVENT_MAP(XX)
		#undef XX
	}

	return cerver_event_type_description (CERVER_EVENT_UNKNOWN);

}

#pragma endregion

#pragma region data

static CerverEventData *cerver_event_data_new (void) {

	CerverEventData *event_data = (CerverEventData *) malloc (sizeof (CerverEventData));
	if (event_data) {
		event_data->cerver = NULL;

		event_data->client = NULL;
		event_data->connection = NULL;

		event_data->lobby = NULL;

		event_data->action_args = NULL;
		event_data->delete_action_args = NULL;
		event_data->owns_action_args = false;
		event_data->shared_args = NULL;
	}

	return event_data;

}

#pragma region args

CerverActionArgs *cerver_action_args_create (void *args, Action delete_args) {

	CerverActionArgs *action_args = args ? (CerverActionArgs *) malloc (sizeof (CerverActionArgs)) : NULL;
	if (action_args) {
		action_args->args = args;
		action_args->delete_args = delete_args;
		action_args->references = 1;
	}

	return action_args;

}

CerverActionArgs *cerver_action_args_reference (CerverActionArgs *action_args) {

	if (action_args) (void) __atomic_add_fetch (&action_args->references, 1, __ATOMIC_SEQ_CST);

	return action_args;

}

void cerver_action_args_release (CerverActionArgs *action_args) {

	if (action_args && !__atomic_sub_fetch (&action_args->references, 1, __ATOMIC_SEQ_CST)) {
		if (action_args->delete_args) action_args->delete_args (action_args->args);

		free (action_args);
	}

}

#pragma endregion

void cerver_event_data_delete (CerverEventData *event_data) {

	if (event_data) {
		lobby_release (event_data->lobby);

		cerver_action_args_release (event_data->shared_args);

		free (event_data);
	}

}

static CerverEventData *cerver_event_data_create (
	const Cerver *cerver,
	const Client *client, const Connection *connection,
	Lobby *lobby, const CerverEvent *event
) {

	CerverEventData *event_data = cerver_event_data_new ();
	if (event_data) {
		event_data->cerver = cerver;

		event_data->client = client;
		event_data->connection = connection;

		event_data->lobby = lobby_reference (lobby);

		event_data->action_args = event->work_args;
		event_data->delete_action_args = event->delete_action_args;
		event_data->shared_args = cerver_action_args_reference (event->shared_args);
	}

	return event_data;

}

#pragma endregion

#pragma region events

static CerverEvent *cerver_event_new (void) {

	CerverEvent *cerver_event = (CerverEvent *) malloc (sizeof (CerverEvent));
	if (cerver_event) {
		cerver_event->type = CERVER_EVENT_NONE;

		cerver_event->create_thread = false;
		cerver_event->drop_after_trigger = false;

		cerver_event->work = NULL;
		cerver_event->work_args = NULL;
		cerver_event->delete_action_args = NULL;
		cerver_event->shared_args = NULL;
	}

	return cerver_event;

}

// the arguments are deleted when the last trigger that still runs is done with them
void cerver_event_delete (void *event_ptr) {

	if (event_ptr) {
		CerverEvent *event = (CerverEvent *) event_ptr;

		cerver_action_args_release (event->shared_args);

		free (event);
	}

}

// an event type indexes the events of the cerver
static inline bool cerver_event_type_is_valid (const CerverEventType event_type) {

	return (unsigned int) event_type < CERVER_MAX_EVENTS;

}

// changes the event of a type, NULL for none
// returns the one that it had, that its caller deletes
static CerverEvent *cerver_event_replace (
	Cerver *cerver, const CerverEventType event_type, CerverEvent *event
) {

	(void) pthread_mutex_lock (&cerver_events_mutex);

	CerverEvent *previous = cerver->events[event_type];
	__atomic_store_n (&cerver->events[event_type], event, __ATOMIC_RELEASE);

	(void) pthread_mutex_unlock (&cerver_events_mutex);

	return previous;

}

// copies the event of a type for a trigger, with a reference to its arguments that the trigger releases,
// so its action or another thread can change the event while the trigger runs
// an event that is dropped after its trigger leaves the cerver here, a single trigger runs it
// returns true when the type has an event with an action
static bool cerver_event_take (
	Cerver *cerver, const CerverEventType event_type, CerverEvent *taken
) {

	CerverEvent *dropped = NULL;

	(void) pthread_mutex_lock (&cerver_events_mutex);

	CerverEvent *event = cerver->events[event_type];
	const bool found = event && event->work;
	if (found) {
		*taken = *event;

		// the one that is dropped gives its reference to the trigger
		if (event->drop_after_trigger) {
			dropped = event;
			__atomic_store_n (&cerver->events[event_type], NULL, __ATOMIC_RELEASE);
		}

		else {
			(void) cerver_action_args_reference (taken->shared_args);
		}
	}

	(void) pthread_mutex_unlock (&cerver_events_mutex);

	free (dropped);

	return found;

}

// registers an action to be triggered when the specified event occurs
// if there is an existing action registered to an event, it will be overrided
// a newly allocated CerverEventData structure will be passed to your method
// that should be free using the cerver_event_data_delete () method
// returns 0 on success, 1 on error

u8 cerver_event_register (
	Cerver *cerver,
	const CerverEventType event_type,
	Work work, void *work_args, Action delete_action_args,
	bool create_thread, bool drop_after_trigger
) {

	u8 retval = 1;

	if (cerver && cerver_event_type_is_valid (event_type)) {
		CerverEvent *event = cerver_event_new ();
		if (event) {
			event->type = event_type;

			event->create_thread = create_thread;
			event->drop_after_trigger = drop_after_trigger;

			event->work = work;
			event->work_args = work_args;
			event->delete_action_args = delete_action_args;
			event->shared_args = cerver_action_args_create (work_args, delete_action_args);

			if (work_args && !event->shared_args) {
				free (event);
				return retval;
			}

			// an action that was already registered for that event is removed
			cerver_event_delete (cerver_event_replace (cerver, event_type, event));

			retval = 0;
		}
	}

	return retval;

}

// unregister the action associated with an event
// deletes the action args using the delete_action_args () if NOT NULL
// returns 0 on success, 1 on error or if event is NOT registered
u8 cerver_event_unregister (
	Cerver *cerver, const CerverEventType event_type
) {

	u8 retval = 1;

	if (cerver && cerver_event_type_is_valid (event_type)) {
		CerverEvent *event = cerver_event_replace (cerver, event_type, NULL);
		if (event) {
			cerver_event_delete (event);

			retval = 0;
		}
	}

	return retval;

}

// runs the action of an event that was taken from its cerver
static void cerver_event_run (
	const CerverEvent *event,
	const Cerver *cerver,
	const Client *client, const Connection *connection,
	Lobby *lobby
) {

	CerverEventData *event_data = cerver_event_data_create (
		cerver, client, connection, lobby, event
	);

	// the event was dropped while its action can still run in its thread:
	// the reference of this trigger is the last one to the arguments
	if (event_data && event->drop_after_trigger) {
		event_data->owns_action_args = true;
	}

	// the thread is counted, so the cerver teardown waits for it;
	// a thread that could not be created leaves its data to be released here
	if (event->create_thread) {
		if (thread_group_create (
			(ThreadGroup *) &cerver->event_threads,
			event->work, event_data
		)) {
			cerver_event_data_delete (event_data);
		}
	}

	else {
		(void) event->work (event_data);
	}

}

// triggers all the actions that are registred to an event
void cerver_event_trigger (
	const CerverEventType event_type,
	const Cerver *cerver,
	const Client *client, const Connection *connection
) {

	cerver_event_trigger_lobby (event_type, cerver, client, connection, NULL);

}

// triggers the actions of a lobby event, the event data keeps a reference to the lobby
void cerver_event_trigger_lobby (
	const CerverEventType event_type,
	const Cerver *cerver,
	const Client *client, const Connection *connection,
	Lobby *lobby
) {

	if (cerver && cerver_event_type_is_valid (event_type)) {
		// most of the types do not have an event, they are not locked
		CerverEvent event;
		if (
			__atomic_load_n (&cerver->events[event_type], __ATOMIC_ACQUIRE)
			&& cerver_event_take ((Cerver *) cerver, event_type, &event)
		) {
			cerver_event_run (&event, cerver, client, connection, lobby);

			cerver_action_args_release (event.shared_args);
		}
	}

}

#pragma endregion
