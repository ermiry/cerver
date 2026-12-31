#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <poll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/http2/stream.h>

#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"

#define HTTP2_TEST_CLIENT_BUFFER_SIZE					(1 << 16)

// the bytes of a read
#define HTTP2_TEST_CLIENT_READ_SIZE					(1 << 14)

// a buffer that is full grows by this factor
#define HTTP2_TEST_CLIENT_GROWTH						2

#define HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND		1000.0

// the steps that a server of the thread of the test takes at most before the client looks at its time
#define HTTP2_TEST_CLIENT_STEPS						(1 << 5)

// the pseudo-headers that every request sends before its extra fields
#define HTTP2_TEST_CLIENT_PSEUDO_HEADERS				4

static const char *http2_client_scheme = { "http" };
static const char *http2_client_authority = { "localhost" };

static const char *http2_client_method_get = { "GET" };

static const char *http2_client_status_name = { ":status" };

#pragma region transport

void http2_client_send_raw (Http2TestClient *client, const void *data, const size_t size) {

	raw_send (client->fd, data, size);

}

static bool http2_client_readable (const Http2TestClient *client, const int timeout) {

	struct pollfd descriptor = { client->fd, POLLIN, 0 };

	return (poll (&descriptor, 1, timeout) == 1);

}

// returns the bytes that were read, 0 when the connection ended
static ssize_t http2_client_receive (const Http2TestClient *client, u8 *buffer, const size_t size) {

	ssize_t received = 0;

	do {
		received = recv (client->fd, buffer, size, 0);
	} while ((received < 0) && (errno == EINTR));

	return (received > 0) ? received : 0;

}

static bool http2_client_take (Http2TestClient *client, Http2TestFrame *frame);
static bool http2_client_handles (Http2TestClient *client, const Http2TestFrame *frame);

// true once the server of the thread of the test sent something
static bool http2_client_step (const Http2TestClient *client) {

	bool readable = http2_client_readable (client, 0);
	for (unsigned int steps = 0; !readable && (steps < HTTP2_TEST_CLIENT_STEPS); steps++) {
		client->step ();

		readable = http2_client_readable (client, 0);
	}

	return readable;

}

// reads once, waiting up to timeout milliseconds
static void http2_client_read_once (Http2TestClient *client, const int timeout) {

	if (client->step ? http2_client_step (client) : http2_client_readable (client, timeout)) {
		if ((client->size - client->used) < HTTP2_TEST_CLIENT_READ_SIZE) {
			client->size *= HTTP2_TEST_CLIENT_GROWTH;
			client->buffer = (u8 *) realloc (client->buffer, client->size);
			test_check_ptr (client->buffer);
		}

		const ssize_t received = http2_client_receive (client, client->buffer + client->used, client->size - client->used);

		if (received > 0) client->used += (size_t) received;
		else client->closed = true;
	}

}

static void http2_client_init (Http2TestClient *client) {

	client->size = HTTP2_TEST_CLIENT_BUFFER_SIZE;
	client->buffer = (u8 *) malloc (client->size);
	test_check_ptr (client->buffer);

	client->encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (client->encoder);

	client->decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (client->decoder);

	client->server_max_frame_size = HTTP2_FRAME_DEFAULT_MAX_SIZE;
	client->server_initial_window = HTTP2_WINDOW_DEFAULT_SIZE;
	client->send_window = HTTP2_WINDOW_DEFAULT_SIZE;

	for (unsigned int index = 0; index < HTTP2_TEST_CLIENT_STREAM_IDS; index++) {
		client->stream_windows[index] = HTTP2_WINDOW_DEFAULT_SIZE;
	}

}

void http2_client_open (Http2TestClient *client, const u16 port) {

	(void) memset (client, 0, sizeof (Http2TestClient));

	client->fd = raw_connect (port);

	// its small frames leave at once, like the ones of every client: none waits for the answer of the one before
	const int nodelay = 1;
	test_check_int_eq (setsockopt (client->fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof (nodelay)), 0, NULL);

	http2_client_init (client);

}

