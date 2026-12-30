#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

// an open load generator: the requests arrive at a fixed rate, also when the server is late with the ones before,
// like the clients of a service do; load.c is a closed one, its threads wait for each response and never pass what
// the server can handle
// the latency of a request is measured from the moment that it had to be sent, so what this process is late counts
// a request uses a connection that is free, or a new one; one without a response in its time is closed
// usage: arrivals <port> <requests per second> <seconds> <GET path>
// prints the 2xx that came in 250 ms, 1 s and 5 s, the 503, the other ones and the requests that failed

#define ARRIVALS_ARGUMENT_PORT				1
#define ARRIVALS_ARGUMENT_RATE				2
#define ARRIVALS_ARGUMENT_SECONDS			3
#define ARRIVALS_ARGUMENT_PATH				4
#define ARRIVALS_ARGUMENTS					5

#define ARRIVALS_MAX_CONNECTIONS			(1 << 14)
#define ARRIVALS_EVENTS						(1 << 8)
#define ARRIVALS_REQUEST_SIZE				(1 << 10)
#define ARRIVALS_RESPONSE_SIZE				(1 << 12)

// the seconds that a client waits for its response
#define ARRIVALS_TIMEOUT					10.0

#define ARRIVALS_STATUS_OFFSET				9
#define ARRIVALS_STATUS_OK					200
#define ARRIVALS_STATUS_OK_END				300
#define ARRIVALS_STATUS_UNAVAILABLE			503

#define ARRIVALS_HEADER_END					"\r\n\r\n"
#define ARRIVALS_CONTENT_LENGTH				"Content-Length:"
#define ARRIVALS_CONNECTION_CLOSE			"Connection: close"

#define ARRIVALS_NANOSECONDS_PER_SECOND		1e9
#define ARRIVALS_MILLISECONDS_PER_SECOND	1000.0

static const double arrivals_limits[] = { 0.25, 1, 5 };

#define ARRIVALS_LIMITS		(sizeof (arrivals_limits) / sizeof (arrivals_limits[0]))

typedef struct ArrivalsConnection {

	int fd;
	bool busy;
	bool sent;

	// when its request had to be sent
	double start;

	size_t used;
	char response[ARRIVALS_RESPONSE_SIZE];

} ArrivalsConnection;

typedef struct Arrivals {

	unsigned short port;
	char request[ARRIVALS_REQUEST_SIZE];
	size_t request_length;

	int epoll;

	ArrivalsConnection *connections;
	// the ones without a request: the last one that was used goes first
	unsigned int idle[ARRIVALS_MAX_CONNECTIONS];
	unsigned int n_idle;
	// the ones without a socket
	unsigned int empty[ARRIVALS_MAX_CONNECTIONS];
	unsigned int n_empty;

	unsigned long opened;
	unsigned long in_time[ARRIVALS_LIMITS];
	unsigned long ok;
	unsigned long unavailable;
	unsigned long other;
	unsigned long failed;
	unsigned long expired;
	unsigned long without_connection;
	unsigned long busy;

} Arrivals;

static double arrivals_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) now.tv_sec + ((double) now.tv_nsec / ARRIVALS_NANOSECONDS_PER_SECOND);

}

#pragma region connections

static void arrivals_close (Arrivals *arrivals, const unsigned int idx) {

	(void) close (arrivals->connections[idx].fd);
	arrivals->connections[idx].fd = -1;
	arrivals->empty[arrivals->n_empty++] = idx;

}

// the request of the connection ended
static void arrivals_release (Arrivals *arrivals, const unsigned int idx, const bool keep) {

	arrivals->connections[idx].busy = false;
	arrivals->busy -= 1;

	if (keep) arrivals->idle[arrivals->n_idle++] = idx;
	else arrivals_close (arrivals, idx);

}

