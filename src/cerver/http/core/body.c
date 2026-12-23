#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <sys/types.h>

#include "cerver/types/types.h"

#include "cerver/network/socket.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/internal.h"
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

	return bytes;

}

ssize_t http_request_body_read (
	HttpRequest *http_request, void *buffer, const size_t size
) {

	if (!http_request_body_is_streaming (http_request) || !buffer || !size) {
		errno = EINVAL;

		return -1;
	}

	HttpReceive *http_receive = http_request->receive;

	// what ended the body ends it for every read that follows
	if (http_receive->body_error) {
		errno = http_receive->body_error;

		return -1;
	}

	const ssize_t bytes = http_receive_body_read_stream (http_receive, buffer, size);

	if (bytes < 0) http_receive->body_error = errno;

	else http_receive->body_size += (size_t) bytes;

	return bytes;

}

#pragma endregion