void http2_client_adopt (Http2TestClient *client, const int fd, void (*step) (void)) {

	(void) memset (client, 0, sizeof (Http2TestClient));

	client->fd = fd;
	client->step = step;

	http2_client_init (client);

}

void http2_client_close (Http2TestClient *client) {

	(void) close (client->fd);

	http2_hpack_encoder_delete (client->encoder);
	http2_hpack_decoder_delete (client->decoder);

	free (client->buffer);
	free (client->block);

	(void) memset (client, 0, sizeof (Http2TestClient));
	client->fd = -1;

}

#pragma endregion

#pragma region send

void http2_client_send_frame (
	Http2TestClient *client, const u8 type, const u8 flags, const u32 stream_id,
	const void *payload, const size_t length
) {

	u8 *bytes = (u8 *) malloc (HTTP2_FRAME_HEADER_SIZE + length);
	test_check_ptr (bytes);

	const Http2Frame frame = { (u32) length, type, flags, stream_id };
	http2_frame_header_write (bytes, &frame);

	if (length) (void) memcpy (bytes + HTTP2_FRAME_HEADER_SIZE, payload, length);

	http2_client_send_raw (client, bytes, HTTP2_FRAME_HEADER_SIZE + length);

	free (bytes);

}

void http2_client_send_settings (
	Http2TestClient *client, const u16 *ids, const u32 *values, const unsigned int count
) {

	u8 payload[HTTP2_TEST_CLIENT_MAX_SETTINGS * HTTP2_FRAME_SETTING_SIZE];
	test_check (count <= HTTP2_TEST_CLIENT_MAX_SETTINGS, "too many settings");

	for (unsigned int index = 0; index < count; index++) {
		http2_frame_setting_write (payload + (index * HTTP2_FRAME_SETTING_SIZE), ids[index], values[index]);
	}

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, payload, count * HTTP2_FRAME_SETTING_SIZE);

}

void http2_client_send_word (Http2TestClient *client, const u8 type, const u32 stream_id, const u32 value) {

	u8 payload[HTTP2_FRAME_WORD_SIZE];
	http2_frame_word_write (payload, value);

	http2_client_send_frame (client, type, 0, stream_id, payload, HTTP2_FRAME_WORD_SIZE);

}

const u8 *http2_client_block (
	Http2TestClient *client, const Http2TestField *fields, const unsigned int count, size_t *size
) {

	http2_hpack_encoder_begin (client->encoder);

	for (unsigned int index = 0; index < count; index++) {
		Http2HpackField field;
		(void) memset (&field, 0, sizeof (Http2HpackField));
		field.name = fields[index].name;
		field.name_length = strlen (fields[index].name);
		field.value = fields[index].value;
		field.value_length = strlen (fields[index].value);

		test_check_unsigned_eq (http2_hpack_encoder_add (client->encoder, &field), 0, NULL);
	}

	return http2_hpack_encoder_block (client->encoder, size);

}

void http2_client_send_headers (
	Http2TestClient *client, const u32 stream_id, const Http2TestField *fields, const unsigned int count, const bool end_stream
) {

	size_t size = 0;
	const u8 *block = http2_client_block (client, fields, count, &size);

	const size_t max_size = client->server_max_frame_size;

	size_t offset = 0;
	do {
		const size_t left = size - offset;
		const size_t length = (left < max_size) ? left : max_size;

		u8 type = HTTP2_FRAME_TYPE_HEADERS;
		u8 flags = end_stream ? HTTP2_FRAME_FLAG_END_STREAM : 0;
		if (offset) {
			type = HTTP2_FRAME_TYPE_CONTINUATION;
			flags = 0;
		}

		if ((offset + length) == size) flags |= HTTP2_FRAME_FLAG_END_HEADERS;

		http2_client_send_frame (client, type, flags, stream_id, block + offset, length);

		offset += length;
	} while (offset < size);

}

