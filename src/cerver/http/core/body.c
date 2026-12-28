#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/handler/handler.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/parser/api.h"
#include "cerver/http/requests/request.h"

#pragma region streaming

bool http_request_body_is_streaming (
	const HttpRequest *http_request
) {

	return http_request && http_request->receive && http_request->receive->body_streaming;

}

// how long the handler waits for bytes of the body: the time that its cerver gives to a request, 0 is no limit
// returns the deadline, NULL without one
static const struct timespec *http_receive_body_deadline (
	const HttpReceive *http_receive, struct timespec *deadline
) {

	const unsigned int timeout = http_receive->http_cerver->request_timeout;

	if (timeout) socket_deadline_create_milliseconds (deadline, timeout);

	return timeout ? deadline : NULL;

}

// the body of the request of a stream of HTTP/2 is the data of its stream, that its connection keeps for the
// handler; its trailers are the ones of the request once the body ended
static ssize_t http_receive_body_read_stream (
	HttpReceive *http_receive, void *buffer, const size_t size
) {

	struct timespec deadline = { 0, 0 };
	const HttpHeaders *trailers = NULL;

	const ssize_t bytes = http2_stream_body_read (
		http_receive->http2, buffer, size,
		http_receive_body_deadline (http_receive, &deadline), &trailers
	);

	if (!bytes && trailers) http_receive->request->trailers = trailers;

	// the parser of HTTP/1.1 counts the bytes of a body as it finds them
	if (bytes > 0) http_receive->body_size += (size_t) bytes;

	return bytes;

}

#pragma endregion

#pragma region source

int http_receive_handle_body_piece (
	llhttp_t *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	HttpReceiveSource *source = &http_receive->source;

	// a body over the limit of its endpoint ends for its handler, that is not answered from here
	if (http_receive_body_count (http_receive, length) != HTTP_RECEIVE_VERDICT_NONE) {
		http_receive->body_error = EFBIG;

		return HPE_PAUSED;
	}

	const size_t room = source->target_size - source->target_length;
	const size_t copied = (length < room) ? length : room;

	if (copied) (void) memcpy (source->target + source->target_length, at, copied);

	source->target_length += copied;

	// what did not fit stays where it is, in the buffer of the connection, for the next read
	if (copied < length) {
		source->carry = at + copied;
		source->carry_length = length - copied;
	}

	// the parser gives every piece that the buffer has: it stops when the reader has what it asked for
	if (source->target_length == source->target_size) {
		source->paused = true;

		return HPE_PAUSED;
	}

	return 0;

}

// takes the bytes of a piece of the body that did not fit in the read before
static size_t http_receive_source_carry_take (HttpReceiveSource *source, void *buffer, const size_t size) {

	const size_t taken = (source->carry_length < size) ? source->carry_length : size;

	(void) memcpy (buffer, source->carry, taken);

	source->carry += taken;
	source->carry_length -= taken;

	return taken;

}

// the parser goes on with the bytes that the buffer has, and gives the ones of the body to the reader
// returns 0 on success, the errno of a body that is not valid or that exceeds its limit
static int http_receive_source_parse (HttpReceive *http_receive) {

	HttpReceiveSource *source = &http_receive->source;

	source->paused = false;

	http_receive_resume (http_receive);

	size_t n_parsed = 0;
	const llhttp_errno_t parser_errno = http_receive_execute (
		http_receive, source->buffer + source->position, source->length - source->position, &n_parsed
	);

	source->position += n_parsed;

	int error = http_receive->body_error;

	if (!error && (parser_errno != HPE_OK) && (parser_errno != HPE_PAUSED)) error = EBADMSG;

	return error;

}

// waits a part of the time that is left for the bytes of the connection, so that a cerver whose time to end is
// over is seen: nothing wakes a receive for it
// returns the errno of what ended the wait, 0 to look again
static int http_receive_source_wait_part (
	const HttpReceive *http_receive, const struct timespec *deadline, bool *ready
) {

	int error = 0;

	const int remaining = deadline ? socket_deadline_remaining (deadline) : HTTP_CERVER_DRAIN_WAIT_MILLISECONDS;

	if (http_cerver_drain_is_expired (http_receive->http_cerver)) error = ECANCELED;

	else if (!remaining) error = ETIMEDOUT;

	else {
		struct pollfd descriptor;
		(void) memset (&descriptor, 0, sizeof (struct pollfd));
		descriptor.fd = http_receive->cr->socket->sock_fd;
		descriptor.events = POLLIN;

		const int wait = (remaining < HTTP_CERVER_DRAIN_WAIT_MILLISECONDS) ?
			remaining : HTTP_CERVER_DRAIN_WAIT_MILLISECONDS;

		// an error of the socket is the one of the receive that follows, and one of the poll ends the read
		const int polled = poll (&descriptor, 1, wait);

		*ready = (polled > 0);

		if ((polled < 0) && (errno != EINTR)) error = errno;
	}

	return error;

}

