#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

// the last two bits of the id of a stream that a client opens for a request, and what is after them
#define HTTP3_PRIORITY_ID_MASK				0x03
#define HTTP3_PRIORITY_ID_SHIFT				2

// the streams of a connection that are not of a request go before all of its responses
#define HTTP3_PRIORITY_RESPONSES			1

#pragma region streams

// the priority of a response that is used now
static Http2Priority http3_stream_priority (const Http3Stream *stream) {

	const Http2PriorityOverride *override = &stream->override;

	Http2Priority priority = stream->priority;
	if (!stream->connection->prioritized) priority.incremental = true;

	if (override->urgency) priority.urgency = override->priority.urgency;
	if (override->incremental) priority.incremental = override->priority.incremental;

	return priority;

}

static void http3_stream_priority_apply (Http3Stream *stream) {

	const Http2Priority priority = http3_stream_priority (stream);

	quic_stream_prioritize (stream->quic, (u8) (priority.urgency + HTTP3_PRIORITY_RESPONSES), !priority.incremental);

}

u8 http3_stream_urgency (const Http3Stream *stream) {

	return http3_stream_priority (stream).urgency;

}

void http3_stream_priority_route (Http3Stream *stream, const Http2Priority *priority) {

	stream->override.priority = *priority;
	stream->override.urgency = true;
	stream->override.incremental = true;

	http3_stream_priority_apply (stream);

}

void http3_stream_priority_response (Http3Stream *stream, const char *value, const size_t length) {

	http2_priority_override (&stream->override, value, length);

	http3_stream_priority_apply (stream);

}

#pragma endregion

#pragma region client

// the first priority of a client changes the default one of all its requests
static void http3_connection_prioritized (Http3Connection *connection) {

	if (!connection->prioritized) {
		connection->prioritized = true;

		for (Http3Stream *stream = connection->streams; stream; stream = stream->next) {
			if ((stream->kind == HTTP3_STREAM_KIND_REQUEST) && !stream->done) http3_stream_priority_apply (stream);
		}
	}

}

// the position of the priority of a request that did not arrive yet, the end of the list without one
static unsigned int http3_priority_find (const Http3Connection *connection, const u64 id) {

	unsigned int index = 0;
	while ((index < connection->n_updates) && (connection->updates[index].id != id)) index++;

	return index;

}

static void http3_priority_remove (Http3Connection *connection, const unsigned int index) {

	connection->n_updates -= 1;

	(void) memmove (
		&connection->updates[index], &connection->updates[index + 1],
		(connection->n_updates - index) * sizeof (Http3PriorityUpdate)
	);

}

// a request has one, and only the last ones are kept
static void http3_priority_remember (Http3Connection *connection, const u64 id, const Http2Priority *priority) {

	const unsigned int index = http3_priority_find (connection, id);
	if (index < connection->n_updates) http3_priority_remove (connection, index);
	else if (connection->n_updates == HTTP3_PRIORITY_UPDATES) http3_priority_remove (connection, 0);

	Http3PriorityUpdate *update = &connection->updates[connection->n_updates];
	update->id = id;
	update->priority = *priority;

	connection->n_updates += 1;

}

void http3_stream_priority_begin (Http3Stream *stream) {

	Http3Connection *connection = stream->connection;

	http2_priority_init (&stream->priority);

	const unsigned int index = http3_priority_find (connection, stream->quic->id);
	if (index < connection->n_updates) {
		stream->priority = connection->updates[index].priority;
		stream->updated = true;
		http3_priority_remove (connection, index);
	}

	http3_stream_priority_apply (stream);

}

void http3_priority_field (Http3Connection *connection, const Http2HpackField *field) {

	const size_t length = strlen (HTTP2_PRIORITY_HEADER);
	if ((field->name_length == length) && !memcmp (field->name, HTTP2_PRIORITY_HEADER, length)) {
		if (!connection->head_prioritized) http2_priority_init (&connection->head_priority);

		// a value that is not valid is ignored
		if (http2_priority_parse (&connection->head_priority, field->value, field->value_length)) {
			connection->head_prioritized = true;
		}
	}

}

void http3_stream_priority_head (Http3Stream *stream) {

	Http3Connection *connection = stream->connection;

	if (connection->head_prioritized) {
		connection->head_prioritized = false;

		http3_connection_prioritized (connection);

		if (!stream->updated) {
			stream->priority = connection->head_priority;
			http3_stream_priority_apply (stream);
		}
	}

}

Http3Error http3_connection_priority_update (
	Http3Connection *connection, const u64 id, const char *value, const size_t length
) {

	Http3Error error = HTTP3_ERROR_NONE;

	// it is not of a request, or of one that its client can not open yet
	if ((id & HTTP3_PRIORITY_ID_MASK) || ((id >> HTTP3_PRIORITY_ID_SHIFT) >= connection->quic->peer[0].limit)) {
		error = HTTP3_ERROR_ID_ERROR;
	}

	else {
		// the members that the value does not have are the default ones
		Http2Priority priority;
		http2_priority_init (&priority);

		if (http2_priority_parse (&priority, value, length)) {
			http3_connection_prioritized (connection);

			Http3Stream *stream = connection->streams;
			while (stream && (stream->done || (stream->quic->id != id))) stream = stream->next;

			if (stream) {
				stream->priority = priority;
				stream->updated = true;
				http3_stream_priority_apply (stream);
			}

			// the one of a request that ended is ignored
			else if (id >= connection->next_request) http3_priority_remember (connection, id, &priority);
		}
	}

	return error;

}

#pragma endregion
