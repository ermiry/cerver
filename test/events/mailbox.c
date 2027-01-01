#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <pthread.h>
#include <sched.h>

#include <cerver/types/types.h>

#include <cerver/events/events.h>

#include "cerver/events/internal.h"

#include "../handler.h"
#include "../test.h"
#include "events.h"

// the places of the mailboxes of the tests: a small one that fills, and one with room for more than a batch
#define MAILBOX_TEST_CAPACITY				8
#define MAILBOX_TEST_CAPACITY_LARGE			1024

// what a loop receives from a mailbox in one step, and more than two of them
#define MAILBOX_TEST_BATCH					256
#define MAILBOX_TEST_BURST					600

// the threads that send, and what each one sends
#define MAILBOX_TEST_SENDERS				4
#define MAILBOX_TEST_MESSAGES				20000

// the message that closes the mailbox of the test of the close when it is received
#define MAILBOX_TEST_CLOSE_AT				1000

// the seconds that a test waits for what its loop does
#define MAILBOX_TEST_WAIT					16

// a step that only looks
#define MAILBOX_TEST_LOOK					0

// the value of a message: who sent it and its number
#define MAILBOX_TEST_SENDER_SHIFT			32
#define MAILBOX_TEST_NUMBER_MASK			0xFFFFFFFFULL

typedef struct MailboxTest {

	EventLoop *loop;
	EventMailbox *mailbox;

	pthread_t thread;

	// what was received and what was discarded; atomic
	unsigned int received;
	unsigned int discarded;

	// what each thread sent that the mailbox took; atomic
	unsigned int accepted[MAILBOX_TEST_SENDERS];
	// the times that it was full for one of them; atomic
	unsigned int full;

	// the times that each message came back, received or discarded; of the thread of the loop and, after it
	// ended, of the one of the test
	u8 seen[MAILBOX_TEST_SENDERS][MAILBOX_TEST_MESSAGES];
	// the number of the next message of each thread
	u32 next[MAILBOX_TEST_SENDERS];
	bool ordered;
	bool in_loop;
	bool bad_data;

	// the mailbox is closed by the method that receives this many
	unsigned int close_at;
	// it left its loop, or was deleted, inside the method that closed it
	bool left_early;

} MailboxTest;

typedef struct MailboxSender {

	MailboxTest *test;
	unsigned int id;
	pthread_t thread;

} MailboxSender;

static MailboxTest mailbox_test;

static void mailbox_test_seen (MailboxTest *test, const void *data, const u64 value) {

	const unsigned int sender = (unsigned int) (value >> MAILBOX_TEST_SENDER_SHIFT);
	const u32 number = (u32) (value & MAILBOX_TEST_NUMBER_MASK);

	if (data != (const void *) test) test->bad_data = true;

	if ((sender < MAILBOX_TEST_SENDERS) && (number < MAILBOX_TEST_MESSAGES)) {
		test->seen[sender][number] += 1;

		// the messages of a thread arrive in the order that it sent them
		if (number != test->next[sender]) test->ordered = false;
		test->next[sender] = number + 1;
	}

	else {
		test->bad_data = true;
	}

}

static void mailbox_test_received (void *owner, void *data, const u64 value) {

	MailboxTest *test = (MailboxTest *) owner;

	if (!event_loop_is_current (test->loop)) test->in_loop = false;

	mailbox_test_seen (test, data, value);

	const unsigned int received = __atomic_add_fetch (&test->received, 1, __ATOMIC_SEQ_CST);

	// the mailbox is still in use while its method runs: it leaves, and can be deleted, only after it returns
	if (test->close_at && (received == test->close_at)) {
		event_mailbox_close (test->mailbox);

		if (event_mailbox_is_removed (test->mailbox) || !event_mailbox_delete (test->mailbox)) test->left_early = true;
	}

}

static void mailbox_test_discarded (void *owner, void *data, const u64 value) {

	MailboxTest *test = (MailboxTest *) owner;

	mailbox_test_seen (test, data, value);

	(void) __atomic_add_fetch (&test->discarded, 1, __ATOMIC_SEQ_CST);

}

