#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

// many connections of HTTP/2 from one thread, without dependencies: all of them are opened and stay open,
// then each one makes its rounds of requests, with several streams at once, and at the end they are closed together
// what the server keeps is read from /proc with its process id: its threads and its resident memory
// before the connections, while they are open and idle, after the requests, and once they were closed
// usage: streams <port> <connections> <streams> <rounds> <path> [server process id]
// fails when a connection ended, when a response is not a 200, or when the server has more threads with the
// connections open than before them

#define STREAMS_ADDRESS					"127.0.0.1"

#define STREAMS_ARGUMENT_PORT			1
#define STREAMS_ARGUMENT_CONNECTIONS	2
#define STREAMS_ARGUMENT_STREAMS		3
#define STREAMS_ARGUMENT_ROUNDS			4
#define STREAMS_ARGUMENT_PATH			5
#define STREAMS_ARGUMENT_PROCESS		6
#define STREAMS_ARGUMENTS				6

#define STREAMS_DECIMAL_BASE			10

#define STREAMS_MAX_STREAMS				(1 << 6)
#define STREAMS_MAX_PATH				((1 << 7) - 1)

#define STREAMS_EVENTS					(1 << 10)
#define STREAMS_WAIT_MILLISECONDS		(1 << 14)
#define STREAMS_CLOSE_SECONDS			2

// a connection keeps the bytes of a frame that is not complete
#define STREAMS_BUFFER_SIZE				((1 << 14) + (1 << 10))
#define STREAMS_REQUEST_SIZE			(1 << 9)

#define STREAMS_PREFACE					"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"

#define STREAMS_FRAME_HEADER_SIZE		9
#define STREAMS_FRAME_DATA				0
#define STREAMS_FRAME_HEADERS			1
#define STREAMS_FRAME_RST_STREAM		3
#define STREAMS_FRAME_SETTINGS			4
#define STREAMS_FRAME_GOAWAY			7
#define STREAMS_FRAME_WINDOW_UPDATE		8
#define STREAMS_FLAG_ACK				0x01
#define STREAMS_FLAG_END_STREAM			0x01
#define STREAMS_FLAG_END_HEADERS		0x04

#define STREAMS_WINDOW_SIZE				4

// the fields of the static table of HPACK (RFC 7541 A)
#define STREAMS_HPACK_GET				0x82
#define STREAMS_HPACK_HTTP				0x86
#define STREAMS_HPACK_PATH				0x04
#define STREAMS_HPACK_AUTHORITY			0x01
#define STREAMS_HPACK_STATUS_OK			0x88
#define STREAMS_AUTHORITY				"localhost"

#define STREAMS_BYTE_BITS				8
#define STREAMS_BYTE_MASK				0xff

#define STREAMS_PROCESS_PATH_SIZE		(1 << 6)
#define STREAMS_PROCESS_LINE_SIZE		(1 << 8)
#define STREAMS_THREADS_FIELD			"Threads:"
#define STREAMS_MEMORY_FIELD			"VmRSS:"

#define STREAMS_NANOSECONDS_PER_SECOND	1e9

typedef struct StreamsConnection {

	int fd;

	uint32_t next_stream;

	// the responses of the round that did not end
	unsigned int pending;

	size_t used;
	uint8_t *buffer;

} StreamsConnection;

typedef struct StreamsContext {

	unsigned short port;
	unsigned int n_connections;
	unsigned int n_streams;
	unsigned int rounds;
	const char *path;
	const char *process;

	int poller;
	StreamsConnection *connections;

	// the connections whose round did not end
	unsigned int waiting;

	unsigned long ok;
	unsigned long other;
	unsigned long reset;
	unsigned long ended;

} StreamsContext;

typedef struct StreamsProcess {

	unsigned long threads;
	unsigned long memory;

} StreamsProcess;

static double streams_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) now.tv_sec + ((double) now.tv_nsec / STREAMS_NANOSECONDS_PER_SECOND);

}

static unsigned long streams_process_field (const char *line, const char *name) {

	const size_t length = strlen (name);

	return strncmp (line, name, length) ? 0 : strtoul (line + length, NULL, STREAMS_DECIMAL_BASE);

}

