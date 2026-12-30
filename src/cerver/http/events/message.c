#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/events.h"
#include "cerver/http/events/internal.h"
#include "cerver/http/websockets/text.h"

// the size of a chunk in hex and its line break, that are written before the lines
#define HTTP_EVENTS_CHUNK_HEADER_SIZE			24

#define HTTP_EVENTS_RETRY_SIZE					32

static const char http_events_chunk_end[] = "\r\n";
static const size_t http_events_chunk_end_length = sizeof (http_events_chunk_end) - 1;

static const char http_events_last_chunk[] = "0\r\n\r\n";
static const size_t http_events_last_chunk_length = sizeof (http_events_last_chunk) - 1;

static const char http_events_field_name[] = "event: ";
static const char http_events_field_id[] = "id: ";
static const char http_events_field_data[] = "data: ";

#pragma region valid

static bool http_event_line_is_valid (const char *line) {

	return !line || (!strpbrk (line, "\r\n") && http_web_socket_text_check (line, strlen (line)));

}

bool http_event_is_valid (const HttpEvent *event) {

	return http_event_line_is_valid (event->name)
		&& http_event_line_is_valid (event->id)
		&& (!event->length || (event->data && http_web_socket_text_check (event->data, event->length)));

}

#pragma endregion

#pragma region lines

// the bytes of a line of the data, that ends with CR, LF or both
// returns where the next line starts, over the length when it was the last one
static size_t http_event_data_line (const HttpEvent *event, const size_t from, size_t *line_length) {

	size_t end = from;
	while ((end < event->length) && (event->data[end] != '\r') && (event->data[end] != '\n')) end += 1;

	*line_length = end - from;

	const bool pair = ((end + 1) < event->length) && (event->data[end] == '\r') && (event->data[end + 1] == '\n');

	return end + (pair ? 2 : 1);

}

static char *http_event_write (char *destination, const char *bytes, const size_t length) {

	if (length) (void) memcpy (destination, bytes, length);

	return destination + length;

}

static size_t http_event_field_size (const char *field, const char *value) {

	return value ? (strlen (field) + strlen (value) + 1) : 0;

}

static char *http_event_field_write (char *destination, const char *field, const char *value) {

	char *end = destination;

	if (value) {
		end = http_event_write (end, field, strlen (field));
		end = http_event_write (end, value, strlen (value));
		end = http_event_write (end, "\n", 1);
	}

	return end;

}

// an event without data has an empty line of it: without one the client ignores the event
static size_t http_event_data_size (const HttpEvent *event) {

	size_t size = 0;

	size_t from = 0;
	do {
		size_t line_length = 0;
		from = http_event_data_line (event, from, &line_length);

		size += (sizeof (http_events_field_data) - 1) + line_length + 1;
	} while (from <= event->length);

	return size;

}

static char *http_event_data_write (char *destination, const HttpEvent *event) {

	char *end = destination;

	size_t from = 0;
	do {
		const size_t line = from;

		size_t line_length = 0;
		from = http_event_data_line (event, from, &line_length);

		end = http_event_write (end, http_events_field_data, sizeof (http_events_field_data) - 1);
		end = http_event_write (end, line_length ? (event->data + line) : NULL, line_length);
		end = http_event_write (end, "\n", 1);
	} while (from <= event->length);

	return end;

}

#pragma endregion

#pragma region message

// a message with a place for its lines
static HttpEventMessage *http_event_message_new (const size_t length) {

	HttpEventMessage *message = (HttpEventMessage *) malloc (
		sizeof (HttpEventMessage) + HTTP_EVENTS_CHUNK_HEADER_SIZE + length + http_events_chunk_end_length
	);

	if (message) {
		message->references = 1;
		message->first = HTTP_EVENTS_CHUNK_HEADER_SIZE;
		message->size = 0;
		message->start = HTTP_EVENTS_CHUNK_HEADER_SIZE;
		message->length = length;
	}

	return message;

}

// the header of the chunk ends where the lines start
static void http_event_message_frame (HttpEventMessage *message) {

	char header[HTTP_EVENTS_CHUNK_HEADER_SIZE] = { 0 };
	const int written = snprintf (header, HTTP_EVENTS_CHUNK_HEADER_SIZE, "%zx\r\n", message->length);
	const size_t header_length = (written > 0) ? (size_t) written : 0;

	message->first = message->start - header_length;
	message->size = header_length + message->length + http_events_chunk_end_length;

	(void) memcpy (message->bytes + message->first, header, header_length);
	(void) memcpy (
		message->bytes + message->start + message->length, http_events_chunk_end, http_events_chunk_end_length
	);

}

HttpEventMessage *http_event_message_create (const HttpEvent *event) {

	const size_t length = http_event_field_size (http_events_field_name, event->name)
		+ http_event_field_size (http_events_field_id, event->id)
		+ http_event_data_size (event) + 1;

	HttpEventMessage *message = http_event_message_new (length);
	if (message) {
		char *end = message->bytes + message->start;

		end = http_event_field_write (end, http_events_field_name, event->name);
		end = http_event_field_write (end, http_events_field_id, event->id);
		end = http_event_data_write (end, event);
		(void) http_event_write (end, "\n", 1);

		http_event_message_frame (message);
	}

	return message;

}

HttpEventMessage *http_event_message_raw (const char *lines, const size_t length) {

	HttpEventMessage *message = http_event_message_new (length ? length : http_events_last_chunk_length);
	if (message) {
		if (length) {
			(void) memcpy (message->bytes + message->start, lines, length);
			http_event_message_frame (message);
		}

		else {
			(void) memcpy (message->bytes + message->first, http_events_last_chunk, http_events_last_chunk_length);
			message->size = http_events_last_chunk_length;
			message->length = 0;
		}
	}

	return message;

}

HttpEventMessage *http_event_message_retry (const unsigned int milliseconds) {

	char lines[HTTP_EVENTS_RETRY_SIZE] = { 0 };
	const int written = snprintf (lines, HTTP_EVENTS_RETRY_SIZE, "retry: %u\n\n", milliseconds);

	return (written > 0) ? http_event_message_raw (lines, (size_t) written) : NULL;

}

HttpEventMessage *http_event_message_retain (HttpEventMessage *message) {

	(void) __atomic_add_fetch (&message->references, 1, __ATOMIC_RELAXED);

	return message;

}

void http_event_message_release (HttpEventMessage *message) {

	if (message && !__atomic_sub_fetch (&message->references, 1, __ATOMIC_ACQ_REL)) free (message);

}

bool http_event_message_is_equal (const HttpEventMessage *one, const HttpEventMessage *two) {

	return (one->size == two->size) && !memcmp (one->bytes + one->first, two->bytes + two->first, one->size);

}

size_t http_event_message_cost (const HttpEventMessage *message) {

	return message->size + HTTP_EVENTS_MESSAGE_OVERHEAD;

}

#pragma endregion
