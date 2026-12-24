#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include <pthread.h>

#include <cerver/core/cerver.h>
#include <cerver/handler/errors.h>
#include <cerver/handler/events.h>

#include "../test.h"

#define EVENTS_NAME					"events-cerver"
#define EVENTS_PORT					7490

#define EVENTS_TYPE					CERVER_EVENT_CLIENT_NEW_CONNECTION

#define EVENTS_ERROR_TYPE			CERVER_ERROR_PACKET_ERROR

#define EVENTS_THREADS				4
#define EVENTS_ROUNDS				2000

static unsigned int events_actions = 0;
static unsigned int events_args_created = 0;
static unsigned int events_args_deleted = 0;

static Cerver *events_cerver_create (void) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_CUSTOM, EVENTS_NAME, EVENTS_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	__atomic_store_n (&events_actions, 0, __ATOMIC_SEQ_CST);
	events_args_created = 0;
	__atomic_store_n (&events_args_deleted, 0, __ATOMIC_SEQ_CST);

	return cerver;

}

static unsigned int *events_args_create (void) {

	unsigned int *args = (unsigned int *) malloc (sizeof (unsigned int));
	test_check_ptr (args);
	*args = events_args_created;
	events_args_created += 1;

	return args;

}

static void events_args_delete (void *args) {

	free (args);

	test_counter_add (&events_args_deleted);

}

static void *events_action (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	// the arguments live while the action runs
	test_check (*((const unsigned int *) event_data->action_args) < EVENTS_ROUNDS, "bad arguments");
	test_counter_add (&events_actions);

	cerver_event_data_delete (event_data);

	return NULL;

}

// takes its own event out of the cerver, and uses its arguments after that
static void *events_action_unregister (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_check_unsigned_eq (cerver_event_unregister ((Cerver *) event_data->cerver, EVENTS_TYPE), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&events_args_deleted, __ATOMIC_SEQ_CST), 0, NULL);

	return events_action (event_data);

}

static void test_events_own_unregister (void) {

	Cerver *cerver = events_cerver_create ();

	test_check_unsigned_eq (cerver_event_register (
		cerver, EVENTS_TYPE, events_action_unregister, events_args_create (), events_args_delete, false, false
	), 0, NULL);

	cerver_event_trigger (EVENTS_TYPE, cerver, NULL, NULL);
	cerver_event_trigger (EVENTS_TYPE, cerver, NULL, NULL);

	test_check_unsigned_eq (events_actions, 1, NULL);
	test_check_unsigned_eq (events_args_deleted, 1, NULL);
	test_check_unsigned_eq (cerver_event_unregister (cerver, EVENTS_TYPE), 1, NULL);

	cerver_delete (cerver);

}

// the event of a type that is dropped is out of the cerver while its action runs: its own trigger does nothing
static void *events_action_trigger (void *event_data_ptr) {

	const CerverEventData *event_data = (const CerverEventData *) event_data_ptr;

	cerver_event_trigger (EVENTS_TYPE, event_data->cerver, NULL, NULL);

	return events_action (event_data_ptr);

}

static void test_events_drop_trigger (void) {

	Cerver *cerver = events_cerver_create ();

	test_check_unsigned_eq (cerver_event_register (
		cerver, EVENTS_TYPE, events_action_trigger, events_args_create (), events_args_delete, false, true
	), 0, NULL);

	cerver_event_trigger (EVENTS_TYPE, cerver, NULL, NULL);

	test_check_unsigned_eq (events_actions, 1, "the event was triggered again by its action");
	test_check_unsigned_eq (events_args_deleted, 1, NULL);

	cerver_delete (cerver);

}

// the action of an event that is dropped can register another one
static void *events_action_register (void *event_data_ptr) {

	const CerverEventData *event_data = (const CerverEventData *) event_data_ptr;

	test_check_unsigned_eq (cerver_event_register (
		(Cerver *) event_data->cerver, EVENTS_TYPE,
		events_action, events_args_create (), events_args_delete, false, false
	), 0, NULL);

	return events_action (event_data_ptr);

}

static void test_events_drop_register (void) {

	Cerver *cerver = events_cerver_create ();

	test_check_unsigned_eq (cerver_event_register (
		cerver, EVENTS_TYPE, events_action_register, events_args_create (), events_args_delete, false, true
	), 0, NULL);

	cerver_event_trigger (EVENTS_TYPE, cerver, NULL, NULL);
	cerver_event_trigger (EVENTS_TYPE, cerver, NULL, NULL);

	test_check_unsigned_eq (events_actions, 2, "the event of the action was lost");
	test_check_unsigned_eq (cerver_event_unregister (cerver, EVENTS_TYPE), 0, NULL);
	test_check_unsigned_eq (events_args_deleted, 2, NULL);

	cerver_delete (cerver);

}