void http2_client_request (
	Http2TestClient *client, const u32 stream_id, const char *method, const char *path,
	const Http2TestField *extra, const unsigned int n_extra, const bool end_stream
) {

	const Http2TestField pseudo_headers[HTTP2_TEST_CLIENT_PSEUDO_HEADERS] = {
		{ ":method", method },
		{ ":scheme", http2_client_scheme },
		{ ":path", path },
		{ ":authority", http2_client_authority }
	};

	Http2TestField fields[HTTP2_TEST_CLIENT_MAX_FIELDS];
	test_check (n_extra <= (HTTP2_TEST_CLIENT_MAX_FIELDS - HTTP2_TEST_CLIENT_PSEUDO_HEADERS), "too many fields");

	(void) memcpy (fields, pseudo_headers, sizeof (pseudo_headers));

	for (unsigned int index = 0; index < n_extra; index++) fields[HTTP2_TEST_CLIENT_PSEUDO_HEADERS + index] = extra[index];

	http2_client_send_headers (client, stream_id, fields, HTTP2_TEST_CLIENT_PSEUDO_HEADERS + n_extra, end_stream);

}

static i64 *http2_client_stream_window (Http2TestClient *client, const u32 stream_id) {

	test_check (stream_id < HTTP2_TEST_CLIENT_STREAM_IDS, "the stream has no window in the client");

	return &client->stream_windows[stream_id];

}

// the bytes of the next DATA frame: what the windows and the max frame size of the server take
static size_t http2_client_data_fits (Http2TestClient *client, const u32 stream_id, const size_t left) {

	const i64 *stream_window = http2_client_stream_window (client, stream_id);
	const i64 window = (*stream_window < client->send_window) ? *stream_window : client->send_window;

	size_t fits = (window > 0) ? (size_t) window : 0;
	if (fits > left) fits = left;
	if (fits > client->server_max_frame_size) fits = client->server_max_frame_size;

	return fits;

}

// the windows are closed: only the updates of the server open them, nothing else arrives while the request is sent.
// It goes on as soon as they are open
static void http2_client_wait_window (Http2TestClient *client, const u32 stream_id) {

	const double deadline = test_wait_now () + ((double) HTTP2_TEST_CLIENT_TIMEOUT / HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND);

	while (!http2_client_data_fits (client, stream_id, 1) && (test_wait_now () < deadline)) {
		Http2TestFrame frame;
		(void) memset (&frame, 0, sizeof (Http2TestFrame));

		if (http2_client_take (client, &frame)) {
			if (!http2_client_handles (client, &frame)) {
				where;
				(void) fprintf (
					stderr, "frame %s of stream %u while the client sends\n",
					http2_frame_type_to_string (frame.header.type), frame.header.stream_id
				);
				exit (1);
			}

			http2_client_frame_delete (&frame);
		}

		else {
			test_check_false (client->closed);

			http2_client_read_once (client, HTTP2_TEST_CLIENT_QUIET);
		}
	}

	test_check (http2_client_data_fits (client, stream_id, 1) > 0, "the server never opened its windows");

}

void http2_client_send_data (
	Http2TestClient *client, const u32 stream_id, const void *data, const size_t length, const bool end_stream
) {

	const u8 *bytes = (const u8 *) data;

	size_t sent = 0;
	bool ended = false;
	while (!ended) {
		const size_t fits = http2_client_data_fits (client, stream_id, length - sent);

		// an empty frame needs no window, it only ends the stream
		if (fits || (sent == length)) {
			const bool last = ((sent + fits) == length);
			const u8 flags = (last && end_stream) ? HTTP2_FRAME_FLAG_END_STREAM : 0;

			http2_client_send_frame (client, HTTP2_FRAME_TYPE_DATA, flags, stream_id, bytes ? (bytes + sent) : NULL, fits);

			client->send_window -= (i64) fits;
			*http2_client_stream_window (client, stream_id) -= (i64) fits;

			sent += fits;
			ended = last;
		}

		// the windows are closed: only the updates of the server open them
		else http2_client_wait_window (client, stream_id);
	}

}