// io_uring is not available where its system calls are not allowed: its tests are skipped there, unless the
// backend of the tests was asked to be that one
static bool mailbox_test_start (const CerverEventsBackend backend, const unsigned int capacity) {

	MailboxTest *test = &mailbox_test;

	(void) memset (test, 0, sizeof (MailboxTest));

	test->ordered = true;
	test->in_loop = true;

	test->loop = event_loop_create_alone (backend);

	if (!test->loop && (backend == CERVER_EVENTS_BACKEND_URING) && !test_backend_is (TEST_BACKEND_URING)) {
		(void) printf ("\nio_uring is not available, a test of the mailboxes with it is skipped\n");
	}

	else {
		test_check_ptr (test->loop);
	}

	if (test->loop) {
		test->mailbox = event_mailbox_create (
			test->loop, capacity, mailbox_test_received, mailbox_test_discarded, test
		);

		test_check_ptr (test->mailbox);
	}

	return test->loop != NULL;

}

static u64 mailbox_test_value (const unsigned int sender, const u32 number) {

	return ((u64) sender << MAILBOX_TEST_SENDER_SHIFT) | number;

}

static EventMailboxResult mailbox_test_send (const u32 number) {

	return event_mailbox_send (mailbox_test.mailbox, &mailbox_test, mailbox_test_value (0, number));

}

static void mailbox_test_step (void) {

	test_check_int_gt (event_loop_step (mailbox_test.loop, MAILBOX_TEST_LOOK), -1);

}

// the loop ends in this thread, and its mailbox with it
static void mailbox_test_end (void) {

	MailboxTest *test = &mailbox_test;

	event_loop_finish (test->loop);
	event_loop_run (test->loop);

	test_check_true (event_mailbox_is_removed (test->mailbox));
	test_check_unsigned_eq (event_loop_sources (test->loop), 0, NULL);
	test_check_unsigned_eq (event_mailbox_delete (test->mailbox), 0, NULL);

	event_loop_delete (test->loop);

	test_check_true (test->ordered);
	test_check_true (test->in_loop);
	test_check_true (!test->bad_data);

}

static void *mailbox_test_thread (void *loop_ptr) {

	event_loop_run ((EventLoop *) loop_ptr);

	return NULL;

}

// a mailbox that is full tells who sends: nothing is taken and nothing is dropped; what it has is received in
// its order, and it takes again
static void test_mailbox_full (const CerverEventsBackend backend) {

	MailboxTest *test = &mailbox_test;

	if (mailbox_test_start (backend, MAILBOX_TEST_CAPACITY)) {
		test_check_unsigned_eq (event_mailbox_capacity (test->mailbox), MAILBOX_TEST_CAPACITY, NULL);

		for (u32 number = 0; number < MAILBOX_TEST_CAPACITY; number++) {
			test_check_unsigned_eq (mailbox_test_send (number), EVENT_MAILBOX_RESULT_NONE, NULL);
		}

		test_check_unsigned_eq (mailbox_test_send (MAILBOX_TEST_CAPACITY), EVENT_MAILBOX_RESULT_FULL, NULL);
		test_check_unsigned_eq (mailbox_test_send (MAILBOX_TEST_CAPACITY), EVENT_MAILBOX_RESULT_FULL, NULL);

		test_check_true (event_mailbox_sent (test->mailbox) == MAILBOX_TEST_CAPACITY);
		test_check_true (event_mailbox_full (test->mailbox) == 2);
		test_check_unsigned_eq (test->received, 0, NULL);

		mailbox_test_step ();

		test_check_unsigned_eq (test->received, MAILBOX_TEST_CAPACITY, NULL);

		// the one that was refused is sent again by who has it
		test_check_unsigned_eq (mailbox_test_send (MAILBOX_TEST_CAPACITY), EVENT_MAILBOX_RESULT_NONE, NULL);

		mailbox_test_step ();

		test_check_unsigned_eq (test->received, MAILBOX_TEST_CAPACITY + 1, NULL);
		test_check_unsigned_eq (test->discarded, 0, NULL);

		mailbox_test_end ();
	}

}

