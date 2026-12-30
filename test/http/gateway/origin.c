#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../../test.h"

#include "origin.h"

#define ORIGIN_BACKLOG						128
#define ORIGIN_POLL							20
#define ORIGIN_READ_SIZE					(1 << 14)
#define ORIGIN_HEAD_SIZE					(1 << 15)

typedef struct OriginConnection {

	Origin *origin;
	int fd;

	char buffer[ORIGIN_HEAD_SIZE + 1];
	size_t used;

} OriginConnection;

static void origin_keep (Origin *origin, const char *bytes, const size_t length) {

	(void) pthread_mutex_lock (&origin->mutex);

	const size_t room = ORIGIN_RECORD_SIZE - 1 - origin->recorded;
	const size_t kept = (length < room) ? length : room;

	(void) memcpy (origin->record + origin->recorded, bytes, kept);
	origin->recorded += kept;

	(void) pthread_mutex_unlock (&origin->mutex);

}

// more bytes after the ones of the buffer, false when the connection ended or the origin stops
static bool origin_read (OriginConnection *connection) {

	bool open = connection->used < ORIGIN_HEAD_SIZE;
	bool read = false;

	while (open && !read) {
		struct pollfd descriptor = { connection->fd, POLLIN, 0 };

		if (poll (&descriptor, 1, ORIGIN_POLL) > 0) {
			const size_t room = ORIGIN_HEAD_SIZE - connection->used;
			const ssize_t bytes = recv (
				connection->fd, connection->buffer + connection->used, (room < ORIGIN_READ_SIZE) ? room : ORIGIN_READ_SIZE, 0
			);

			if (bytes > 0) {
				connection->used += (size_t) bytes;
				connection->buffer[connection->used] = '\0';
				read = true;
			}

			else open = false;
		}

		else if (__atomic_load_n (&connection->origin->stopping, __ATOMIC_SEQ_CST)) open = false;
	}

	return read;

}

static void origin_take (OriginConnection *connection, const size_t length) {

	origin_keep (connection->origin, connection->buffer, length);

	connection->used -= length;
	(void) memmove (connection->buffer, connection->buffer + length, connection->used);
	connection->buffer[connection->used] = '\0';

}

static const char *origin_field (const char *head, const char *name) {

	const char *found = strcasestr (head, name);

	return found ? found + strlen (name) : NULL;

}

static void origin_pause (const Origin *origin) {

	const unsigned int slow = __atomic_load_n (&origin->slow, __ATOMIC_SEQ_CST);

	if (slow) (void) usleep ((useconds_t) slow * 1000);

}

static bool origin_read_length (OriginConnection *connection, size_t left) {

	bool open = true;
	while (open && left) {
		if (!connection->used) open = origin_read (connection);

		const size_t taken = (connection->used < left) ? connection->used : left;
		origin_take (connection, taken);
		left -= taken;

		(void) __atomic_add_fetch (&connection->origin->body_received, taken, __ATOMIC_SEQ_CST);

		origin_pause (connection->origin);
	}

	return open;

}

// the chunks as a strict server reads them: a size in hex and nothing else
static bool origin_read_chunks (OriginConnection *connection) {

	bool open = true;
	bool last = false;
	while (open && !last) {
		char *end = NULL;
		while (open && !(end = strstr (connection->buffer, "\r\n"))) open = origin_read (connection);

		if (open) {
			char *digits = NULL;
			const size_t size = (size_t) strtoul (connection->buffer, &digits, 16);
			test_check (digits == end, connection->buffer);

			origin_take (connection, (size_t) (end - connection->buffer) + 2);

			last = !size;
			open = origin_read_length (connection, size) && origin_read_length (connection, 2);
		}
	}

	return open;

}

static bool origin_read_body (OriginConnection *connection, const char *head) {

	const char *length = origin_field (head, "\r\nContent-Length: ");
	const char *encoding = origin_field (head, "\r\nTransfer-Encoding: ");

	// the gateway never sends the two of them
	test_check (!length || !encoding, head);

	bool open = true;
	if (length) open = origin_read_length (connection, (size_t) strtoull (length, NULL, 10));
	else if (encoding) open = origin_read_chunks (connection);

	return open;

}

// the test can change the response while a connection waits for its next request
static const char *origin_response (Origin *origin, size_t *length) {

	(void) pthread_mutex_lock (&origin->mutex);

	const char *response = origin->response;
	*length = origin->response_length;

	(void) pthread_mutex_unlock (&origin->mutex);

	return response;

}

// one that says nothing waits for its client to leave
static bool origin_answer (OriginConnection *connection) {

	Origin *origin = connection->origin;

	size_t whole = 0;
	const char *response = origin_response (origin, &whole);
	if (!response) return origin_read (connection);

	const size_t cut = __atomic_load_n (&origin->cut, __ATOMIC_SEQ_CST);
	const size_t length = (cut < whole) ? cut : whole;

	size_t sent = 0;
	bool open = true;
	while (open && (sent < length)) {
		const ssize_t bytes = send (connection->fd, response + sent, length - sent, MSG_NOSIGNAL);
		if (bytes > 0) sent += (size_t) bytes;
		else open = false;
	}

	return open && (length == whole) && !__atomic_load_n (&origin->closes, __ATOMIC_SEQ_CST);

}

