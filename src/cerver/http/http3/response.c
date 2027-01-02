#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

// the digits of a status
#define HTTP3_RESPONSE_STATUS_SIZE			3
#define HTTP3_RESPONSE_DECIMAL_BASE			10

#define HTTP3_RESPONSE_STATUS_MIN			100
#define HTTP3_RESPONSE_STATUS_FINAL_MIN		200
#define HTTP3_RESPONSE_STATUS_SUCCESS_END	300
#define HTTP3_RESPONSE_STATUS_FORBIDDEN		403
#define HTTP3_RESPONSE_STATUS_MAX			999

// the bit between an upper case letter and its lower case one
#define HTTP3_RESPONSE_CASE_BIT				0x20

// the fields of a head, over a copy of it with the names in lower case
typedef struct Http3ResponseHead {

	char *bytes;
	Http2HpackField *fields;
	size_t count;
	size_t capacity;
	char status[HTTP3_RESPONSE_STATUS_SIZE];
	Http2ResponseFields checked;

} Http3ResponseHead;

#pragma region head

static u32 http3_response_word (const char *bytes) {

	u32 value = 0;
	(void) memcpy (&value, bytes, sizeof (u32));

	return value;

}

// reads the next field of a head. Returns 1 when its lengths are not of it
static u8 http3_response_field_read (char *head, const size_t size, size_t *offset, Http2HpackField *field) {

	u8 retval = 1;

	if ((size - *offset) >= HTTP_CONNECTION_HEAD_FIELD_SIZE) {
		u16 name_length = 0;
		(void) memcpy (&name_length, head + *offset, sizeof (u16));
		const size_t value_length = http3_response_word (head + *offset + sizeof (u16));

		const size_t start = *offset + HTTP_CONNECTION_HEAD_FIELD_SIZE;
		if ((size - start) >= (name_length + value_length)) {
			field->name = head + start;
			field->name_length = name_length;
			field->value = field->name + name_length;
			field->value_length = value_length;
			field->sensitive = false;

			for (size_t i = 0; i < name_length; i++) {
				char *letter = head + start + i;
				if ((*letter >= 'A') && (*letter <= 'Z')) *letter = (char) (*letter | HTTP3_RESPONSE_CASE_BIT);
			}

			*offset = start + name_length + value_length;
			retval = 0;
		}
	}

	return retval;

}

static bool http3_response_is_space (const char character) {

	return (character == ' ') || (character == '\t');

}

// a value of HTTP/1.1 can have spaces around it, one of HTTP/3 can not
static void http3_response_value_trim (Http2HpackField *field) {

	while (field->value_length && http3_response_is_space (field->value[0])) {
		field->value += 1;
		field->value_length -= 1;
	}

	while (field->value_length && http3_response_is_space (field->value[field->value_length - 1])) field->value_length -= 1;

}

// keeps a field that a response of HTTP/3 can have. Returns 1 when it is not valid in any one
static u8 http3_response_field_add (Http3ResponseHead *head, const Http2HpackField *field) {

	u8 retval = 0;

	const Http2FieldsError error = http2_response_fields_check (&head->checked, field);
	if (error == HTTP2_FIELDS_ERROR_NONE) {
		head->fields[head->count] = *field;
		head->count += 1;
	}

	else if ((error != HTTP2_FIELDS_ERROR_CONNECTION) && (error != HTTP2_FIELDS_ERROR_TE)) retval = 1;

	return retval;

}

// the header of a response changes its priority
static void http3_response_head_priority (const Http3ResponseHead *head, Http3Stream *stream) {

	const size_t length = strlen (HTTP2_PRIORITY_HEADER);

	for (size_t i = 0; i < head->count; i++) {
		const Http2HpackField *field = &head->fields[i];
		if ((field->name_length == length) && !memcmp (field->name, HTTP2_PRIORITY_HEADER, length)) {
			http3_stream_priority_response (stream, field->value, field->value_length);
		}
	}

}

static void http3_response_head_end (Http3ResponseHead *head) {

	free (head->bytes);
	free (head->fields);

}

