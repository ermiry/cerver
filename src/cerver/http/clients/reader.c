#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/clients/reader.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/parser/api.h"
#include "cerver/http/parser/helpers.h"
#include "cerver/http/parser/llhttp.h"

// the first bytes of a buffer of the reader, they double when they are full
#define HTTP_REQUEST_CLIENT_READER_BUFFER_INITIAL_SIZE		(1 << 9)
#define HTTP_REQUEST_CLIENT_READER_BUFFER_GROWTH			2

// the first status of all, the first one that is not interim, and the one of a protocol switch
#define HTTP_REQUEST_CLIENT_READER_STATUS_FIRST				100
#define HTTP_REQUEST_CLIENT_READER_STATUS_FINAL				200
#define HTTP_REQUEST_CLIENT_READER_STATUS_SWITCHING			101

// what a callback of the parser returns to stop it with an error
#define HTTP_REQUEST_CLIENT_READER_PARSER_STOP				(-1)

// a callback of the parser that tells it that the response has no body
#define HTTP_REQUEST_CLIENT_READER_PARSER_SKIP_BODY			1

// the value of a header that has no bytes
static const char http_request_client_reader_empty[] = { "" };

#pragma region buffer

// bytes that grow when they are needed
typedef struct HttpRequestClientReaderBuffer {

	char *bytes;
	size_t size;
	size_t used;

} HttpRequestClientReaderBuffer;

// the size that holds what is used and some more bytes, doubling
static size_t http_request_client_reader_buffer_next_size (
	const HttpRequestClientReaderBuffer *buffer, const size_t more
) {

	size_t size = buffer->size ? buffer->size : HTTP_REQUEST_CLIENT_READER_BUFFER_INITIAL_SIZE;
	while (size < (buffer->used + more)) size *= HTTP_REQUEST_CLIENT_READER_BUFFER_GROWTH;

	return size;

}

static bool http_request_client_reader_buffer_reserve (
	HttpRequestClientReaderBuffer *buffer, const size_t more
) {

	bool retval = true;

	if ((buffer->used + more) > buffer->size) {
		const size_t size = http_request_client_reader_buffer_next_size (buffer, more);

		char *bytes = (char *) realloc (buffer->bytes, size);
		if (bytes) {
			buffer->bytes = bytes;
			buffer->size = size;
		}

		else retval = false;
	}

	return retval;

}

static bool http_request_client_reader_buffer_append (
	HttpRequestClientReaderBuffer *buffer, const char *bytes, const size_t length
) {

	const bool reserved = http_request_client_reader_buffer_reserve (buffer, length);
	if (reserved && length) {
		(void) memcpy (buffer->bytes + buffer->used, bytes, length);
		buffer->used += length;
	}

	return reserved;

}

static void http_request_client_reader_buffer_end (HttpRequestClientReaderBuffer *buffer) {

	free (buffer->bytes);

	(void) memset (buffer, 0, sizeof (HttpRequestClientReaderBuffer));

}

#pragma endregion

#pragma region reader

struct HttpRequestClientReader {

	HttpRequestClientSink sink;

	// the request was a HEAD one: the headers of its response describe a body that it does not have
	bool head_request;

	llhttp_t parser;
	llhttp_settings_t settings;

	// the header that is being read, and the ones of the response
	HttpRequestClientReaderBuffer field;
	HttpRequestClientReaderBuffer value;
	HttpHeaders headers;

	unsigned int status;

	// the sink got the head of the final response, and its end
	bool has_head;
	bool complete;

	// what stopped the reader
	HttpRequestClientReaderError error;

};

static int http_request_client_reader_stop (
	HttpRequestClientReader *reader, const HttpRequestClientReaderError error
) {

	reader->error = error;

	return HTTP_REQUEST_CLIENT_READER_PARSER_STOP;

}

// a part of the name or of the value of a header: one that can not be in the headers of the response is not kept
static int http_request_client_reader_header (
	HttpRequestClientReader *reader, HttpRequestClientReaderBuffer *buffer, const char *at, const size_t length
) {

	const bool fits = (reader->field.used + reader->value.used + length) <= HTTP_HEADERS_LENGTH_DEFAULT;

	return (fits && http_request_client_reader_buffer_append (buffer, at, length)) ?
		0 : http_request_client_reader_stop (reader, HTTP_REQUEST_CLIENT_READER_ERROR_MEMORY);

}

