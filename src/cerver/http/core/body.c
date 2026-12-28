#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <sys/types.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/http/core/body.h"
#include "cerver/http/core/connection.h"
#include "cerver/http/core/context.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/requests/body.h"

#pragma region events

const char *cerver_http_body_event_string (const CerverHttpBodyEvent event) {

	switch (event) {
		#define XX(num, name, text, description) case CERVER_HTTP_BODY_EVENT_##name: return #text;
		CERVER_HTTP_BODY_EVENT_MAP (XX)
		#undef XX

		default: break;
	}

	return "Undefined";

}

bool cerver_http_request_body_is_streaming (const CerverHttpContext *context) {

	return context && context->body_streaming;

}

u8 cerver_http_request_body_receive (
	CerverHttpContext *context, CerverHttpBodyHandler handler, void *data
) {

	return (handler && cerver_http_request_body_is_streaming (context) && http_context_can_defer (context)) ?
		http_connection_body_receive (context->connection, handler, data) : 1;

}

static bool http_request_body_is_ready (const CerverHttpContext *context) {

	return cerver_http_request_body_is_streaming (context) && http_connection_body_is_ready (context->connection);

}

void cerver_http_request_body_pause (CerverHttpContext *context) {

	if (http_request_body_is_ready (context)) http_connection_body_pause (context->connection);

}

void cerver_http_request_body_resume (CerverHttpContext *context) {

	if (http_request_body_is_ready (context)) http_connection_body_resume (context->connection);

}

#pragma endregion

#pragma region reader

// the loop adds the pieces and a thread takes them, both with the mutex
struct HttpBodyReader {

	pthread_mutex_t mutex;
	pthread_cond_t arrived;

	HttpConnection *connection;

	// the bytes that were not read start at offset
	char *data;
	size_t size;
	size_t offset;
	size_t length;

	// the loop does not read the client until the thread takes what waits
	bool full;

	// the last event arrived, and its errno: 0 for a body that ended
	bool finished;
	int error;

};

static struct HttpBodyReader *http_body_reader_new (HttpConnection *connection) {

	struct HttpBodyReader *reader = (struct HttpBodyReader *) calloc (1, sizeof (struct HttpBodyReader));
	if (reader) {
		reader->connection = connection;

		reader->size = HTTP_BODY_READER_SIZE;
		reader->data = (char *) malloc (reader->size);
		if (reader->data) {
			(void) pthread_mutex_init (&reader->mutex, NULL);
			(void) pthread_cond_init (&reader->arrived, NULL);
		}

		else {
			free (reader);
			reader = NULL;
		}
	}

	return reader;

}

void http_body_reader_delete (struct HttpBodyReader *reader) {

	if (reader) {
		(void) pthread_cond_destroy (&reader->arrived);
		(void) pthread_mutex_destroy (&reader->mutex);

		free (reader->data);

		free (reader);
	}

}

// room for a piece after the bytes that wait, that go to the start first
// returns false without memory
static bool http_body_reader_reserve (struct HttpBodyReader *reader, const size_t length) {

	bool reserved = true;

	if ((reader->offset + reader->length + length) > reader->size) {
		if (reader->length) (void) memmove (reader->data, reader->data + reader->offset, reader->length);
		reader->offset = 0;

		const size_t needed = reader->length + length;
		if (needed > reader->size) {
			char *data = (char *) realloc (reader->data, needed);
			if (data) {
				reader->data = data;
				reader->size = needed;
			}

			reserved = (data != NULL);
		}
	}

	return reserved;

}

static int http_body_event_error (const CerverHttpBodyEvent event) {

	int error = 0;

	switch (event) {
		case CERVER_HTTP_BODY_EVENT_TOO_LARGE: error = EFBIG; break;
		case CERVER_HTTP_BODY_EVENT_INVALID: error = EBADMSG; break;
		case CERVER_HTTP_BODY_EVENT_TIMEOUT: error = ETIMEDOUT; break;
		case CERVER_HTTP_BODY_EVENT_CLIENT_LEFT: error = ECONNRESET; break;
		case CERVER_HTTP_BODY_EVENT_CANCELED: error = ECANCELED; break;

		default: break;
	}

	return error;

}