static void *events_trigger_thread (void *cerver_ptr) {

	for (unsigned int i = 0; i < EVENTS_ROUNDS; i++) {
		cerver_event_trigger (EVENTS_TYPE, (const Cerver *) cerver_ptr, NULL, NULL);
	}

	return NULL;

}

static void events_threads_start (pthread_t *threads, Cerver *cerver) {

	for (unsigned int i = 0; i < EVENTS_THREADS; i++) {
		test_check_int_eq (pthread_create (&threads[i], NULL, events_trigger_thread, cerver), 0, NULL);
	}

}

static void events_threads_join (const pthread_t *threads) {

	for (unsigned int i = 0; i < EVENTS_THREADS; i++) (void) pthread_join (threads[i], NULL);

}

// the event changes while other threads trigger it
static void test_events_threads (void) {

	Cerver *cerver = events_cerver_create ();

	pthread_t threads[EVENTS_THREADS];
	events_threads_start (threads, cerver);

	for (unsigned int i = 0; i < EVENTS_ROUNDS; i++) {
		test_check_unsigned_eq (cerver_event_register (
			cerver, EVENTS_TYPE, events_action, events_args_create (), events_args_delete, false, (i % 2) != 0
		), 0, NULL);

		if (i % 3) (void) cerver_event_unregister (cerver, EVENTS_TYPE);
	}

	events_threads_join (threads);

	cerver_delete (cerver);

	test_check_unsigned_eq (events_args_deleted, events_args_created, "the arguments are deleted once");

}

// an event that is dropped after its trigger runs once, no matter how many threads trigger it
static void test_events_drop (void) {

	Cerver *cerver = events_cerver_create ();

	test_check_unsigned_eq (cerver_event_register (
		cerver, EVENTS_TYPE, events_action, events_args_create (), events_args_delete, false, true
	), 0, NULL);

	pthread_t threads[EVENTS_THREADS];
	events_threads_start (threads, cerver);
	events_threads_join (threads);

	test_check_unsigned_eq (events_actions, 1, NULL);
	test_check_unsigned_eq (events_args_deleted, 1, NULL);

	cerver_delete (cerver);

}

static void *errors_action (void *event_data_ptr) {

	CerverErrorEventData *event_data = (CerverErrorEventData *) event_data_ptr;

	// the arguments live while the action runs
	test_check (*((const unsigned int *) event_data->action_args) < EVENTS_ROUNDS, "bad arguments");
	test_counter_add (&events_actions);

	cerver_error_event_data_delete (event_data);

	return NULL;

}

// takes its own error event out of the cerver, and uses its arguments after that
static void *errors_action_unregister (void *event_data_ptr) {

	CerverErrorEventData *event_data = (CerverErrorEventData *) event_data_ptr;

	test_check_unsigned_eq (cerver_error_event_unregister ((Cerver *) event_data->cerver, EVENTS_ERROR_TYPE), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&events_args_deleted, __ATOMIC_SEQ_CST), 0, NULL);

	return errors_action (event_data);

}

static void test_errors_own_unregister (void) {

	Cerver *cerver = events_cerver_create ();

	test_check_unsigned_eq (cerver_error_event_register (
		cerver, EVENTS_ERROR_TYPE, errors_action_unregister, events_args_create (), events_args_delete, false, false
	), 0, NULL);

	cerver_error_event_trigger (EVENTS_ERROR_TYPE, cerver, NULL, NULL, EVENTS_NAME);
	cerver_error_event_trigger (EVENTS_ERROR_TYPE, cerver, NULL, NULL, EVENTS_NAME);

	test_check_unsigned_eq (events_actions, 1, NULL);
	test_check_unsigned_eq (events_args_deleted, 1, NULL);
	test_check_unsigned_eq (cerver_error_event_unregister (cerver, EVENTS_ERROR_TYPE), 1, NULL);

	cerver_delete (cerver);

}

// the error event of a type that is dropped is out of the cerver while its action runs: its own trigger does nothing
static void *errors_action_trigger (void *event_data_ptr) {

	const CerverErrorEventData *event_data = (const CerverErrorEventData *) event_data_ptr;

	cerver_error_event_trigger (EVENTS_ERROR_TYPE, event_data->cerver, NULL, NULL, EVENTS_NAME);

	return errors_action (event_data_ptr);

}