// returns 0 when all of its fields are ready to be sent
static u8 http3_response_head_read (Http3ResponseHead *head, const char *bytes, const size_t size, const unsigned int status) {

	(void) memset (head, 0, sizeof (Http3ResponseHead));
	http2_response_fields_init (&head->checked);

	// each field takes its lengths at least, and the status is one more
	head->capacity = ((size - HTTP_CONNECTION_HEAD_SIZE) / HTTP_CONNECTION_HEAD_FIELD_SIZE) + 1;
	head->bytes = (char *) malloc (size);
	head->fields = (Http2HpackField *) malloc (head->capacity * sizeof (Http2HpackField));

	u8 failed = !head->bytes || !head->fields;
	if (!failed) {
		(void) memcpy (head->bytes, bytes, size);

		unsigned int left = status;
		for (unsigned int i = HTTP3_RESPONSE_STATUS_SIZE; i > 0; i--) {
			head->status[i - 1] = (char) ('0' + (left % HTTP3_RESPONSE_DECIMAL_BASE));
			left /= HTTP3_RESPONSE_DECIMAL_BASE;
		}

		const Http2HpackField field = { ":status", sizeof (":status") - 1, head->status, HTTP3_RESPONSE_STATUS_SIZE, false };
		failed = http3_response_field_add (head, &field);
	}

	size_t offset = HTTP_CONNECTION_HEAD_SIZE;
	while (!failed && (offset < size)) {
		Http2HpackField field;
		failed = http3_response_field_read (head->bytes, size, &offset, &field);
		if (!failed) {
			http3_response_value_trim (&field);
			failed = http3_response_field_add (head, &field);
		}
	}

	return failed;

}

// the most that the frame of a head takes
static size_t http3_response_head_bound (const Http3ResponseHead *head) {

	size_t bound = HTTP3_FRAME_HEADER_MAX + HTTP3_QPACK_PREFIX_SIZE;
	for (size_t i = 0; i < head->count; i++) bound += http3_qpack_field_bound (&head->fields[i]);

	return bound;

}

Http3ResponseResult http3_response_head_send (
	Http3Response *response, Http3Stream *stream, const char *head, const size_t size
) {

	Http3ResponseResult result = HTTP3_RESPONSE_RESULT_FAILED;

	// a second head is not one of this response
	if ((size >= HTTP_CONNECTION_HEAD_SIZE) && !response->head_sent) {
		const u8 flags = (u8) head[sizeof (u32)];
		unsigned int status = http3_response_word (head);

		// any other success would tell the client that its tunnel is open
		if (
			stream->tunnel && !(flags & HTTP_CONNECTION_HEAD_FLAG_TUNNEL)
			&& (status >= HTTP3_RESPONSE_STATUS_FINAL_MIN) && (status < HTTP3_RESPONSE_STATUS_SUCCESS_END)
		) status = HTTP3_RESPONSE_STATUS_FORBIDDEN;

		const bool interim = (status < HTTP3_RESPONSE_STATUS_FINAL_MIN);
		const bool end = !interim && (flags & HTTP_CONNECTION_HEAD_FLAG_END);

		Http3ResponseHead own;
		if (
			(status >= HTTP3_RESPONSE_STATUS_MIN) && (status <= HTTP3_RESPONSE_STATUS_MAX)
		) {
			if (!http3_response_head_read (&own, head, size, status)) {
				const size_t bound = http3_response_head_bound (&own);

				if ((bound <= QUIC_STREAM_OUTPUT_MAX) && (http3_stream_room (stream->quic) < bound)) {
					result = HTTP3_RESPONSE_RESULT_WAITS;
				}

				else if (!http3_stream_fields_send (stream, own.fields, own.count, end)) {
					result = HTTP3_RESPONSE_RESULT_SENT;

					if (!interim) http3_response_head_priority (&own, stream);

					response->head_sent = !interim;
					response->end_sent = end;
					response->length.known = !interim && own.checked.has_content_length;
					response->length.left = response->length.known ? own.checked.content_length : 0;
				}
			}

			http3_response_head_end (&own);
		}
	}

	return result;

}

#pragma endregion

#pragma region body

Http3ResponseResult http3_response_body_send (
	Http3Response *response, Http3Stream *stream, const u8 *bytes, const size_t length, size_t *sent
) {

	Http3ResponseResult result = HTTP3_RESPONSE_RESULT_FAILED;
	*sent = 0;

	// what follows the end of a response, like the body of one that has none, is dropped
	if (response->end_sent) {
		*sent = length;
		result = HTTP3_RESPONSE_RESULT_SENT;
	}

	else if (response->head_sent && (!response->length.known || (length <= response->length.left))) {
		const bool last = response->length.known && (length == response->length.left);

		*sent = http3_stream_data_send (stream, bytes, length, last);
		if (response->length.known) response->length.left -= *sent;

		if (*sent == length) {
			result = HTTP3_RESPONSE_RESULT_SENT;
			response->end_sent = last;
		}

		// a stream that was reset takes nothing else
		else if (quic_stream_send_state (stream->quic, NULL) == QUIC_STREAM_STATE_OPEN) result = HTTP3_RESPONSE_RESULT_WAITS;
	}

	return result;

}

u8 http3_response_end (Http3Response *response, Http3Stream *stream) {

	u8 retval = 0;

	if (!response->end_sent) {
		if (response->head_sent && !response->length.left) {
			(void) http3_stream_data_send (stream, NULL, 0, true);
			response->end_sent = true;
		}

		else retval = 1;
	}

	return retval;

}

#pragma endregion
