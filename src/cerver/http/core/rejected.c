#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/types.h"

#include "cerver/network/socket.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"

#include "cerver/threads/thread.h"

#include "cerver/tls/internal.h"

#define HTTP_REJECTED_PIPE_READ					0
#define HTTP_REJECTED_PIPE_WRITE				1

#define HTTP_REJECTED_PIPE_BYTES				64

#define HTTP_REJECTED_BUFFER_SIZE				(1 << 16)

#define HTTP_REJECTED_MILLISECONDS				1000
#define HTTP_REJECTED_NANOSECONDS				1000000

typedef struct HttpRejectedConnection {

	int fd;

	// in monotonic milliseconds, the one of the next data and the one of all of it
	i64 idle;
	i64 deadline;

	// it was closed between two requests: no response can be lost with it
	bool between_requests;

} HttpRejectedConnection;

typedef struct HttpRejectedAdded {

	int fd;
	bool between_requests;

} HttpRejectedAdded;

struct _HttpRejected {

	pthread_mutex_t mutex;

	// with the mutex
	pthread_t thread;
	bool running;
	bool stopping;
	bool late;
	int pipe[2];
	unsigned int n_added;
	HttpRejectedAdded added[HTTP_REJECTED_ADDED];

	// only of its thread, the first poll fd is the one of its pipe
	unsigned int n_connections;
	HttpRejectedConnection connections[HTTP_REJECTED_CONNECTIONS];
	struct pollfd fds[HTTP_REJECTED_CONNECTIONS + 1];
	char buffer[HTTP_REJECTED_BUFFER_SIZE];

};

#pragma region connections

static i64 http_rejected_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((i64) now.tv_sec * HTTP_REJECTED_MILLISECONDS) + ((i64) now.tv_nsec / HTTP_REJECTED_NANOSECONDS);

}

static i64 http_rejected_expires (const HttpRejectedConnection *connection) {

	return (connection->idle < connection->deadline) ? connection->idle : connection->deadline;

}

// the last one takes its place
static void http_rejected_close (HttpRejected *rejected, const unsigned int idx) {

	(void) close (rejected->connections[idx].fd);

	rejected->n_connections -= 1;
	rejected->connections[idx] = rejected->connections[rejected->n_connections];
	rejected->fds[idx + 1] = rejected->fds[rejected->n_connections + 1];

}

// the ones that were closed between two requests are the first ones to leave
static bool http_rejected_leaves_before (const HttpRejectedConnection *a, const HttpRejectedConnection *b) {

	return (a->between_requests == b->between_requests) ? (a->deadline < b->deadline) : a->between_requests;

}

// makes a place for a new connection, one between two requests never takes the place of a rejected one
// returns false when there is no place for it
static bool http_rejected_make_place (HttpRejected *rejected, const bool between_requests) {

	unsigned int first = 0;
	for (unsigned int idx = 1; idx < rejected->n_connections; idx++) {
		if (http_rejected_leaves_before (&rejected->connections[idx], &rejected->connections[first])) first = idx;
	}

	const bool leaves = !between_requests || rejected->connections[first].between_requests;
	if (leaves) http_rejected_close (rejected, first);

	return leaves;

}

static void http_rejected_open (HttpRejected *rejected, const HttpRejectedAdded *added, const i64 now) {

	if (
		(rejected->n_connections == HTTP_REJECTED_CONNECTIONS)
		&& !http_rejected_make_place (rejected, added->between_requests)
	) {
		(void) close (added->fd);
		return;
	}

	const unsigned int idx = rejected->n_connections;
	rejected->connections[idx].fd = added->fd;
	rejected->connections[idx].between_requests = added->between_requests;
	rejected->connections[idx].idle = now + HTTP_CONNECTION_DRAIN_IDLE_TIMEOUT;
	rejected->connections[idx].deadline = now + HTTP_CONNECTION_DRAIN_TIMEOUT;

	rejected->fds[idx + 1].fd = added->fd;
	rejected->fds[idx + 1].events = POLLIN;
	rejected->fds[idx + 1].revents = 0;

	rejected->n_connections += 1;

}

// returns true when the client closed its connection
static bool http_rejected_read (HttpRejected *rejected, const unsigned int idx, const i64 now) {

	const ssize_t received = recv (rejected->connections[idx].fd, rejected->buffer, sizeof (rejected->buffer), MSG_DONTWAIT);

	if (received > 0) rejected->connections[idx].idle = now + HTTP_CONNECTION_DRAIN_IDLE_TIMEOUT;

	return !received
		|| ((received < 0) && (errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR));

}

#pragma endregion

#pragma region thread

// takes the connections that the other threads gave to it
// returns false when its cerver ends
static bool http_rejected_take_added (HttpRejected *rejected) {

	const i64 now = http_rejected_now ();

	(void) pthread_mutex_lock (&rejected->mutex);

	for (unsigned int idx = 0; idx < rejected->n_added; idx++) http_rejected_open (rejected, &rejected->added[idx], now);
	rejected->n_added = 0;

	const bool stopping = rejected->stopping;

	(void) pthread_mutex_unlock (&rejected->mutex);

	return !stopping;

}

// a cerver that ends waits for them as long as one of its threads does
static void http_rejected_limit (HttpRejected *rejected) {

	const i64 latest = http_rejected_now () + (
		rejected->late ? HTTP_RECEIVE_DRAIN_EXPIRED_MILLISECONDS : (HTTP_RECEIVE_DRAIN_TIMEOUT * HTTP_REJECTED_MILLISECONDS)
	);

	for (unsigned int idx = 0; idx < rejected->n_connections; idx++) {
		HttpRejectedConnection *connection = &rejected->connections[idx];
		if (connection->deadline > latest) connection->deadline = latest;
	}

}