static int http_request_client_reader_on_field (llhttp_t *parser, const char *at, size_t length) {

	HttpRequestClientReader *reader = (HttpRequestClientReader *) parser->data;

	return http_request_client_reader_header (reader, &reader->field, at, length);

}

static int http_request_client_reader_on_value (llhttp_t *parser, const char *at, size_t length) {

	HttpRequestClientReader *reader = (HttpRequestClientReader *) parser->data;

	return http_request_client_reader_header (reader, &reader->value, at, length);

}

// a header is complete: it goes to the list of the response, and its buffers start again
static int http_request_client_reader_on_value_complete (llhttp_t *parser) {

	HttpRequestClientReader *reader = (HttpRequestClientReader *) parser->data;

	const u8 failed = http_headers_add_with_name (
		&reader->headers, reader->field.bytes, reader->field.used,
		reader->value.bytes ? reader->value.bytes : http_request_client_reader_empty, reader->value.used
	);

	reader->field.used = 0;
	reader->value.used = 0;

	return failed ? http_request_client_reader_stop (reader, HTTP_REQUEST_CLIENT_READER_ERROR_MEMORY) : 0;

}

// a status below the first one is not interim: its body would come without a head (RFC 9110 section 15), and the
// client never asks for a protocol switch
static bool http_request_client_reader_status_is_valid (const unsigned int status) {

	return (status >= HTTP_REQUEST_CLIENT_READER_STATUS_FIRST)
		&& (status != HTTP_REQUEST_CLIENT_READER_STATUS_SWITCHING);

}

// the head of a response: an interim one is followed by another
static int http_request_client_reader_on_headers_complete (llhttp_t *parser) {

	HttpRequestClientReader *reader = (HttpRequestClientReader *) parser->data;

	reader->status = (unsigned int) llhttp_get_status_code (parser);

	if (!http_request_client_reader_status_is_valid (reader->status)) {
		return http_request_client_reader_stop (reader, HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE);
	}

	const bool interim = (reader->status < HTTP_REQUEST_CLIENT_READER_STATUS_FINAL);

	const int stopped = reader->sink.on_head ?
		reader->sink.on_head (reader->sink.data, reader->status, &reader->headers, interim) : 0;

	http_headers_reset (&reader->headers);

	if (stopped) return http_request_client_reader_stop (reader, HTTP_REQUEST_CLIENT_READER_ERROR_SINK);

	if (!interim) reader->has_head = true;

	// an interim response ends with its head, also with a length or chunks (RFC 9110 section 15.2)
	return (reader->head_request || interim) ? HTTP_REQUEST_CLIENT_READER_PARSER_SKIP_BODY : 0;

}

static int http_request_client_reader_on_body (llhttp_t *parser, const char *at, size_t length) {

	HttpRequestClientReader *reader = (HttpRequestClientReader *) parser->data;

	const int stopped = reader->sink.on_data ?
		reader->sink.on_data (reader->sink.data, (const u8 *) at, length) : 0;

	return stopped ? http_request_client_reader_stop (reader, HTTP_REQUEST_CLIENT_READER_ERROR_SINK) : 0;

}

// the end of a message: the one of the final response is the end of the reader, and the parser pauses there
static int http_request_client_reader_on_message_complete (llhttp_t *parser) {

	HttpRequestClientReader *reader = (HttpRequestClientReader *) parser->data;

	if (reader->status < HTTP_REQUEST_CLIENT_READER_STATUS_FINAL) return 0;

	// the headers that came after the body of a response in chunks are its trailers
	const bool trailers = (http_headers_get (&reader->headers, 0) != NULL);

	const int stopped = (trailers && reader->sink.on_trailers) ?
		reader->sink.on_trailers (reader->sink.data, &reader->headers) : 0;

	http_headers_reset (&reader->headers);

	if (stopped) return http_request_client_reader_stop (reader, HTTP_REQUEST_CLIENT_READER_ERROR_SINK);

	reader->complete = true;

	if (reader->sink.on_end && reader->sink.on_end (reader->sink.data)) {
		return http_request_client_reader_stop (reader, HTTP_REQUEST_CLIENT_READER_ERROR_SINK);
	}

	return HPE_PAUSED;

}