static bool arrivals_open (Arrivals *arrivals, const unsigned int idx) {

	ArrivalsConnection *connection = &arrivals->connections[idx];

	connection->fd = socket (AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (connection->fd < 0) return false;

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (arrivals->port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	struct epoll_event event;
	(void) memset (&event, 0, sizeof (event));
	event.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
	event.data.u32 = idx;

	const bool failed = (
		connect (connection->fd, (struct sockaddr *) &address, sizeof (address)) && (errno != EINPROGRESS)
	) || epoll_ctl (arrivals->epoll, EPOLL_CTL_ADD, connection->fd, &event);

	if (failed) {
		(void) close (connection->fd);
		connection->fd = -1;
	}

	else arrivals->opened += 1;

	return !failed;

}

#pragma endregion

#pragma region requests

// a request of a hundred bytes always fits in the empty buffer of its socket
static void arrivals_send (Arrivals *arrivals, const unsigned int idx) {

	ArrivalsConnection *connection = &arrivals->connections[idx];

	const ssize_t sent = send (connection->fd, arrivals->request, arrivals->request_length, MSG_NOSIGNAL);

	if (sent == (ssize_t) arrivals->request_length) connection->sent = true;

	else if ((sent >= 0) || ((errno != EAGAIN) && (errno != ENOTCONN))) {
		arrivals->failed += 1;
		arrivals_release (arrivals, idx, false);
	}

}

static void arrivals_start (Arrivals *arrivals, const double start) {

	const bool kept = arrivals->n_idle > 0;

	if (!kept && !arrivals->n_empty) {
		arrivals->without_connection += 1;
		return;
	}

	const unsigned int idx = kept ? arrivals->idle[--arrivals->n_idle] : arrivals->empty[arrivals->n_empty - 1];

	if (!kept) {
		if (!arrivals_open (arrivals, idx)) {
			arrivals->without_connection += 1;
			return;
		}

		arrivals->n_empty -= 1;
	}

	ArrivalsConnection *connection = &arrivals->connections[idx];
	connection->busy = true;
	connection->sent = false;
	connection->start = start;
	connection->used = 0;
	arrivals->busy += 1;

	// a new connection sends its request when it is open
	if (kept) arrivals_send (arrivals, idx);

}

static void arrivals_count (Arrivals *arrivals, const int status, const double latency) {

	if ((status >= ARRIVALS_STATUS_OK) && (status < ARRIVALS_STATUS_OK_END)) {
		arrivals->ok += 1;

		for (unsigned int limit = 0; limit < ARRIVALS_LIMITS; limit++) {
			if (latency <= arrivals_limits[limit]) arrivals->in_time[limit] += 1;
		}
	}

	else if (status == ARRIVALS_STATUS_UNAVAILABLE) arrivals->unavailable += 1;

	else arrivals->other += 1;

}

// returns whether the response is complete
static bool arrivals_is_complete (const ArrivalsConnection *connection) {

	const char *end = strstr (connection->response, ARRIVALS_HEADER_END);
	const char *length = end ? strstr (connection->response, ARRIVALS_CONTENT_LENGTH) : NULL;

	return length && (length < end) && (
		connection->used >= (
			(size_t) (end - connection->response) + strlen (ARRIVALS_HEADER_END)
			+ (size_t) atol (length + strlen (ARRIVALS_CONTENT_LENGTH))
		)
	);

}

static void arrivals_read (Arrivals *arrivals, const unsigned int idx) {

	ArrivalsConnection *connection = &arrivals->connections[idx];

	ssize_t received = 0;
	while (
		(connection->used < (ARRIVALS_RESPONSE_SIZE - 1)) && ((received = recv (
			connection->fd, connection->response + connection->used, ARRIVALS_RESPONSE_SIZE - 1 - connection->used, 0
		)) > 0)
	) connection->used += (size_t) received;

	connection->response[connection->used] = '\0';

	if (arrivals_is_complete (connection)) {
		arrivals_count (
			arrivals, atoi (connection->response + ARRIVALS_STATUS_OFFSET), arrivals_now () - connection->start
		);

		arrivals_release (arrivals, idx, !strstr (connection->response, ARRIVALS_CONNECTION_CLOSE));
	}

	else if (!received || ((received < 0) && (errno != EAGAIN)) || (connection->used == (ARRIVALS_RESPONSE_SIZE - 1))) {
		arrivals->failed += 1;
		arrivals_release (arrivals, idx, false);
	}

}

// the server closed a connection that has no request
static void arrivals_idle_closed (Arrivals *arrivals, const unsigned int idx) {

	for (unsigned int position = 0; position < arrivals->n_idle; position++) {
		if (arrivals->idle[position] == idx) {
			arrivals->idle[position] = arrivals->idle[--arrivals->n_idle];
			arrivals_close (arrivals, idx);

			break;
		}
	}

}

static void arrivals_event (Arrivals *arrivals, const struct epoll_event *event) {

	const unsigned int idx = event->data.u32;
	ArrivalsConnection *connection = &arrivals->connections[idx];

	if (connection->fd < 0) return;

	if (connection->busy) {
		if (!connection->sent && (event->events & EPOLLOUT)) arrivals_send (arrivals, idx);
		if (connection->busy && (event->events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR))) arrivals_read (arrivals, idx);
	}

	else if (event->events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) arrivals_idle_closed (arrivals, idx);

}

static void arrivals_expire (Arrivals *arrivals, const double now) {

	for (unsigned int idx = 0; idx < ARRIVALS_MAX_CONNECTIONS; idx++) {
		if (arrivals->connections[idx].busy && ((now - arrivals->connections[idx].start) > ARRIVALS_TIMEOUT)) {
			arrivals->expired += 1;
			arrivals_release (arrivals, idx, false);
		}
	}

}

#pragma endregion

#pragma region main

static void arrivals_run (Arrivals *arrivals, const double rate, const unsigned long requests) {

	struct epoll_event events[ARRIVALS_EVENTS];

	const double start = arrivals_now ();
	double checked = start;

	unsigned long next = 0;
	while ((next < requests) || arrivals->busy) {
		const double now = arrivals_now ();

		while ((next < requests) && ((start + ((double) next / rate)) <= now)) {
			arrivals_start (arrivals, start + ((double) next / rate));
			next += 1;
		}

		if ((now - checked) > 1) {
			arrivals_expire (arrivals, now);
			checked = now;
		}

		const int ready = epoll_wait (arrivals->epoll, events, ARRIVALS_EVENTS, 1);
		for (int idx = 0; idx < ready; idx++) arrivals_event (arrivals, &events[idx]);
	}

}

static void arrivals_print (const Arrivals *arrivals, const double rate, const unsigned long requests) {

	(void) printf ("%lu requests - %.0f per second", requests, rate);

	for (unsigned int limit = 0; limit < ARRIVALS_LIMITS; limit++) {
		(void) printf (
			" - 2xx in %.0f ms %lu", arrivals_limits[limit] * ARRIVALS_MILLISECONDS_PER_SECOND, arrivals->in_time[limit]
		);
	}

	(void) printf (
		" - 2xx %lu - 503 %lu - other %lu - failed %lu - expired %lu - without connection %lu - connections %lu\n",
		arrivals->ok, arrivals->unavailable, arrivals->other, arrivals->failed, arrivals->expired,
		arrivals->without_connection, arrivals->opened
	);

}

static bool arrivals_init (Arrivals *arrivals, const char *port, const char *path) {

	arrivals->port = (unsigned short) atoi (port);
	arrivals->request_length = (size_t) snprintf (
		arrivals->request, ARRIVALS_REQUEST_SIZE, "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n", path
	);

	// a connection of each request that waits
	struct rlimit limit = { 0, 0 };
	(void) getrlimit (RLIMIT_NOFILE, &limit);
	limit.rlim_cur = limit.rlim_max;
	(void) setrlimit (RLIMIT_NOFILE, &limit);

	arrivals->epoll = epoll_create1 (0);
	arrivals->connections = (ArrivalsConnection *) calloc (ARRIVALS_MAX_CONNECTIONS, sizeof (ArrivalsConnection));

	for (unsigned int idx = 0; arrivals->connections && (idx < ARRIVALS_MAX_CONNECTIONS); idx++) {
		arrivals->connections[idx].fd = -1;
		arrivals->empty[arrivals->n_empty++] = idx;
	}

	return arrivals->connections && (arrivals->epoll >= 0) && (arrivals->request_length < ARRIVALS_REQUEST_SIZE);

}

int main (int argc, char **argv) {

	int retval = 1;

	const double rate = (argc == ARRIVALS_ARGUMENTS) ? atof (argv[ARRIVALS_ARGUMENT_RATE]) : 0;
	const unsigned int seconds = (rate > 0) ? (unsigned int) atoi (argv[ARRIVALS_ARGUMENT_SECONDS]) : 0;

	Arrivals *arrivals = (Arrivals *) calloc (1, sizeof (Arrivals));

	if (!seconds) (void) fprintf (stderr, "usage: arrivals <port> <requests per second> <seconds> <GET path>\n");

	else if (arrivals && arrivals_init (arrivals, argv[ARRIVALS_ARGUMENT_PORT], argv[ARRIVALS_ARGUMENT_PATH])) {
		const unsigned long requests = (unsigned long) (rate * seconds);

		arrivals_run (arrivals, rate, requests);
		arrivals_print (arrivals, rate, requests);

		retval = 0;
	}

	if (arrivals) {
		free (arrivals->connections);
		free (arrivals);
	}

	return retval;

}

#pragma endregion