// the threads and the resident memory (KiB) of the server, zeros without its process id
static StreamsProcess streams_process (const StreamsContext *context, const char *moment) {

	StreamsProcess process = { 0, 0 };
	if (!context->process) return process;

	char path[STREAMS_PROCESS_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "/proc/%s/status", context->process);

	FILE *file = fopen (path, "r");
	if (!file) return process;

	char line[STREAMS_PROCESS_LINE_SIZE];
	while (fgets (line, sizeof (line), file)) {
		process.threads += streams_process_field (line, STREAMS_THREADS_FIELD);
		process.memory += streams_process_field (line, STREAMS_MEMORY_FIELD);
	}

	(void) fclose (file);

	(void) printf ("%-10s threads %lu - memory %lu KiB\n", moment, process.threads, process.memory);

	return process;

}

static size_t streams_frame_header (
	uint8_t *output, const size_t length, const uint8_t type, const uint8_t flags, const uint32_t stream_id
) {

	size_t used = 0;

	for (int shift = 2 * STREAMS_BYTE_BITS; shift >= 0; shift -= STREAMS_BYTE_BITS) {
		output[used++] = (uint8_t) ((length >> shift) & STREAMS_BYTE_MASK);
	}

	output[used++] = type;
	output[used++] = flags;

	for (int shift = 3 * STREAMS_BYTE_BITS; shift >= 0; shift -= STREAMS_BYTE_BITS) {
		output[used++] = (uint8_t) ((stream_id >> shift) & STREAMS_BYTE_MASK);
	}

	return used;

}

static uint32_t streams_word (const uint8_t *bytes, const size_t size) {

	uint32_t value = 0;
	for (size_t index = 0; index < size; index++) value = (value << STREAMS_BYTE_BITS) | bytes[index];

	return value;

}

// the sockets block: what a client sends here is always small
static bool streams_send (const StreamsConnection *connection, const void *data, const size_t size) {

	return (send (connection->fd, data, size, MSG_NOSIGNAL) == (ssize_t) size);

}

static size_t streams_field (uint8_t *output, const uint8_t name, const char *value) {

	const size_t length = strlen (value);

	output[0] = name;
	output[1] = (uint8_t) length;
	(void) memcpy (output + 2, value, length);

	return length + 2;

}

static bool streams_request (StreamsConnection *connection, const char *path) {

	uint8_t frame[STREAMS_REQUEST_SIZE];
	uint8_t *block = frame + STREAMS_FRAME_HEADER_SIZE;

	size_t length = 0;
	block[length++] = STREAMS_HPACK_GET;
	block[length++] = STREAMS_HPACK_HTTP;
	length += streams_field (block + length, STREAMS_HPACK_PATH, path);
	length += streams_field (block + length, STREAMS_HPACK_AUTHORITY, STREAMS_AUTHORITY);

	(void) streams_frame_header (
		frame, length, STREAMS_FRAME_HEADERS, STREAMS_FLAG_END_HEADERS | STREAMS_FLAG_END_STREAM, connection->next_stream
	);

	connection->next_stream += 2;

	return streams_send (connection, frame, STREAMS_FRAME_HEADER_SIZE + length);

}

static bool streams_window (const StreamsConnection *connection, const size_t size) {

	uint8_t frame[STREAMS_FRAME_HEADER_SIZE + STREAMS_WINDOW_SIZE];
	size_t used = streams_frame_header (frame, STREAMS_WINDOW_SIZE, STREAMS_FRAME_WINDOW_UPDATE, 0, 0);

	for (int shift = 3 * STREAMS_BYTE_BITS; shift >= 0; shift -= STREAMS_BYTE_BITS) {
		frame[used++] = (uint8_t) ((size >> shift) & STREAMS_BYTE_MASK);
	}

	return streams_send (connection, frame, used);

}