// the bell rings once for all that is sent before its loop looks: the source of the mailbox is never given
// twice. What does not fit in a batch rings again, so the loop does its other work between them
static void test_mailbox_bell (const CerverEventsBackend backend) {

	MailboxTest *test = &mailbox_test;

	if (mailbox_test_start (backend, MAILBOX_TEST_CAPACITY_LARGE)) {
		// the bell of its creation: its loop puts it in its list
		test_check_true (event_mailbox_rings (test->mailbox) == 1);

		u32 number = 0;
		for (; number < 3; number++) test_check_unsigned_eq (mailbox_test_send (number), EVENT_MAILBOX_RESULT_NONE, NULL);

		// it was already on its way
		test_check_true (event_mailbox_rings (test->mailbox) == 1);

		mailbox_test_step ();
		test_check_unsigned_eq (test->received, 3, NULL);

		// nothing more: a step gives nothing
		mailbox_test_step ();
		test_check_true (event_mailbox_rings (test->mailbox) == 1);

		for (; number < (3 + MAILBOX_TEST_BURST); number++) {
			test_check_unsigned_eq (mailbox_test_send (number), EVENT_MAILBOX_RESULT_NONE, NULL);
		}

		test_check_true (event_mailbox_rings (test->mailbox) == 2);

		mailbox_test_step ();
		test_check_unsigned_eq (test->received, 3 + MAILBOX_TEST_BATCH, NULL);
		test_check_true (event_mailbox_rings (test->mailbox) == 3);

		mailbox_test_step ();
		test_check_unsigned_eq (test->received, 3 + (2 * MAILBOX_TEST_BATCH), NULL);
		test_check_true (event_mailbox_rings (test->mailbox) == 4);

		mailbox_test_step ();
		test_check_unsigned_eq (test->received, 3 + MAILBOX_TEST_BURST, NULL);
		test_check_true (event_mailbox_rings (test->mailbox) == 4);

		mailbox_test_end ();
	}

}

// sends its messages until the mailbox takes each one, or until it is closed
static void *mailbox_sender_thread (void *sender_ptr) {

	MailboxSender *sender = (MailboxSender *) sender_ptr;
	MailboxTest *test = sender->test;

	bool closed = false;

	for (u32 number = 0; (number < MAILBOX_TEST_MESSAGES) && !closed; number++) {
		EventMailboxResult result = EVENT_MAILBOX_RESULT_FULL;

		while (result == EVENT_MAILBOX_RESULT_FULL) {
			result = event_mailbox_send (test->mailbox, test, mailbox_test_value (sender->id, number));

			if (result == EVENT_MAILBOX_RESULT_FULL) {
				(void) __atomic_add_fetch (&test->full, 1, __ATOMIC_SEQ_CST);

				(void) sched_yield ();
			}
		}

		if (result == EVENT_MAILBOX_RESULT_NONE) (void) __atomic_add_fetch (&test->accepted[sender->id], 1, __ATOMIC_SEQ_CST);
		else closed = true;
	}

	return NULL;

}

static void mailbox_senders_start (MailboxSender *senders) {

	for (unsigned int idx = 0; idx < MAILBOX_TEST_SENDERS; idx++) {
		senders[idx].test = &mailbox_test;
		senders[idx].id = idx;

		test_check_int_eq (pthread_create (&senders[idx].thread, NULL, mailbox_sender_thread, &senders[idx]), 0, NULL);
	}

}

static unsigned int mailbox_senders_join (MailboxSender *senders) {

	unsigned int accepted = 0;

	for (unsigned int idx = 0; idx < MAILBOX_TEST_SENDERS; idx++) {
		test_check_int_eq (pthread_join (senders[idx].thread, NULL), 0, NULL);

		accepted += __atomic_load_n (&mailbox_test.accepted[idx], __ATOMIC_SEQ_CST);
	}

	return accepted;

}

// what the mailbox took of each thread came back once, received or discarded, and nothing else did
static void mailbox_test_check_seen (void) {

	const MailboxTest *test = &mailbox_test;

	unsigned int wrong = 0;

	for (unsigned int sender = 0; sender < MAILBOX_TEST_SENDERS; sender++) {
		const unsigned int accepted = test->accepted[sender];

		for (unsigned int number = 0; number < MAILBOX_TEST_MESSAGES; number++) {
			if (test->seen[sender][number] != ((number < accepted) ? 1 : 0)) wrong += 1;
		}
	}

	test_check_unsigned_eq (wrong, 0, NULL);

}

