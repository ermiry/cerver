#ifndef _CERVER_TESTS_HTTP3_SERVED_H_
#define _CERVER_TESTS_HTTP3_SERVED_H_

#include <stdbool.h>

#include <pthread.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>

#include <cerver/http/core/http.h>
#include <cerver/http/http3/http3.h>

#include "../test.h"
#include "client.h"

#define SERVED_WAIT_MILLISECONDS	10
#define SERVED_WAIT_ROUNDS			1000

// what the next cerver has
typedef struct ServedOptions {

	bool client_verify;
	bool clear;
	// it is not going to have HTTP/3
	bool without;
	unsigned int max_connections;
	unsigned int send_timeout;
	unsigned int headers_timeout;
	// it listens in the next port too
	bool second;
	// the seconds that its requests have to end when it stops
	unsigned int drain;
	unsigned int loops;
	const Http3Settings *settings;
	// more routes
	void (*routes) (CerverHttp *http_cerver);
	const char *chain;
	const char *key;
	// the secs of the send timeout that nobody chose
	u32 default_send_timeout;

} ServedOptions;

typedef struct ServedTest {

	Cerver *cerver;
	CerverHttp *http_cerver;
	pthread_t thread;
	u16 port;

} ServedTest;

// until a condition is true
#define served_until(condition, message)													\
	do {																					\
		unsigned int rounds = 0;															\
		while (!(condition) && (rounds < (SERVED_WAIT_ROUNDS * test_time_scale ()))) {		\
			(void) usleep (SERVED_WAIT_MILLISECONDS * 1000);								\
			rounds += 1;																	\
		}																					\
		test_check (condition, message);													\
	} while (0)

// a cerver that serves HTTP/3 in its thread; without options it has none
extern void served_start (ServedTest *test, const ServedOptions *options);

// ends it, and waits until it did
extern void served_stop (ServedTest *test);

extern void served_join (ServedTest *test);

extern void served_stats (const ServedTest *test, Http3Stats *stats);

extern u64 served_active (const ServedTest *test);

extern u64 served_setting (const H3Client *client, const u64 id);

#endif