static int http_rejected_timeout (const HttpRejected *rejected) {

	i64 first = -1;
	for (unsigned int idx = 0; idx < rejected->n_connections; idx++) {
		const i64 expires = http_rejected_expires (&rejected->connections[idx]);
		if ((first < 0) || (expires < first)) first = expires;
	}

	const i64 remaining = first - http_rejected_now ();

	return (first < 0) ? -1 : (int) ((remaining > 0) ? remaining : 0);

}

// each one is read once in each turn, so none of them waits for another one that never stops
static void http_rejected_turn (HttpRejected *rejected) {

	(void) poll (rejected->fds, rejected->n_connections + 1, http_rejected_timeout (rejected));

	if (rejected->fds[0].revents) {
		char bytes[HTTP_REJECTED_PIPE_BYTES];
		const ssize_t woken = read (rejected->pipe[HTTP_REJECTED_PIPE_READ], bytes, sizeof (bytes));
		(void) woken;
	}

	const i64 now = http_rejected_now ();

	// from the last one, the one that takes the place of a closed one was already read
	for (unsigned int idx = rejected->n_connections; idx > 0; idx--) {
		const bool ended = rejected->fds[idx].revents && http_rejected_read (rejected, idx - 1, now);

		if (ended || (http_rejected_expires (&rejected->connections[idx - 1]) <= now)) http_rejected_close (rejected, idx - 1);
	}

}

static void *http_rejected_thread (void *rejected_ptr) {

	HttpRejected *rejected = (HttpRejected *) rejected_ptr;

	(void) thread_set_name ("cerver-rejected");

	while (http_rejected_take_added (rejected)) http_rejected_turn (rejected);

	http_rejected_limit (rejected);
	while (rejected->n_connections) http_rejected_turn (rejected);

	return NULL;

}

// with the mutex
// returns 0 on success, 1 on error
static unsigned int http_rejected_start (HttpRejected *rejected) {

	unsigned int retval = 1;

	if (!pipe2 (rejected->pipe, O_CLOEXEC | O_NONBLOCK)) {
		rejected->fds[0].fd = rejected->pipe[HTTP_REJECTED_PIPE_READ];
		rejected->fds[0].events = POLLIN;

		retval = thread_create_joinable (&rejected->thread, http_rejected_thread, rejected);
		if (retval) {
			(void) close (rejected->pipe[HTTP_REJECTED_PIPE_READ]);
			(void) close (rejected->pipe[HTTP_REJECTED_PIPE_WRITE]);
		}
	}

	rejected->running = !retval;

	return retval;

}

static void http_rejected_wake (const HttpRejected *rejected) {

	const ssize_t written = write (rejected->pipe[HTTP_REJECTED_PIPE_WRITE], "", 1);
	(void) written;

}

#pragma endregion

#pragma region main

HttpRejected *http_rejected_create (void) {

	HttpRejected *rejected = (HttpRejected *) calloc (1, sizeof (HttpRejected));
	if (rejected) (void) pthread_mutex_init (&rejected->mutex, NULL);

	return rejected;

}

// the fd leaves its socket, that is closed and released without it, once the sends of other threads ended
static int http_rejected_take_fd (Socket *socket) {

	if (socket->write_mutex) (void) pthread_mutex_lock (socket->write_mutex);
	(void) pthread_mutex_lock (&socket->close_mutex);

	const int fd = socket->sock_fd;
	socket->sock_fd = -1;

	// what is left of its client is thrown away as it arrives, it is not decrypted
	if (socket->tls) tls_connection_detach (socket->tls);

	(void) pthread_mutex_unlock (&socket->close_mutex);
	if (socket->write_mutex) (void) pthread_mutex_unlock (socket->write_mutex);

	// the SO_LINGER of the application would make the thread wait in its close ()
	const struct linger none = { 0, 0 };
	if (fd > -1) (void) setsockopt (fd, SOL_SOCKET, SO_LINGER, &none, sizeof (none));

	return fd;

}

u8 http_rejected_add (HttpRejected *rejected, Socket *socket, const bool between_requests) {

	u8 retval = 1;

	if (rejected) {
		(void) pthread_mutex_lock (&rejected->mutex);

		if (
			!rejected->stopping && (rejected->n_added < HTTP_REJECTED_ADDED)
			&& (rejected->running || !http_rejected_start (rejected))
		) {
			const int fd = http_rejected_take_fd (socket);
			if (fd > -1) {
				rejected->added[rejected->n_added].fd = fd;
				rejected->added[rejected->n_added].between_requests = between_requests;
				rejected->n_added += 1;

				http_rejected_wake (rejected);
			}

			retval = 0;
		}

		(void) pthread_mutex_unlock (&rejected->mutex);
	}

	return retval;

}

void http_rejected_stop (HttpRejected *rejected, const bool late) {

	if (rejected) {
		(void) pthread_mutex_lock (&rejected->mutex);

		const bool running = rejected->running;
		rejected->running = false;
		rejected->stopping = true;
		rejected->late = late;
		if (running) http_rejected_wake (rejected);

		(void) pthread_mutex_unlock (&rejected->mutex);

		if (running) {
			(void) pthread_join (rejected->thread, NULL);

			(void) close (rejected->pipe[HTTP_REJECTED_PIPE_READ]);
			(void) close (rejected->pipe[HTTP_REJECTED_PIPE_WRITE]);
		}
	}

}

void http_rejected_delete (void *rejected_ptr) {

	if (rejected_ptr) {
		HttpRejected *rejected = (HttpRejected *) rejected_ptr;

		http_rejected_stop (rejected, false);

		(void) pthread_mutex_destroy (&rejected->mutex);

		free (rejected);
	}

}

#pragma endregion