#pragma endregion

#pragma region receive

// takes a frame that is complete in the buffer
static bool http2_client_take (Http2TestClient *client, Http2TestFrame *frame) {

	bool taken = false;

	if (client->used >= HTTP2_FRAME_HEADER_SIZE) {
		http2_frame_header_read (client->buffer, &frame->header);

		const size_t total = HTTP2_FRAME_HEADER_SIZE + frame->header.length;
		if (client->used >= total) {
			frame->payload = (u8 *) malloc (frame->header.length ? frame->header.length : 1);
			test_check_ptr (frame->payload);
			(void) memcpy (frame->payload, client->buffer + HTTP2_FRAME_HEADER_SIZE, frame->header.length);

			client->used -= total;
			(void) memmove (client->buffer, client->buffer + total, client->used);

			taken = true;
		}
	}

	return taken;

}

static void http2_client_on_window_update (Http2TestClient *client, const Http2TestFrame *frame) {

	const u32 increment = http2_frame_word_read (frame->payload) & HTTP2_STREAM_ID_MAX;

	if (!frame->header.stream_id) {
		client->send_window += (i64) increment;
		client->n_connection_updates += 1;
	}

	else {
		if (frame->header.stream_id < HTTP2_TEST_CLIENT_STREAM_IDS) *http2_client_stream_window (client, frame->header.stream_id) += (i64) increment;
		client->n_stream_updates += 1;
	}

}

static void http2_client_on_settings (Http2TestClient *client, const Http2TestFrame *frame) {

	const unsigned int count = frame->header.length / HTTP2_FRAME_SETTING_SIZE;
	test_check (count <= HTTP2_TEST_CLIENT_MAX_SETTINGS, "the server sent too many settings");

	client->n_settings = count;
	for (unsigned int index = 0; index < count; index++) {
		http2_frame_setting_read (frame->payload, index, &client->setting_ids[index], &client->setting_values[index]);

		if (client->setting_ids[index] == HTTP2_SETTING_MAX_FRAME_SIZE) client->server_max_frame_size = client->setting_values[index];

		if (client->setting_ids[index] == HTTP2_SETTING_INITIAL_WINDOW_SIZE) {
			const i64 difference = (i64) client->setting_values[index] - (i64) client->server_initial_window;
			for (unsigned int id = 0; id < HTTP2_TEST_CLIENT_STREAM_IDS; id++) client->stream_windows[id] += difference;
			client->server_initial_window = client->setting_values[index];
		}
	}

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, NULL, 0);

}

// the frames that the client handles by itself
static bool http2_client_handles (Http2TestClient *client, const Http2TestFrame *frame) {

	bool handled = false;

	if (frame->header.type == HTTP2_FRAME_TYPE_WINDOW_UPDATE) {
		http2_client_on_window_update (client, frame);
		handled = true;
	}

	else if ((frame->header.type == HTTP2_FRAME_TYPE_SETTINGS) && client->started) {
		if (frame->header.flags & HTTP2_FRAME_FLAG_ACK) client->n_settings_acks += 1;
		else http2_client_on_settings (client, frame);

		handled = true;
	}

	return handled;

}

void http2_client_frame_delete (Http2TestFrame *frame) {

	free (frame->payload);
	frame->payload = NULL;

}