// a body that lost a piece ended for its thread, whatever the loop still gives
static void http_body_reader_piece (struct HttpBodyReader *reader, const void *piece, const size_t length) {

	if (!reader->finished) {
		if (http_body_reader_reserve (reader, length)) {
			(void) memcpy (reader->data + reader->offset + reader->length, piece, length);
			reader->length += length;
		}

		else {
			reader->finished = true;
			reader->error = ENOMEM;
		}

		if (reader->finished || (reader->length >= HTTP_BODY_READER_SIZE)) {
			reader->full = true;

			http_connection_body_pause (reader->connection);
		}
	}

}

static void http_body_reader_event (
	CerverHttpContext *context, const CerverHttpBodyEvent event,
	const void *piece, const size_t length, void *data
) {

	(void) context;

	struct HttpBodyReader *reader = (struct HttpBodyReader *) data;

	(void) pthread_mutex_lock (&reader->mutex);

	if (event == CERVER_HTTP_BODY_EVENT_PIECE) {
		http_body_reader_piece (reader, piece, length);
	}

	else if (!reader->finished) {
		reader->finished = true;
		reader->error = http_body_event_error (event);
	}

	(void) pthread_cond_signal (&reader->arrived);

	(void) pthread_mutex_unlock (&reader->mutex);

}

// waits for bytes or for the end of the body: the loop has its times, and always gives its last event
static ssize_t http_body_reader_read (struct HttpBodyReader *reader, void *buffer, const size_t size) {

	ssize_t retval = 0;

	int error = 0;
	bool resumes = false;

	(void) pthread_mutex_lock (&reader->mutex);

	while (!reader->length && !reader->finished) (void) pthread_cond_wait (&reader->arrived, &reader->mutex);

	if (reader->length) {
		const size_t taken = (size < reader->length) ? size : reader->length;

		(void) memcpy (buffer, reader->data + reader->offset, taken);

		reader->length -= taken;
		reader->offset = reader->length ? (reader->offset + taken) : 0;

		resumes = reader->full && !reader->finished && (reader->length <= HTTP_BODY_READER_RESUME);
		if (resumes) reader->full = false;

		retval = (ssize_t) taken;
	}

	else {
		error = reader->error;
	}

	(void) pthread_mutex_unlock (&reader->mutex);

	if (resumes) http_connection_body_resume (reader->connection);

	if (error) {
		errno = error;
		retval = -1;
	}

	return retval;

}

// the first read of a thread starts the body: nothing of it is received before
// returns the reader; NULL with errno for a body that a method takes, or without memory
static struct HttpBodyReader *http_body_reader_get (HttpConnection *connection) {

	HttpConnectionBody *body = &connection->body;

	if (body->reader) return body->reader;

	if (body->handler) {
		errno = EINVAL;
		return NULL;
	}

	body->reader = http_body_reader_new (connection);
	if (body->reader) {
		body->data = body->reader;
		body->handler = http_body_reader_event;

		http_connection_body_ask (connection);
	}

	else {
		errno = ENOMEM;
	}

	return body->reader;

}

ssize_t cerver_http_request_body_read (
	CerverHttpContext *context, void *buffer, const size_t size
) {

	ssize_t retval = -1;

	// the loop that would wait is the one that gives the bytes
	if (
		buffer && size && http_request_body_is_ready (context)
		&& !http_connection_is_in_loop (context->connection)
	) {
		struct HttpBodyReader *reader = http_body_reader_get (context->connection);
		if (reader) retval = http_body_reader_read (reader, buffer, size);
	}

	else {
		errno = EINVAL;
	}

	return retval;

}

#pragma endregion
