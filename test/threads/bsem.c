#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include <pthread.h>

#include <cerver/threads/bsem.h>

#include "../test.h"

#define BSEM_TEST_THREADS				4
#define BSEM_TEST_ROUNDS				2000

static bsem *test_bsem_create (void) {

	bsem *b = bsem_new ();

	test_check_ptr (b);
	test_check_null_ptr (b->cond);
	test_check_null_ptr (b->mutex);
	test_check_int_eq (b->v, 0, NULL);

	return b;

}

static void test_bsem_init_zero (void) {

	bsem *b = test_bsem_create ();

	bsem_init (b, 0);

	test_check_ptr (b->mutex);
	test_check_ptr (b->cond);
	test_check_int_eq (b->v, 0, NULL);

	bsem_delete (b);

}

static void test_bsem_init_one (void) {

	bsem *b = test_bsem_create ();

	bsem_init (b, 1);

	test_check_ptr (b->mutex);
	test_check_ptr (b->cond);
	test_check_int_eq (b->v, 1, NULL);

	bsem_delete (b);

}

static void test_bsem_init_bad (void) {

	bsem *b = test_bsem_create ();

	bsem_init (b, 2);

	test_check_null_ptr (b->mutex);
	test_check_null_ptr (b->cond);
	test_check_int_eq (b->v, 0, NULL);

	bsem_delete (b);

}

static void test_bsem_post (void) {

	bsem *b = test_bsem_create ();

	bsem_init (b, 0);

	test_check_ptr (b->mutex);
	test_check_ptr (b->cond);
	test_check_int_eq (b->v, 0, NULL);

	bsem_post (b);
	test_check_int_eq (b->v, 1, NULL);

	bsem_delete (b);

}

static void test_bsem_post_all (void) {

	bsem *b = test_bsem_create ();

	bsem_init (b, 0);

	test_check_ptr (b->mutex);
	test_check_ptr (b->cond);
	test_check_int_eq (b->v, 0, NULL);

	bsem_post_all (b);
	test_check_int_eq (b->v, 1, NULL);

	bsem_delete (b);

}

static void test_bsem_reset (void) {

	bsem *b = test_bsem_create ();

	bsem_init (b, 0);

	test_check_ptr (b->mutex);
	test_check_ptr (b->cond);
	test_check_int_eq (b->v, 0, NULL);

	bsem_post (b);
	test_check_int_eq (b->v, 1, NULL);

	bsem_reset (b);
	test_check_int_eq (b->v, 0, NULL);

	bsem_delete (b);

}

static void test_bsem_null (void) {

	bsem_delete (NULL);
	bsem_reset (NULL);

	// without its mutex and its condition, the post and the wait do nothing
	bsem *b = test_bsem_create ();

	bsem_post (b);
	bsem_post_all (b);
	bsem_wait (b);
	bsem_reset (b);
	test_check_int_eq (b->v, 0, NULL);

	bsem_delete (b);

}

static void test_bsem_wait_posted (void) {

	bsem *b = test_bsem_create ();

	bsem_init (b, 1);

	bsem_wait (b);
	test_check_int_eq (b->v, 0, NULL);

	// the posts are not counted
	bsem_post (b);
	bsem_post (b);
	bsem_wait (b);
	test_check_int_eq (b->v, 0, NULL);

	bsem_delete (b);

}

typedef struct BsemTest {

	bsem *ready;
	bsem *done;
	unsigned int value;

} BsemTest;

static void *test_bsem_ping_thread (void *test_ptr) {

	BsemTest *test = (BsemTest *) test_ptr;

	for (unsigned int i = 0; i < BSEM_TEST_ROUNDS; i++) {
		bsem_wait (test->ready);
		test->value += 1;
		bsem_post (test->done);
	}

	return NULL;

}

// each post hands the value to the other thread, without a lost or a repeated one
static void test_bsem_ping (void) {

	BsemTest test = { test_bsem_create (), test_bsem_create (), 0 };
	bsem_init (test.ready, 0);
	bsem_init (test.done, 0);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, test_bsem_ping_thread, &test), 0, NULL);

	for (unsigned int i = 0; i < BSEM_TEST_ROUNDS; i++) {
		bsem_post (test.ready);
		bsem_wait (test.done);
		test_check_unsigned_eq (test.value, i + 1, NULL);
	}

	(void) pthread_join (thread, NULL);

	bsem_delete (test.done);
	bsem_delete (test.ready);

}

static void *test_bsem_waiter_thread (void *test_ptr) {

	BsemTest *test = (BsemTest *) test_ptr;

	bsem_wait (test->ready);
	test_counter_add (&test->value);
	bsem_post (test->done);

	return NULL;

}

// a post for all lets only one of the threads continue, whether they already wait or not
static void test_bsem_post_all_one_winner (void) {

	BsemTest test = { test_bsem_create (), test_bsem_create (), 0 };
	bsem_init (test.ready, 0);
	bsem_init (test.done, 0);

	pthread_t threads[BSEM_TEST_THREADS];
	for (unsigned int i = 0; i < BSEM_TEST_THREADS; i++) {
		test_check_int_eq (pthread_create (&threads[i], NULL, test_bsem_waiter_thread, &test), 0, NULL);
	}

	for (unsigned int i = 0; i < BSEM_TEST_THREADS; i++) {
		bsem_post_all (test.ready);
		bsem_wait (test.done);
		test_check_unsigned_eq (__atomic_load_n (&test.value, __ATOMIC_SEQ_CST), i + 1, NULL);
	}

	for (unsigned int i = 0; i < BSEM_TEST_THREADS; i++) (void) pthread_join (threads[i], NULL);

	bsem_delete (test.done);
	bsem_delete (test.ready);

}

void threads_tests_bsem (void) {

	(void) printf ("Testing THREADS bsem...\n");

	test_bsem_init_zero ();
	test_bsem_init_one ();
	test_bsem_init_bad ();
	test_bsem_post ();
	test_bsem_post_all ();
	test_bsem_reset ();
	test_bsem_null ();
	test_bsem_wait_posted ();
	test_bsem_ping ();
	test_bsem_post_all_one_winner ();

	(void) printf ("Done!\n");

}