// the loop of the test ends in its thread
static void mailbox_test_end_thread (void) {

	MailboxTest *test = &mailbox_test;

	event_loop_finish (test->loop);

	test_check_int_eq (pthread_join (test->thread, NULL), 0, NULL);

	test_check_true (event_mailbox_is_removed (test->mailbox));
	test_check_unsigned_eq (event_mailbox_delete (test->mailbox), 0, NULL);

	event_loop_delete (test->loop);

	test_check_true (test->ordered);
	test_check_true (test->in_loop);
	test_check_true (!test->bad_data);

}

// many threads send to a small mailbox while its loop receives: every message arrives once, the ones of each
// thread in their order, and the mailbox was full for some of them
static void test_mailbox_threads (const CerverEventsBackend backend) {

	MailboxTest *test = &mailbox_test;
	MailboxSender senders[MAILBOX_TEST_SENDERS];

	if (mailbox_test_start (backend, MAILBOX_TEST_CAPACITY)) {
		test_check_int_eq (pthread_create (&test->thread, NULL, mailbox_test_thread, test->loop), 0, NULL);

		mailbox_senders_start (senders);

		const unsigned int accepted = mailbox_senders_join (senders);
		test_check_unsigned_eq (accepted, MAILBOX_TEST_SENDERS * MAILBOX_TEST_MESSAGES, NULL);

		test_check_unsigned_eq (
			test_wait_counter (&test->received, accepted, MAILBOX_TEST_WAIT * test_time_scale ()), accepted, NULL
		);

		test_check_true (event_mailbox_sent (test->mailbox) == accepted);
		test_check_true (event_mailbox_full (test->mailbox) == __atomic_load_n (&test->full, __ATOMIC_SEQ_CST));

		// its bell rang less than once for each message: it does not ring while it is on its way
		test_check_true (event_mailbox_rings (test->mailbox) <= ((u64) accepted + 1));

		mailbox_test_end_thread ();

		test_check_unsigned_eq (test->discarded, 0, NULL);

		mailbox_test_check_seen ();
	}

}

// waits until the mailbox took a message of any of the threads that send: with its loop not running yet, the
// others can fill it before the first one sends
static bool mailbox_test_wait_sent (void) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (MAILBOX_TEST_WAIT * test_time_scale ());

	while (!event_mailbox_sent (mailbox_test.mailbox) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
	}

	return event_mailbox_sent (mailbox_test.mailbox) > 0;

}

// a mailbox that is closed with messages inside while other threads send: who sends is told that it is closed,
// and each message that it had taken is discarded once, by its loop or when it is deleted
static void test_mailbox_close_sending (const CerverEventsBackend backend) {

	MailboxTest *test = &mailbox_test;
	MailboxSender senders[MAILBOX_TEST_SENDERS];

	if (mailbox_test_start (backend, MAILBOX_TEST_CAPACITY_LARGE)) {
		test->close_at = MAILBOX_TEST_CLOSE_AT;

		// the mailbox has messages before its loop starts: it closes with them inside
		mailbox_senders_start (senders);

		test_check_true (mailbox_test_wait_sent ());

		test_check_int_eq (pthread_create (&test->thread, NULL, mailbox_test_thread, test->loop), 0, NULL);

		const unsigned int accepted = mailbox_senders_join (senders);

		test_check_true (accepted >= MAILBOX_TEST_CLOSE_AT);
		test_check_true (accepted < (MAILBOX_TEST_SENDERS * MAILBOX_TEST_MESSAGES));

		test_check_unsigned_eq (
			event_mailbox_send (test->mailbox, test, mailbox_test_value (0, 0)), EVENT_MAILBOX_RESULT_CLOSED, NULL
		);

		mailbox_test_end_thread ();

		test_check_unsigned_eq (test->received, MAILBOX_TEST_CLOSE_AT, NULL);
		test_check_unsigned_eq (test->received + test->discarded, accepted, NULL);
		test_check_true (!test->left_early);

		mailbox_test_check_seen ();
	}

}