// waits until the connection has bytes to read, or the time of the read ends, or the one that its cerver gave to
// its connections when it stopped
// returns the errno of what ended the wait without bytes, 0 otherwise
static int http_receive_source_wait (const HttpReceive *http_receive, const struct timespec *deadline) {

	int error = 0;

	bool ready = socket_pending (http_receive->cr->socket);
	while (!error && !ready) error = http_receive_source_wait_part (http_receive, deadline, &ready);

	return error;

}

// receives more bytes of the connection into its buffer, once it has them or what ended the wait for them
// returns 0 on success, the errno of a client that left, that sent nothing in time, or of a cerver that stopped
static int http_receive_source_receive (HttpReceive *http_receive, const struct timespec *deadline) {

	HttpReceiveSource *source = &http_receive->source;
	CerverReceive *cr = http_receive->cr;

	// a thread of the pool that had no memory for its buffer: a receive without space looks like a client that left
	if (!source->size) return ENOMEM;

	int error = http_receive_source_wait (http_receive, deadline);
	if (error) return error;

	// it never waits here, where the time of the read and the end of the cerver are not seen: the bytes that came can
	// be only a part of a record of TLS
	const ssize_t received = socket_receive (cr->socket, source->buffer, source->size, MSG_DONTWAIT);

	if (received > 0) {
		source->length = (size_t) received;
		source->position = 0;
		source->refilled = true;

		http_receive->received += (size_t) received;

		CERVER_STATS_ADD (cr->cerver->stats->total_n_receives_done, 1);
		CERVER_STATS_ADD (cr->cerver->stats->total_bytes_received, (u64) received);
	}

	else if (!received) {
		http_receive_client_left (http_receive, 0);

		error = ECONNRESET;
	}

	else if ((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR)) {
		error = errno;

		http_receive_client_left (http_receive, error);
	}

	return error;

}

// the body of a request of HTTP/1.1 is read from the buffer of its connection: the parser gives the bytes that
// the buffer has, and more are received into it while the body lasts
static ssize_t http_receive_body_read_source (
	HttpReceive *http_receive, void *buffer, const size_t size
) {

	HttpReceiveSource *source = &http_receive->source;

	if (source->carry_length) return (ssize_t) http_receive_source_carry_take (source, buffer, size);

	source->target = (char *) buffer;
	source->target_size = size;
	source->target_length = 0;

	// one time for all the read: the bytes of a client that are not of its body, like the size of a chunk or a part of
	// a record of TLS, do not give it more
	struct timespec time = { 0, 0 };
	const struct timespec *deadline = http_receive_body_deadline (http_receive, &time);

	int error = 0;

	while (!error && !source->target_length && !source->ended) {
		// a parser that stopped in the body goes on, also when it has no more bytes: it has its end to give
		if ((source->position < source->length) || source->paused) error = http_receive_source_parse (http_receive);

		else error = http_receive_source_receive (http_receive, deadline);
	}

	source->target = NULL;
	source->target_size = 0;

	// like read (): the bytes that arrived before what ended the body are given first,
	// and the error is the result of the read that follows
	if (error && source->target_length) {
		http_receive->body_error = error;
		error = 0;
	}

	if (error) {
		errno = error;

		return -1;
	}

	return (ssize_t) source->target_length;

}

#pragma endregion

#pragma region read

ssize_t http_request_body_read (
	HttpRequest *http_request, void *buffer, const size_t size
) {

	if (!http_request_body_is_streaming (http_request) || !buffer || !size) {
		errno = EINVAL;

		return -1;
	}

	HttpReceive *http_receive = http_request->receive;

	// what ended the body ends it for every read that follows, once the bytes that came before it were read
	const bool pending = !http_receive->http2 && http_receive->source.carry_length;

	if (http_receive->body_error && !pending) {
		errno = http_receive->body_error;

		return -1;
	}

	const ssize_t bytes = http_receive->http2 ?
		http_receive_body_read_stream (http_receive, buffer, size) :
		http_receive_body_read_source (http_receive, buffer, size);

	if (bytes < 0) http_receive->body_error = errno;

	return bytes;

}

#pragma endregion