HttpRequestClientReader *http_request_client_reader_create (
	const HttpRequestClientSink *sink, const bool head
) {

	HttpRequestClientReader *reader = sink ?
		(HttpRequestClientReader *) calloc (1, sizeof (HttpRequestClientReader)) : NULL;
	if (reader) {
		reader->sink = *sink;
		reader->head_request = head;
		reader->error = HTTP_REQUEST_CLIENT_READER_ERROR_NONE;

		http_headers_init (&reader->headers);

		llhttp_settings_init (&reader->settings);
		reader->settings.on_header_field = http_request_client_reader_on_field;
		reader->settings.on_header_value = http_request_client_reader_on_value;
		reader->settings.on_header_value_complete = http_request_client_reader_on_value_complete;
		reader->settings.on_headers_complete = http_request_client_reader_on_headers_complete;
		reader->settings.on_body = http_request_client_reader_on_body;
		reader->settings.on_message_complete = http_request_client_reader_on_message_complete;

		llhttp_init (&reader->parser, HTTP_RESPONSE, &reader->settings);
		reader->parser.data = reader;
	}

	return reader;

}

void http_request_client_reader_delete (HttpRequestClientReader *reader) {

	if (reader) {
		http_request_client_reader_buffer_end (&reader->field);
		http_request_client_reader_buffer_end (&reader->value);
		http_headers_reset (&reader->headers);

		free (reader);
	}

}

// what the parser left: an error of the reader, or bytes that are not a response
static HttpRequestClientReaderError http_request_client_reader_failed (const HttpRequestClientReader *reader) {

	return (reader->error != HTTP_REQUEST_CLIENT_READER_ERROR_NONE) ?
		reader->error : HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE;

}

// a response that is complete has no more bytes: the ones after its end are not of a response
static HttpRequestClientReaderError http_request_client_reader_paused (
	HttpRequestClientReader *reader, const char *bytes, const size_t length
) {

	const char *position = llhttp_get_error_pos (&reader->parser);

	const bool rest = position && (position < (bytes + length));

	return (reader->complete && !rest) ?
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE : http_request_client_reader_failed (reader);

}

HttpRequestClientReaderError http_request_client_reader_feed (
	HttpRequestClientReader *reader, const char *bytes, const size_t length
) {

	if (!reader) return HTTP_REQUEST_CLIENT_READER_ERROR_STATE;

	if (reader->error != HTTP_REQUEST_CLIENT_READER_ERROR_NONE) return reader->error;

	if (!bytes || !length) return HTTP_REQUEST_CLIENT_READER_ERROR_NONE;

	// a response that is complete has no more bytes
	HttpRequestClientReaderError error = reader->complete ?
		HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE : HTTP_REQUEST_CLIENT_READER_ERROR_NONE;

	if (error != HTTP_REQUEST_CLIENT_READER_ERROR_NONE) {
		reader->error = error;

		return error;
	}

	switch (llhttp_execute (&reader->parser, bytes, length)) {
		case HPE_OK: break;

		case HPE_PAUSED: error = http_request_client_reader_paused (reader, bytes, length); break;

		default: error = http_request_client_reader_failed (reader); break;
	}

	if (error != HTTP_REQUEST_CLIENT_READER_ERROR_NONE) reader->error = error;

	return error;

}

HttpRequestClientReaderError http_request_client_reader_finish (HttpRequestClientReader *reader) {

	if (!reader) return HTTP_REQUEST_CLIENT_READER_ERROR_STATE;

	if (reader->error != HTTP_REQUEST_CLIENT_READER_ERROR_NONE) return reader->error;

	// a body without a length ends with its connection
	if (!reader->complete) (void) llhttp_finish (&reader->parser);

	if (!reader->complete) reader->error = http_request_client_reader_failed (reader);

	return reader->error;

}

bool http_request_client_reader_is_complete (const HttpRequestClientReader *reader) {

	return reader && reader->complete;

}

bool http_request_client_reader_has_head (const HttpRequestClientReader *reader) {

	return reader && reader->has_head;

}

#pragma endregion