bool http2_client_next (Http2TestClient *client, Http2TestFrame *frame, const int timeout) {

	(void) memset (frame, 0, sizeof (Http2TestFrame));

	const double deadline = test_wait_now () + ((double) timeout / HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND);

	bool taken = false;
	bool waiting = true;
	while (waiting) {
		taken = http2_client_take (client, frame);

		if (taken && http2_client_handles (client, frame)) {
			http2_client_frame_delete (frame);
			taken = false;
		}

		else if (!taken) {
			const int remaining = (int) ((deadline - test_wait_now ()) * HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND);

			if (client->closed || (remaining <= 0)) waiting = false;
			else http2_client_read_once (client, remaining);
		}

		if (taken) waiting = false;
	}

	return taken;

}

void http2_client_expect (Http2TestClient *client, Http2TestFrame *frame) {

	test_check (http2_client_next (client, frame, HTTP2_TEST_CLIENT_TIMEOUT), "the frame did not arrive");

}

bool http2_client_quiet (Http2TestClient *client, const int timeout) {

	Http2TestFrame frame;
	const bool arrived = http2_client_next (client, &frame, timeout);

	if (arrived) {
		(void) fprintf (
			stderr, "unexpected frame %s flags 0x%x of stream %u, %u bytes\n",
			http2_frame_type_to_string (frame.header.type), frame.header.flags, frame.header.stream_id, frame.header.length
		);

		http2_client_frame_delete (&frame);
	}

	return !arrived;

}

void http2_client_expect_reset (Http2TestClient *client, const u32 stream_id, const u32 error) {

	Http2TestFrame frame;
	http2_client_expect (client, &frame);

	if ((frame.header.type != HTTP2_FRAME_TYPE_RST_STREAM) || (frame.header.stream_id != stream_id)) {
		(void) fprintf (
			stderr, "expected RST_STREAM of stream %u, got %s of stream %u\n",
			stream_id, http2_frame_type_to_string (frame.header.type), frame.header.stream_id
		);
	}

	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_RST_STREAM, NULL);
	test_check_unsigned_eq (frame.header.stream_id, stream_id, NULL);
	test_check_unsigned_eq (frame.header.length, HTTP2_FRAME_WORD_SIZE, NULL);
	test_check_unsigned_eq (frame.header.flags, 0, NULL);

	const u32 received = http2_frame_word_read (frame.payload);
	if (received != error) {
		(void) fprintf (stderr, "expected %s, got %s\n", http2_error_to_string (error), http2_error_to_string (received));
	}

	test_check_unsigned_eq (received, error, NULL);

	http2_client_frame_delete (&frame);

}

void http2_client_expect_goaway (Http2TestClient *client, const u32 error) {

	Http2TestFrame frame;
	http2_client_expect (client, &frame);

	if (frame.header.type != HTTP2_FRAME_TYPE_GOAWAY) {
		(void) fprintf (
			stderr, "expected GOAWAY, got %s of stream %u\n",
			http2_frame_type_to_string (frame.header.type), frame.header.stream_id
		);
	}

	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_GOAWAY, NULL);
	test_check_unsigned_eq (frame.header.stream_id, 0, NULL);
	test_check (frame.header.length >= HTTP2_FRAME_GOAWAY_MIN_SIZE, "the GOAWAY is too short");

	client->goaway = true;
	client->goaway_last_stream = http2_frame_word_read (frame.payload) & HTTP2_STREAM_ID_MAX;
	client->goaway_error = http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE);

	if (client->goaway_error != error) {
		(void) fprintf (
			stderr, "expected GOAWAY %s, got %s\n", http2_error_to_string (error), http2_error_to_string (client->goaway_error)
		);
	}

	test_check_unsigned_eq (client->goaway_error, error, NULL);

	http2_client_frame_delete (&frame);

	test_check (http2_client_wait_end (client, HTTP2_TEST_CLIENT_TIMEOUT), "the server did not end the connection after its GOAWAY");

}