// a mailbox that is closed with its bell on its way leaves its loop when its bell arrives, not before: a
// source in the queue of its loop is never released
static void test_mailbox_close_ringing (const CerverEventsBackend backend) {

	MailboxTest *test = &mailbox_test;

	if (mailbox_test_start (backend, MAILBOX_TEST_CAPACITY)) {
		mailbox_test_step ();

		for (u32 number = 0; number < 5; number++) {
			test_check_unsigned_eq (mailbox_test_send (number), EVENT_MAILBOX_RESULT_NONE, NULL);
		}

		test_check_true (event_mailbox_rings (test->mailbox) == 2);

		event_mailbox_close (test->mailbox);

		test_check_true (!event_mailbox_is_removed (test->mailbox));
		test_check_unsigned_eq (event_mailbox_delete (test->mailbox), 1, NULL);
		test_check_unsigned_eq (mailbox_test_send (5), EVENT_MAILBOX_RESULT_CLOSED, NULL);
		test_check_unsigned_eq (test->discarded, 0, NULL);

		mailbox_test_step ();

		test_check_true (event_mailbox_is_removed (test->mailbox));
		test_check_unsigned_eq (test->received, 0, NULL);
		test_check_unsigned_eq (test->discarded, 5, NULL);

		// closed twice is closed once
		event_mailbox_close (test->mailbox);
		test_check_unsigned_eq (test->discarded, 5, NULL);

		mailbox_test_end ();
	}

	// closed by the method that receives, with more inside: it is not removed inside its method, it leaves when
	// the method returns, and what was left is discarded
	if (mailbox_test_start (backend, MAILBOX_TEST_CAPACITY)) {
		mailbox_test_step ();

		test->close_at = 2;

		for (u32 number = 0; number < 5; number++) {
			test_check_unsigned_eq (mailbox_test_send (number), EVENT_MAILBOX_RESULT_NONE, NULL);
		}

		mailbox_test_step ();

		test_check_true (!test->left_early);
		test_check_true (event_mailbox_is_removed (test->mailbox));
		test_check_unsigned_eq (test->received, 2, NULL);
		test_check_unsigned_eq (test->discarded, 3, NULL);
		test_check_unsigned_eq (mailbox_test_send (5), EVENT_MAILBOX_RESULT_CLOSED, NULL);

		mailbox_test_end ();
	}

	// with its bell down it leaves at once
	if (mailbox_test_start (backend, MAILBOX_TEST_CAPACITY)) {
		mailbox_test_step ();

		event_mailbox_close (test->mailbox);

		test_check_true (event_mailbox_is_removed (test->mailbox));
		test_check_unsigned_eq (mailbox_test_send (0), EVENT_MAILBOX_RESULT_CLOSED, NULL);

		mailbox_test_end ();
	}

}

// a loop that ends closes its mailboxes, also one whose first bell it never took; and it takes no new ones
static void test_mailbox_loop_ends (const CerverEventsBackend backend) {

	MailboxTest *test = &mailbox_test;

	if (mailbox_test_start (backend, MAILBOX_TEST_CAPACITY)) {
		for (u32 number = 0; number < MAILBOX_TEST_CAPACITY; number++) {
			test_check_unsigned_eq (mailbox_test_send (number), EVENT_MAILBOX_RESULT_NONE, NULL);
		}

		event_loop_finish (test->loop);

		test_check_null_ptr (event_mailbox_create (
			test->loop, MAILBOX_TEST_CAPACITY, mailbox_test_received, mailbox_test_discarded, test
		));

		mailbox_test_end ();

		// what it had was received or discarded, nothing was lost
		test_check_unsigned_eq (test->received + test->discarded, MAILBOX_TEST_CAPACITY, NULL);
	}

}

static void mailbox_tests_backend (const CerverEventsBackend backend) {

	test_mailbox_full (backend);
	test_mailbox_bell (backend);
	test_mailbox_threads (backend);
	test_mailbox_close_sending (backend);
	test_mailbox_close_ringing (backend);
	test_mailbox_loop_ends (backend);

}

void events_tests_mailbox (void) {

	(void) printf ("\nTesting MAILBOX...\n");

	if (!test_backend_is (TEST_BACKEND_EPOLL)) mailbox_tests_backend (CERVER_EVENTS_BACKEND_URING);

	if (!test_backend_is (TEST_BACKEND_URING)) mailbox_tests_backend (CERVER_EVENTS_BACKEND_EPOLL);

	(void) printf ("Done!\n");

}