static bool origin_request (OriginConnection *connection) {

	Origin *origin = connection->origin;

	const char *end = NULL;
	bool open = true;
	while (open && !(end = strstr (connection->buffer, "\r\n\r\n"))) open = origin_read (connection);

	if (open) {
		const size_t length = (size_t) (end - connection->buffer) + 4;

		char *head = strndup (connection->buffer, length);
		test_check_ptr (head);

		origin_take (connection, length);

		const bool early = __atomic_load_n (&origin->early, __ATOMIC_SEQ_CST);

		if (early) {
			(void) __atomic_add_fetch (&origin->n_requests, 1, __ATOMIC_SEQ_CST);
			open = origin_answer (connection);
		}

		open = origin_read_body (connection, head) && open;

		if (!early && open) {
			(void) __atomic_add_fetch (&origin->n_requests, 1, __ATOMIC_SEQ_CST);

			open = origin_answer (connection);
		}

		free (head);
	}

	return open;

}

static void *origin_connection_thread (void *connection_ptr) {

	OriginConnection *connection = (OriginConnection *) connection_ptr;
	Origin *origin = connection->origin;

	while (origin_request (connection));

	(void) close (connection->fd);
	free (connection);

	(void) __atomic_add_fetch (&origin->n_ended, 1, __ATOMIC_SEQ_CST);
	(void) __atomic_sub_fetch (&origin->n_threads, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

static void *origin_thread (void *origin_ptr) {

	Origin *origin = (Origin *) origin_ptr;

	while (!__atomic_load_n (&origin->stopping, __ATOMIC_SEQ_CST)) {
		struct pollfd descriptor = { origin->listener, POLLIN, 0 };

		if (poll (&descriptor, 1, ORIGIN_POLL) > 0) {
			OriginConnection *connection = (OriginConnection *) calloc (1, sizeof (OriginConnection));
			test_check_ptr (connection);

			connection->origin = origin;
			connection->fd = accept (origin->listener, NULL, NULL);
			test_check_true (connection->fd > -1);

			(void) __atomic_add_fetch (&origin->n_connections, 1, __ATOMIC_SEQ_CST);
			(void) __atomic_add_fetch (&origin->n_threads, 1, __ATOMIC_SEQ_CST);

			pthread_t id;
			test_check_int_eq (pthread_create (&id, NULL, origin_connection_thread, connection), 0, NULL);
			(void) pthread_detach (id);
		}
	}

	return NULL;

}

void origin_start_at (Origin *origin, const char *ip, const u16 port, const char *response) {

	(void) memset (origin, 0, sizeof (Origin));

	origin->port = port;
	origin->cut = SIZE_MAX;
	(void) pthread_mutex_init (&origin->mutex, NULL);

	origin_reset (origin, response);

	origin->listener = socket (AF_INET, SOCK_STREAM, 0);
	test_check_true (origin->listener > -1);

	const int on = 1;
	(void) setsockopt (origin->listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof (int));

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	test_check_int_eq (inet_pton (AF_INET, ip, &address.sin_addr), 1, NULL);

	test_check_int_eq (bind (origin->listener, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);
	test_check_int_eq (listen (origin->listener, ORIGIN_BACKLOG), 0, NULL);

	test_check_int_eq (pthread_create (&origin->thread, NULL, origin_thread, origin), 0, NULL);

}

void origin_start (Origin *origin, const u16 port, const char *response) {

	origin_start_at (origin, TEST_DEFAULT_ADDRESS, port, response);

}

void origin_stop (Origin *origin) {

	__atomic_store_n (&origin->stopping, true, __ATOMIC_SEQ_CST);

	test_check_int_eq (pthread_join (origin->thread, NULL), 0, NULL);
	(void) close (origin->listener);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	while (__atomic_load_n (&origin->n_threads, __ATOMIC_SEQ_CST)) (void) nanosleep (&interval, NULL);

	(void) pthread_mutex_destroy (&origin->mutex);

}

void origin_reset (Origin *origin, const char *response) {

	(void) pthread_mutex_lock (&origin->mutex);

	origin->response = response;
	origin->response_length = response ? strlen (response) : 0;
	origin->recorded = 0;

	(void) pthread_mutex_unlock (&origin->mutex);

	__atomic_store_n (&origin->n_requests, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&origin->body_received, 0, __ATOMIC_SEQ_CST);

}

void origin_record (Origin *origin, char *record) {

	(void) pthread_mutex_lock (&origin->mutex);

	(void) memcpy (record, origin->record, origin->recorded);
	record[origin->recorded] = '\0';

	(void) pthread_mutex_unlock (&origin->mutex);

}

unsigned int origin_requests (const Origin *origin) {

	return __atomic_load_n (&origin->n_requests, __ATOMIC_SEQ_CST);

}
