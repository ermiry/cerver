#include <stdbool.h>
#include <stdlib.h>

#include <pthread.h>

#include "cerver/threads/bsem.h"

static const int bsem_taken = 0;
static const int bsem_posted = 1;

// a semaphore that was not initialized has neither of them
static bool bsem_is_ready (const bsem *bsem_p) {

	return bsem_p && bsem_p->mutex && bsem_p->cond;

}

static pthread_mutex_t *bsem_mutex_create (void) {

	pthread_mutex_t *mutex = (pthread_mutex_t *) malloc (sizeof (pthread_mutex_t));
	if (mutex && pthread_mutex_init (mutex, NULL)) {
		free (mutex);
		mutex = NULL;
	}

	return mutex;

}

static void bsem_mutex_delete (pthread_mutex_t *mutex) {

	if (mutex) {
		(void) pthread_mutex_destroy (mutex);
		free (mutex);
	}

}

static pthread_cond_t *bsem_cond_create (void) {

	pthread_cond_t *cond = (pthread_cond_t *) malloc (sizeof (pthread_cond_t));
	if (cond && pthread_cond_init (cond, NULL)) {
		free (cond);
		cond = NULL;
	}

	return cond;

}

static void bsem_cond_delete (pthread_cond_t *cond) {

	if (cond) {
		(void) pthread_cond_destroy (cond);
		free (cond);
	}

}

bsem *bsem_new (void) {

	bsem *bsem_ptr = (bsem *) malloc (sizeof (bsem));
	if (bsem_ptr) {
		bsem_ptr->mutex = NULL;
		bsem_ptr->cond = NULL;
		bsem_ptr->v = bsem_taken;
	}

	return bsem_ptr;

}

void bsem_delete (void *bsem_ptr) {

	if (bsem_ptr) {
		bsem *bsem_p = (bsem *) bsem_ptr;

		bsem_cond_delete (bsem_p->cond);
		bsem_mutex_delete (bsem_p->mutex);

		free (bsem_p);
	}

}

void bsem_init (bsem *bsem_p, int value) {

	if (bsem_p) {
		const bool valid = (value == bsem_taken) || (value == bsem_posted);

		bsem_p->mutex = valid ? bsem_mutex_create () : NULL;
		bsem_p->cond = bsem_p->mutex ? bsem_cond_create () : NULL;
		bsem_p->v = valid ? value : bsem_taken;

		// one without the other can not be used
		if (!bsem_p->cond) {
			bsem_mutex_delete (bsem_p->mutex);
			bsem_p->mutex = NULL;
		}
	}

}

void bsem_reset (bsem *bsem_p) {

	if (bsem_is_ready (bsem_p)) {
		(void) pthread_mutex_lock (bsem_p->mutex);

		bsem_p->v = bsem_taken;

		(void) pthread_mutex_unlock (bsem_p->mutex);
	}

	else if (bsem_p) bsem_p->v = bsem_taken;

}

void bsem_post (bsem *bsem_p) {

	if (bsem_is_ready (bsem_p)) {
		(void) pthread_mutex_lock (bsem_p->mutex);

		bsem_p->v = bsem_posted;
		(void) pthread_cond_signal (bsem_p->cond);

		(void) pthread_mutex_unlock (bsem_p->mutex);
	}

}

void bsem_post_all (bsem *bsem_p) {

	if (bsem_is_ready (bsem_p)) {
		(void) pthread_mutex_lock (bsem_p->mutex);

		bsem_p->v = bsem_posted;
		(void) pthread_cond_broadcast (bsem_p->cond);

		(void) pthread_mutex_unlock (bsem_p->mutex);
	}

}

void bsem_wait (bsem *bsem_p) {

	if (bsem_is_ready (bsem_p)) {
		(void) pthread_mutex_lock (bsem_p->mutex);

		// a thread can wake up without a post, or after another one took it
		while (bsem_p->v != bsem_posted) (void) pthread_cond_wait (bsem_p->cond, bsem_p->mutex);

		bsem_p->v = bsem_taken;

		(void) pthread_mutex_unlock (bsem_p->mutex);
	}

}