bool http2_client_wait_end (Http2TestClient *client, const int timeout) {

	const double deadline = test_wait_now () + ((double) timeout / HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND);
	while (!client->closed && (test_wait_now () < deadline)) {
		const int remaining = (int) ((deadline - test_wait_now ()) * HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND);
		http2_client_read_once (client, (remaining > 0) ? remaining : 0);

		client->used = 0;
	}

	return client->closed;

}

#pragma endregion

#pragma region start

void http2_client_start (
	Http2TestClient *client, const u16 *ids, const u32 *values, const unsigned int count
) {

	http2_client_send_raw (client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (client, ids, values, count);

	// the settings of the server come first, before anything else that it sends
	Http2TestFrame frame;
	http2_client_expect (client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_SETTINGS, NULL);
	test_check_unsigned_eq (frame.header.flags, 0, NULL);
	test_check_unsigned_eq (frame.header.stream_id, 0, NULL);
	http2_client_on_settings (client, &frame);
	http2_client_frame_delete (&frame);

	http2_client_expect (client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_SETTINGS, NULL);
	test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
	test_check_unsigned_eq (frame.header.length, 0, NULL);
	http2_client_frame_delete (&frame);

	client->started = true;

}

void http2_client_skip_settings (Http2TestClient *client) {

	Http2TestFrame frame;
	http2_client_expect (client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_SETTINGS, NULL);
	test_check_unsigned_eq (frame.header.flags, 0, NULL);
	http2_client_frame_delete (&frame);

}

void http2_client_connect (Http2TestClient *client, const u16 port) {

	http2_client_open (client, port);
	http2_client_start (client, NULL, NULL, 0);

}

#pragma endregion

#pragma region responses

void http2_client_response_init (Http2TestResponse *response, const u32 stream_id) {

	(void) memset (response, 0, sizeof (Http2TestResponse));
	response->stream_id = stream_id;

}

void http2_client_response_end (Http2TestResponse *response) {

	free (response->body);
	response->body = NULL;

}

const char *http2_client_response_field (const Http2TestResponse *response, const char *name) {

	const char *value = NULL;

	for (unsigned int index = 0; !value && (index < response->n_fields); index++) {
		if (!strcmp (response->names[index], name)) value = response->values[index];
	}

	return value;

}

static Http2TestResponse *http2_client_response_find (Http2TestResponse *responses, const unsigned int count, const u32 stream_id) {

	Http2TestResponse *found = NULL;

	for (unsigned int index = 0; !found && (index < count); index++) {
		if (responses[index].stream_id == stream_id) found = &responses[index];
	}

	if (!found) {
		where;
		(void) fprintf (stderr, "a frame of stream %u, that the test does not wait for\n", stream_id);
		exit (1);
	}

	return found;

}

static void http2_client_copy (char *output, const size_t size, const char *bytes, const size_t length) {

	test_check (length < size, "a field of the response is too large for the client");

	(void) memcpy (output, bytes, length);
	output[length] = '\0';

}

static int http2_client_on_field (void *data, const Http2HpackField *field) {

	Http2TestResponse *response = (Http2TestResponse *) data;

	test_check (response->n_fields < HTTP2_TEST_CLIENT_MAX_FIELDS, "the response has too many fields");

	http2_client_copy (response->names[response->n_fields], HTTP2_TEST_CLIENT_NAME_SIZE, field->name, field->name_length);

	const bool fits = field->value_length < HTTP2_TEST_CLIENT_VALUE_SIZE;
	http2_client_copy (
		response->values[response->n_fields], HTTP2_TEST_CLIENT_VALUE_SIZE,
		field->value, fits ? field->value_length : (HTTP2_TEST_CLIENT_VALUE_SIZE - 1)
	);

	if (field->value_length > response->longest_value) response->longest_value = field->value_length;

	if (!strcmp (response->names[response->n_fields], http2_client_status_name)) response->status = (unsigned int) atoi (response->values[response->n_fields]);

	response->n_fields += 1;

	return 0;

}

static void http2_client_record (Http2TestResponse *response, const Http2TestFrame *frame) {

	if (response->n_recorded < HTTP2_TEST_CLIENT_MAX_RECORDED) {
		response->types[response->n_recorded] = frame->header.type;
		response->flags[response->n_recorded] = frame->header.flags;
		response->n_recorded += 1;
	}

}

static void http2_client_block_append (Http2TestClient *client, const u8 *fragment, const size_t length) {

	if ((client->block_used + length) > client->block_capacity) {
		client->block_capacity = client->block_used + length;
		client->block = (u8 *) realloc (client->block, client->block_capacity);
		test_check_ptr (client->block);
	}

	if (length) (void) memcpy (client->block + client->block_used, fragment, length);
	client->block_used += length;

}

// a header block of the server is complete: its fields are the ones of the response, the ones of an interim
// response are replaced by the ones of the final one
static void http2_client_block_decode (Http2TestClient *client, Http2TestResponse *response) {

	response->n_fields = 0;
	response->longest_value = 0;
	response->block_size = client->block_used;

	test_check_unsigned_eq (
		http2_hpack_decode (client->decoder, client->block, client->block_used, 0, http2_client_on_field, response),
		HTTP2_HPACK_ERROR_NONE, "the header block of the server can not be decoded"
	);

	client->block_used = 0;

	if (client->block_end_stream) response->ended = true;

}

static void http2_client_on_headers (Http2TestClient *client, Http2TestResponse *response, const Http2TestFrame *frame) {

	const u8 *fragment = NULL;
	size_t length = 0;
	test_check_true (http2_frame_data (&frame->header, frame->payload, &fragment, &length));

	test_check_false (response->ended);

	client->block_stream = frame->header.stream_id;
	client->block_end_stream = (frame->header.flags & HTTP2_FRAME_FLAG_END_STREAM);
	client->block_used = 0;

	http2_client_block_append (client, fragment, length);

	if (frame->header.flags & HTTP2_FRAME_FLAG_END_HEADERS) http2_client_block_decode (client, response);

}

static void http2_client_on_continuation (Http2TestClient *client, Http2TestResponse *response, const Http2TestFrame *frame) {

	test_check_unsigned_eq (frame->header.stream_id, client->block_stream, NULL);

	http2_client_block_append (client, frame->payload, frame->header.length);

	if (frame->header.flags & HTTP2_FRAME_FLAG_END_HEADERS) http2_client_block_decode (client, response);

}

// the data of a response is given back when the client does it, in parts that belong to one response at a time
static void http2_client_give_back (
	Http2TestClient *client, const u32 stream_id, const size_t received, const u32 length
) {

	const bool limited = client->window_limit && (received >= client->window_limit);

	if (client->auto_window) client->window_owed += length;

	if (client->auto_window && length && (limited || (client->window_owed >= client->window_part))) {
		const u32 given = limited ? client->window_crumb : client->window_owed;

		client->window_owed = 0;

		if (client->window_wait) (void) usleep ((useconds_t) client->window_wait * 1000);

		if (given) {
			http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, given);
			http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, stream_id, given);
		}
	}

}

