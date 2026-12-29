#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/events/internal.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"

// what any thread does with a request that was sent: it asks its loop, that is the only one that changes it. A
// request is in the queue of its loop once, with everything that was asked since then, and the loop leaves it with
// the same mutex: what is asked after it does nothing

#define HTTP_CLIENT_CHUNK_FORMAT				"%zx\r\n"

static const char http_client_chunk_end[] = { "\r\n" };
#define HTTP_CLIENT_CHUNK_END_LENGTH			(sizeof (http_client_chunk_end) - 1)

static const char http_client_chunk_last[] = { "0\r\n\r\n" };
#define HTTP_CLIENT_CHUNK_LAST_LENGTH			(sizeof (http_client_chunk_last) - 1)

#pragma region references

CerverHttpClientRequest *cerver_http_client_request_reference (
	CerverHttpClientRequest *request
) {

	if (request) (void) __atomic_add_fetch (&request->references, 1, __ATOMIC_SEQ_CST);

	return request;

}

void cerver_http_client_request_release (
	CerverHttpClientRequest *request
) {

	if (request && !__atomic_sub_fetch (&request->references, 1, __ATOMIC_SEQ_CST)) http_client_request_free (request);

}

void http_client_request_discard (CerverHttpClientRequest *request) {

	(void) pthread_mutex_lock (&request->mutex);

	request->gone = true;

	(void) pthread_mutex_unlock (&request->mutex);

	cerver_http_client_request_release (request);

}

#pragma endregion

#pragma region asks

// the source is given with the mutex: its loop takes the same one before it leaves the request. What is asked before
// the request is sent waits for its start
static void http_client_request_ask_locked (CerverHttpClientRequest *request, const unsigned int asks) {

	if (!request->gone) {
		request->asked |= asks;

		if (asks & HTTP_CLIENT_ASK_START) request->started = true;

		if (request->started && !request->given) {
			request->given = true;

			event_loop_source_give (&request->source);
		}
	}

}

void http_client_request_ask (CerverHttpClientRequest *request, const unsigned int asks) {

	(void) pthread_mutex_lock (&request->mutex);

	http_client_request_ask_locked (request, asks);

	(void) pthread_mutex_unlock (&request->mutex);

}

void cerver_http_client_request_pause (
	CerverHttpClientRequest *request
) {

	if (request) __atomic_store_n (&request->paused, true, __ATOMIC_SEQ_CST);

}

// with the mutex: the timer of the request sees the pause, or that the loop was asked to go on
void cerver_http_client_request_resume (
	CerverHttpClientRequest *request
) {

	if (request) {
		(void) pthread_mutex_lock (&request->mutex);

		if (__atomic_exchange_n (&request->paused, false, __ATOMIC_SEQ_CST)) {
			http_client_request_ask_locked (request, HTTP_CLIENT_ASK_RESUME);
		}

		(void) pthread_mutex_unlock (&request->mutex);
	}

}

void cerver_http_client_request_cancel (
	CerverHttpClientRequest *request
) {

	if (request) {
		__atomic_store_n (&request->cancelled, true, __ATOMIC_SEQ_CST);

		http_client_request_ask (request, HTTP_CLIENT_ASK_CANCEL);
	}

}

void http_client_request_active (CerverHttpClientRequest *request, const u64 now) {

	// a request that was paused when its time ended has none until it goes on
	if (request->inactivity && request->deadline) request->deadline = now + request->inactivity;

}

#pragma endregion

#pragma region write

// the length that the head of a request promised was written, or it promised none
static bool http_client_parts_are_whole (const HttpClientParts *parts) {

	return (parts->promised == SIZE_MAX) || (parts->written == parts->promised);

}

void http_client_parts_end (HttpClientParts *parts) {

	free (parts->waiting.bytes);
	free (parts->flowing.bytes);

	(void) memset (parts, 0, sizeof (HttpClientParts));

}

static bool http_client_part_add (HttpClientPart *part, const void *data, const size_t length) {

	const size_t around = HTTP_CLIENT_PARTS_START + HTTP_CLIENT_PARTS_END;

	// the capacity is doubled: a length that would overflow it has no memory
	const bool fits = length < ((SIZE_MAX / 2) - around - part->length);

	const bool added = fits
		&& http_client_buffer_reserve (&part->bytes, &part->capacity, part->length + length + around);

	if (added) {
		(void) memcpy (part->bytes + HTTP_CLIENT_PARTS_START + part->length, data, length);

		part->length += length;
	}

	return added;

}

static CerverHttpClientWrite http_client_parts_add (
	CerverHttpClientRequest *request, const void *data, const size_t length
) {

	HttpClientParts *parts = &request->parts;

	CerverHttpClientWrite result = CERVER_HTTP_CLIENT_WRITE_FAILED;

	// more than what its head promised: the request can not end well
	if (length > (parts->promised - parts->written)) {
		parts->ended = true;

		http_client_request_ask_locked (request, HTTP_CLIENT_ASK_BROKEN);
	}

	else if (!length) {
		result = CERVER_HTTP_CLIENT_WRITE_DONE;
	}

	else if (parts->unsent && ((parts->unsent + length) > HTTP_CLIENT_PARTS_LIMIT)) {
		parts->full = true;

		result = CERVER_HTTP_CLIENT_WRITE_FULL;
	}

	else if (http_client_part_add (&parts->waiting, data, length)) {
		parts->written += length;
		parts->unsent += length;

		http_client_request_ask_locked (request, HTTP_CLIENT_ASK_WRITE);

		result = CERVER_HTTP_CLIENT_WRITE_DONE;
	}

	return result;

}

