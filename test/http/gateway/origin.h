#ifndef _CERVER_TESTS_HTTP_GATEWAY_ORIGIN_H_
#define _CERVER_TESTS_HTTP_GATEWAY_ORIGIN_H_

#include <stdbool.h>
#include <stddef.h>

#include <pthread.h>

#include <cerver/types/types.h>

// a server behind a gateway, with raw sockets: it keeps the exact bytes of what it receives and answers with the ones
// that the test chose. Each connection has its thread

#define ORIGIN_RECORD_SIZE					(1 << 16)

typedef struct Origin {

	u16 port;
	int listener;
	pthread_t thread;

	// what it answers to each request, NULL to say nothing and wait for the end of the connection
	const char *response;
	size_t response_length;
	// the bytes of the response that are sent before the connection is closed, all of them with SIZE_MAX
	size_t cut;
	// the connection is closed after each response, without telling it in the response
	bool closes;
	// the response is sent with the head of the request, without waiting for its body
	bool early;
	// the milliseconds between the pieces of a body that is read
	unsigned int slow;

	pthread_mutex_t mutex;
	// the bytes of the requests, one after the other; only the first ones of a long body
	char record[ORIGIN_RECORD_SIZE];
	size_t recorded;

	unsigned int n_connections;
	unsigned int n_requests;
	unsigned int n_ended;
	unsigned int n_threads;
	size_t body_received;

	bool stopping;

} Origin;

extern void origin_start (Origin *origin, const u16 port, const char *response);

// one that listens in another address of the loopback
extern void origin_start_at (Origin *origin, const char *address, const u16 port, const char *response);

extern void origin_stop (Origin *origin);

// sets the response of the next requests, and forgets the ones before
extern void origin_reset (Origin *origin, const char *response);

// the bytes that it received, a copy that ends with a '\0'
extern void origin_record (Origin *origin, char *record);

extern unsigned int origin_requests (const Origin *origin);

#endif