static void http2_client_on_data (Http2TestClient *client, Http2TestResponse *response, const Http2TestFrame *frame) {

	const u8 *data = NULL;
	size_t length = 0;
	test_check_true (http2_frame_data (&frame->header, frame->payload, &data, &length));

	test_check_false (response->ended);
	test_check (response->n_fields > 0, "DATA before the HEADERS of the response");

	if ((response->body_size + length) > response->body_capacity) {
		response->body_capacity = (response->body_size + length) * HTTP2_TEST_CLIENT_GROWTH;
		response->body = (u8 *) realloc (response->body, response->body_capacity);
		test_check_ptr (response->body);
	}

	if (length) (void) memcpy (response->body + response->body_size, data, length);
	response->body_size += length;

	response->n_data_frames += 1;
	if (frame->header.length > response->max_data_frame) response->max_data_frame = frame->header.length;

	if (frame->header.flags & HTTP2_FRAME_FLAG_END_STREAM) response->ended = true;

	http2_client_give_back (client, frame->header.stream_id, response->body_size, frame->header.length);

}

static void http2_client_on_reset (Http2TestResponse *response, const Http2TestFrame *frame) {

	response->reset = true;
	response->reset_error = http2_frame_word_read (frame->payload);
	response->ended = true;

}

// a frame of a stream, or of the connection
// returns false when it is a GOAWAY
static bool http2_client_on_frame (Http2TestClient *client, Http2TestResponse *responses, const unsigned int count, const Http2TestFrame *frame) {

	bool goes_on = true;

	switch (frame->header.type) {
		case HTTP2_FRAME_TYPE_HEADERS: {
			Http2TestResponse *response = http2_client_response_find (responses, count, frame->header.stream_id);
			http2_client_record (response, frame);
			http2_client_on_headers (client, response, frame);
		} break;

		case HTTP2_FRAME_TYPE_CONTINUATION: {
			Http2TestResponse *response = http2_client_response_find (responses, count, frame->header.stream_id);
			http2_client_record (response, frame);
			http2_client_on_continuation (client, response, frame);
		} break;

		case HTTP2_FRAME_TYPE_DATA: {
			Http2TestResponse *response = http2_client_response_find (responses, count, frame->header.stream_id);
			http2_client_record (response, frame);
			http2_client_on_data (client, response, frame);
		} break;

		case HTTP2_FRAME_TYPE_RST_STREAM: {
			Http2TestResponse *response = http2_client_response_find (responses, count, frame->header.stream_id);
			http2_client_record (response, frame);
			http2_client_on_reset (response, frame);
		} break;

		case HTTP2_FRAME_TYPE_GOAWAY: {
			client->goaway = true;
			client->goaway_last_stream = http2_frame_word_read (frame->payload) & HTTP2_STREAM_ID_MAX;
			client->goaway_error = http2_frame_word_read (frame->payload + HTTP2_FRAME_WORD_SIZE);
			goes_on = false;
		} break;

		default: {
			where;
			(void) fprintf (
				stderr, "unexpected frame %s flags 0x%x of stream %u while the client waits for responses\n",
				http2_frame_type_to_string (frame->header.type), frame->header.flags, frame->header.stream_id
			);
			exit (1);
		}
	}

	return goes_on;

}