static void test_errors_drop_trigger (void) {

	Cerver *cerver = events_cerver_create ();

	test_check_unsigned_eq (cerver_error_event_register (
		cerver, EVENTS_ERROR_TYPE, errors_action_trigger, events_args_create (), events_args_delete, false, true
	), 0, NULL);

	cerver_error_event_trigger (EVENTS_ERROR_TYPE, cerver, NULL, NULL, EVENTS_NAME);

	test_check_unsigned_eq (events_actions, 1, "the error event was triggered again by its action");
	test_check_unsigned_eq (events_args_deleted, 1, NULL);

	cerver_delete (cerver);

}

// the action of an event that is dropped can register another one
static void *errors_action_register (void *event_data_ptr) {

	const CerverErrorEventData *event_data = (const CerverErrorEventData *) event_data_ptr;

	test_check_unsigned_eq (cerver_error_event_register (
		(Cerver *) event_data->cerver, EVENTS_ERROR_TYPE,
		errors_action, events_args_create (), events_args_delete, false, false
	), 0, NULL);

	return errors_action (event_data_ptr);

}

static void test_errors_drop_register (void) {

	Cerver *cerver = events_cerver_create ();

	test_check_unsigned_eq (cerver_error_event_register (
		cerver, EVENTS_ERROR_TYPE, errors_action_register, events_args_create (), events_args_delete, false, true
	), 0, NULL);

	cerver_error_event_trigger (EVENTS_ERROR_TYPE, cerver, NULL, NULL, EVENTS_NAME);
	cerver_error_event_trigger (EVENTS_ERROR_TYPE, cerver, NULL, NULL, EVENTS_NAME);

	test_check_unsigned_eq (events_actions, 2, "the error event of the action was lost");
	test_check_unsigned_eq (cerver_error_event_unregister (cerver, EVENTS_ERROR_TYPE), 0, NULL);
	test_check_unsigned_eq (events_args_deleted, 2, NULL);

	cerver_delete (cerver);

}

static void *errors_trigger_thread (void *cerver_ptr) {

	for (unsigned int i = 0; i < EVENTS_ROUNDS; i++) {
		cerver_error_event_trigger (EVENTS_ERROR_TYPE, (const Cerver *) cerver_ptr, NULL, NULL, EVENTS_NAME);
	}

	return NULL;

}

static void errors_threads_start (pthread_t *threads, Cerver *cerver) {

	for (unsigned int i = 0; i < EVENTS_THREADS; i++) {
		test_check_int_eq (pthread_create (&threads[i], NULL, errors_trigger_thread, cerver), 0, NULL);
	}

}

static void errors_threads_join (const pthread_t *threads) {

	for (unsigned int i = 0; i < EVENTS_THREADS; i++) (void) pthread_join (threads[i], NULL);

}

// the error event changes while other threads trigger it
static void test_errors_threads (void) {

	Cerver *cerver = events_cerver_create ();

	pthread_t threads[EVENTS_THREADS];
	errors_threads_start (threads, cerver);

	for (unsigned int i = 0; i < EVENTS_ROUNDS; i++) {
		test_check_unsigned_eq (cerver_error_event_register (
			cerver, EVENTS_ERROR_TYPE, errors_action, events_args_create (), events_args_delete, false, (i % 2) != 0
		), 0, NULL);

		if (i % 3) (void) cerver_error_event_unregister (cerver, EVENTS_ERROR_TYPE);
	}

	errors_threads_join (threads);

	cerver_delete (cerver);

	test_check_unsigned_eq (events_args_deleted, events_args_created, "the arguments are deleted once");

}

// an error event that is dropped after its trigger runs once, no matter how many threads trigger it
static void test_errors_drop (void) {

	Cerver *cerver = events_cerver_create ();

	test_check_unsigned_eq (cerver_error_event_register (
		cerver, EVENTS_ERROR_TYPE, errors_action, events_args_create (), events_args_delete, false, true
	), 0, NULL);

	pthread_t threads[EVENTS_THREADS];
	errors_threads_start (threads, cerver);
	errors_threads_join (threads);

	test_check_unsigned_eq (events_actions, 1, NULL);
	test_check_unsigned_eq (events_args_deleted, 1, NULL);

	cerver_delete (cerver);

}

int main (void) {

	(void) printf ("Testing EVENTS...\n");

	test_events_own_unregister ();
	test_events_threads ();
	test_events_drop ();
	test_events_drop_trigger ();
	test_events_drop_register ();

	test_errors_own_unregister ();
	test_errors_threads ();
	test_errors_drop ();
	test_errors_drop_trigger ();
	test_errors_drop_register ();

	(void) printf ("\nDone with EVENTS tests!\n\n");

	return 0;

}