static bool streams_open (StreamsContext *context, StreamsConnection *connection) {

	connection->fd = socket (AF_INET, SOCK_STREAM, 0);
	connection->next_stream = 1;
	connection->buffer = (uint8_t *) malloc (STREAMS_BUFFER_SIZE);
	if ((connection->fd < 0) || !connection->buffer) return false;

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (context->port);
	(void) inet_pton (AF_INET, STREAMS_ADDRESS, &address.sin_addr);

	if (connect (connection->fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) return false;

	// its frames are small: without this each one waits for the ACK of the one before it
	const int enabled = 1;
	(void) setsockopt (connection->fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof (int));

	uint8_t settings[STREAMS_FRAME_HEADER_SIZE];
	(void) streams_frame_header (settings, 0, STREAMS_FRAME_SETTINGS, 0, 0);

	struct epoll_event event;
	(void) memset (&event, 0, sizeof (struct epoll_event));
	event.events = EPOLLIN;
	event.data.ptr = connection;

	return (
		streams_send (connection, STREAMS_PREFACE, strlen (STREAMS_PREFACE))
		&& streams_send (connection, settings, sizeof (settings))
		&& !epoll_ctl (context->poller, EPOLL_CTL_ADD, connection->fd, &event)
	);

}

static void streams_end (StreamsContext *context, StreamsConnection *connection) {

	(void) close (connection->fd);
	connection->fd = -1;

	context->ended += 1;
	if (connection->pending) context->waiting -= 1;
	connection->pending = 0;

}

static void streams_response_end (StreamsContext *context, StreamsConnection *connection) {

	if (connection->pending) {
		connection->pending -= 1;
		if (!connection->pending) context->waiting -= 1;
	}

}

// returns false when the connection can not go on
static bool streams_frame (
	StreamsContext *context, StreamsConnection *connection,
	const uint8_t type, const uint8_t flags, const uint8_t *payload, const size_t length
) {

	bool open = true;

	switch (type) {
		case STREAMS_FRAME_SETTINGS: {
			uint8_t ack[STREAMS_FRAME_HEADER_SIZE];
			(void) streams_frame_header (ack, 0, STREAMS_FRAME_SETTINGS, STREAMS_FLAG_ACK, 0);
			if (!(flags & STREAMS_FLAG_ACK)) open = streams_send (connection, ack, sizeof (ack));
		} break;

		case STREAMS_FRAME_HEADERS:
			if (length && (payload[0] == STREAMS_HPACK_STATUS_OK)) context->ok += 1;
			else context->other += 1;

			if (flags & STREAMS_FLAG_END_STREAM) streams_response_end (context, connection);
			break;

		case STREAMS_FRAME_DATA:
			if (length) open = streams_window (connection, length);
			if (flags & STREAMS_FLAG_END_STREAM) streams_response_end (context, connection);
			break;

		case STREAMS_FRAME_RST_STREAM:
			context->reset += 1;
			streams_response_end (context, connection);
			break;

		case STREAMS_FRAME_GOAWAY: open = false; break;

		default: break;
	}

	return open;

}

// handles the complete frames of the buffer, what is left of the last one stays
static bool streams_frames (StreamsContext *context, StreamsConnection *connection) {

	size_t start = 0;
	bool open = true;
	bool complete = true;

	while (open && complete) {
		const uint8_t *frame = connection->buffer + start;
		const size_t left = connection->used - start;
		const size_t length = (left >= STREAMS_FRAME_HEADER_SIZE) ? streams_word (frame, 3) : 0;

		complete = (left >= STREAMS_FRAME_HEADER_SIZE) && (left >= (STREAMS_FRAME_HEADER_SIZE + length));

		if (complete) {
			open = streams_frame (context, connection, frame[3], frame[4], frame + STREAMS_FRAME_HEADER_SIZE, length);
			start += STREAMS_FRAME_HEADER_SIZE + length;
		}
	}

	connection->used -= start;
	(void) memmove (connection->buffer, connection->buffer + start, connection->used);

	return open && (connection->used < STREAMS_BUFFER_SIZE);

}

static void streams_read (StreamsContext *context, StreamsConnection *connection) {

	const ssize_t received = recv (
		connection->fd, connection->buffer + connection->used, STREAMS_BUFFER_SIZE - connection->used, 0
	);

	if (received > 0) connection->used += (size_t) received;

	if ((received <= 0) || !streams_frames (context, connection)) streams_end (context, connection);

}

// reads until every connection has its responses, or until the server sends nothing for a while
static bool streams_wait (StreamsContext *context) {

	struct epoll_event events[STREAMS_EVENTS];
	int ready = 1;

	while (context->waiting && (ready > 0)) {
		ready = epoll_wait (context->poller, events, STREAMS_EVENTS, STREAMS_WAIT_MILLISECONDS);

		for (int index = 0; index < ready; index++) {
			streams_read (context, (StreamsConnection *) events[index].data.ptr);
		}
	}

	return !context->waiting;

}

static bool streams_round (StreamsContext *context) {

	for (unsigned int index = 0; index < context->n_connections; index++) {
		StreamsConnection *connection = &context->connections[index];

		if (connection->fd > -1) {
			connection->pending = context->n_streams;
			context->waiting += 1;

			for (unsigned int stream = 0; stream < context->n_streams; stream++) {
				(void) streams_request (connection, context->path);
			}
		}
	}

	return streams_wait (context);

}

static bool streams_connect_all (StreamsContext *context) {

	bool connected = true;

	for (unsigned int index = 0; (index < context->n_connections) && connected; index++) {
		connected = streams_open (context, &context->connections[index]);
		if (!connected) (void) fprintf (stderr, "connection %u failed: %s\n", index, strerror (errno));
	}

	return connected;

}

static void streams_close_all (StreamsContext *context) {

	for (unsigned int index = 0; index < context->n_connections; index++) {
		if (context->connections[index].fd > -1) (void) close (context->connections[index].fd);
		free (context->connections[index].buffer);
	}

}

static bool streams_run (StreamsContext *context) {

	const StreamsProcess before = streams_process (context, "before");

	if (!streams_connect_all (context)) return false;

	(void) sleep (STREAMS_CLOSE_SECONDS);
	const StreamsProcess open = streams_process (context, "open");

	bool complete = true;
	const double start = streams_now ();
	for (unsigned int round = 0; (round < context->rounds) && complete; round++) complete = streams_round (context);
	const double elapsed = streams_now () - start;

	(void) streams_process (context, "requests");

	streams_close_all (context);
	(void) sleep (STREAMS_CLOSE_SECONDS);
	(void) streams_process (context, "closed");

	(void) printf (
		"connections %u - streams %u - rounds %u - %.0f req/s - 200 %lu - other %lu - reset %lu - ended %lu\n",
		context->n_connections, context->n_streams, context->rounds, (double) context->ok / elapsed,
		context->ok, context->other, context->reset, context->ended
	);

	const unsigned long expected = (unsigned long) context->n_connections * context->n_streams * context->rounds;

	return complete && (context->ok == expected) && !context->ended && (open.threads <= before.threads);

}

int main (int argc, char **argv) {

	if (argc < STREAMS_ARGUMENTS) {
		(void) fprintf (stderr, "usage: streams <port> <connections> <streams> <rounds> <path> [server process id]\n");
		return EXIT_FAILURE;
	}

	StreamsContext context;
	(void) memset (&context, 0, sizeof (StreamsContext));
	context.port = (unsigned short) atoi (argv[STREAMS_ARGUMENT_PORT]);
	context.n_connections = (unsigned int) atoi (argv[STREAMS_ARGUMENT_CONNECTIONS]);
	context.n_streams = (unsigned int) atoi (argv[STREAMS_ARGUMENT_STREAMS]);
	context.rounds = (unsigned int) atoi (argv[STREAMS_ARGUMENT_ROUNDS]);
	context.path = argv[STREAMS_ARGUMENT_PATH];
	context.process = (argc > STREAMS_ARGUMENT_PROCESS) ? argv[STREAMS_ARGUMENT_PROCESS] : NULL;

	if (!context.n_streams || (context.n_streams > STREAMS_MAX_STREAMS) || (strlen (context.path) > STREAMS_MAX_PATH)) {
		(void) fprintf (stderr, "streams: from 1 to %d streams, and a path of up to %d bytes\n", STREAMS_MAX_STREAMS, STREAMS_MAX_PATH);
		return EXIT_FAILURE;
	}

	context.poller = epoll_create1 (0);
	context.connections = (StreamsConnection *) calloc (context.n_connections, sizeof (StreamsConnection));

	const bool passed = (context.poller > -1) && context.connections && streams_run (&context);

	if (context.poller > -1) (void) close (context.poller);
	free (context.connections);

	(void) printf ("%s\n", passed ? "ok" : "failed");

	return passed ? EXIT_SUCCESS : EXIT_FAILURE;

}