static bool http2_client_all_ended (const Http2TestResponse *responses, const unsigned int count) {

	bool ended = true;

	for (unsigned int index = 0; ended && (index < count); index++) ended = responses[index].ended;

	return ended;

}

void http2_client_response_frame (Http2TestClient *client, Http2TestResponse *response, const Http2TestFrame *frame) {

	test_check_true (http2_client_on_frame (client, response, 1, frame));

}

bool http2_client_collect (Http2TestClient *client, Http2TestResponse *responses, const unsigned int count, const int timeout) {

	const double deadline = test_wait_now () + ((double) timeout / HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND);

	bool goes_on = true;
	while (goes_on && !http2_client_all_ended (responses, count)) {
		const int remaining = (int) ((deadline - test_wait_now ()) * HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND);

		Http2TestFrame frame;
		if ((remaining > 0) && http2_client_next (client, &frame, remaining)) {
			goes_on = http2_client_on_frame (client, responses, count, &frame);
			http2_client_frame_delete (&frame);
		}

		else goes_on = false;
	}

	return http2_client_all_ended (responses, count);

}

void http2_client_get (Http2TestClient *client, const u32 stream_id, const char *path, Http2TestResponse *response) {

	http2_client_response_init (response, stream_id);

	http2_client_request (client, stream_id, http2_client_method_get, path, NULL, 0, true);

	test_check (http2_client_collect (client, response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

}

#pragma endregion