CerverHttpClientWrite cerver_http_client_request_write (
	CerverHttpClientRequest *request, const void *data, const size_t length
) {

	CerverHttpClientWrite result = CERVER_HTTP_CLIENT_WRITE_FAILED;

	if (request && (data || !length)) {
		(void) pthread_mutex_lock (&request->mutex);

		const bool takes = request->parts.used && !request->parts.ended && !request->gone
			&& !__atomic_load_n (&request->cancelled, __ATOMIC_SEQ_CST);

		if (takes) result = http_client_parts_add (request, data, length);

		(void) pthread_mutex_unlock (&request->mutex);
	}

	return result;

}

u8 cerver_http_client_request_write_end (
	CerverHttpClientRequest *request
) {

	u8 retval = 1;

	if (request) {
		HttpClientParts *parts = &request->parts;

		(void) pthread_mutex_lock (&request->mutex);

		if (parts->used && !parts->ended && !request->gone) {
			parts->ended = true;

			const bool whole = http_client_parts_are_whole (parts);

			http_client_request_ask_locked (request, whole ? HTTP_CLIENT_ASK_WRITE : HTTP_CLIENT_ASK_BROKEN);

			retval = whole ? 0 : 1;
		}

		(void) pthread_mutex_unlock (&request->mutex);
	}

	return retval;

}

#pragma endregion

#pragma region send

bool http_client_parts_are_done (const HttpClientParts *parts) {

	return !parts->used || parts->finished || (parts->flowed == parts->promised);

}

// the bytes that wait are the ones that are sent now, when nothing else is
// returns whether nothing is written after them: a body that ended before its length is not over, it fails
static bool http_client_parts_swap (CerverHttpClientRequest *request) {

	HttpClientParts *parts = &request->parts;

	(void) pthread_mutex_lock (&request->mutex);

	if (parts->offset == parts->flowing.length) {
		const HttpClientPart empty = parts->flowing;

		parts->flowing = parts->waiting;
		parts->offset = 0;

		parts->waiting = empty;
		parts->waiting.length = 0;
	}

	const bool last = parts->ended && !parts->waiting.length && http_client_parts_are_whole (parts);

	(void) pthread_mutex_unlock (&request->mutex);

	return last;

}

// bytes of the body were sent. The handler is called without the mutex: it writes more
static void http_client_parts_drain (CerverHttpClientRequest *request, const size_t length) {

	HttpClientParts *parts = &request->parts;

	(void) pthread_mutex_lock (&request->mutex);

	parts->unsent -= length;

	const bool drained = parts->full && !parts->unsent;
	if (drained) parts->full = false;

	(void) pthread_mutex_unlock (&request->mutex);

	if (drained && parts->on_drained) parts->on_drained (request->data);

}

// the size of a chunk goes right before its bytes, and what ends it right after them
static void http_client_parts_chunk (CerverHttpClientRequest *request, const bool last) {

	HttpClientPart *part = &request->parts.flowing;

	char size[HTTP_CLIENT_PARTS_START + 1] = { 0 };
	const size_t size_length = (size_t) snprintf (size, sizeof (size), HTTP_CLIENT_CHUNK_FORMAT, part->length);

	char *start = part->bytes + HTTP_CLIENT_PARTS_START - size_length;
	char *end = part->bytes + HTTP_CLIENT_PARTS_START + part->length;

	(void) memcpy (start, size, size_length);

	(void) memcpy (end, http_client_chunk_end, HTTP_CLIENT_CHUNK_END_LENGTH);
	end += HTTP_CLIENT_CHUNK_END_LENGTH;

	if (last) {
		(void) memcpy (end, http_client_chunk_last, HTTP_CLIENT_CHUNK_LAST_LENGTH);
		end += HTTP_CLIENT_CHUNK_LAST_LENGTH;
	}

	request->sending = start;
	request->output_length = (size_t) (end - start);

}

bool http_client_parts_next (CerverHttpClientRequest *request) {

	HttpClientParts *parts = &request->parts;

	bool next = false;

	if (parts->used && !parts->finished) {
		const bool chunked = (parts->promised == SIZE_MAX);
		const bool last = http_client_parts_swap (request);

		HttpClientPart *part = &parts->flowing;

		next = part->length || (last && chunked);

		if (part->length && chunked) {
			http_client_parts_chunk (request, last);
		}

		else if (part->length) {
			request->sending = part->bytes + HTTP_CLIENT_PARTS_START;
			request->output_length = part->length;
		}

		else if (next) {
			request->sending = http_client_chunk_last;
			request->output_length = HTTP_CLIENT_CHUNK_LAST_LENGTH;
		}

		if (next) {
			request->sent = 0;
			request->encrypted = 0;

			parts->taken = true;
			parts->flowed += part->length;

			// an end that is not sent here is of the head, that can go again by a connection of HTTP/2
			parts->finished = last;
		}
	}

	return next;

}

void http_client_parts_sent (CerverHttpClientRequest *request) {

	HttpClientParts *parts = &request->parts;

	const size_t length = parts->flowing.length - parts->offset;
	if (length) {
		parts->offset = parts->flowing.length;

		http_client_parts_drain (request, length);
	}

}

const u8 *http_client_parts_peek (CerverHttpClientRequest *request, size_t *length, bool *last) {

	HttpClientParts *parts = &request->parts;

	*last = http_client_parts_swap (request);
	*length = parts->flowing.length - parts->offset;

	return *length ? ((const u8 *) parts->flowing.bytes + HTTP_CLIENT_PARTS_START + parts->offset) : NULL;

}

void http_client_parts_framed (CerverHttpClientRequest *request, const size_t length, const bool last) {

	HttpClientParts *parts = &request->parts;

	parts->taken = true;
	parts->offset += length;
	parts->flowed += length;
	parts->finished = last;

	if (length) http_client_parts_drain (request, length);

}

#pragma endregion
