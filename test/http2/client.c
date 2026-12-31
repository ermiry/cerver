#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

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

#define HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND		1000.0

// the milliseconds between two looks at the frames that the client keeps
#define HTTP2_TEST_CLIENT_POLL							(1 << 4)

static const char *http2_client_scheme = { "http" };
static const char *http2_client_authority = { "localhost" };

#pragma region transport

void http2_client_hold (Http2TestClient *client) {

	client->holds = true;

}

void http2_client_flush (Http2TestClient *client) {

	client->holds = false;
	http2_client_send_raw (client, client->held, client->held_size);

	free (client->held);
	client->held = NULL;
	client->held_size = 0;

}

static void http2_client_keep (Http2TestClient *client, const void *data, const size_t size) {

	u8 *held = (u8 *) realloc (client->held, client->held_size + size + 1);
	test_check_ptr (held);

	if (size) (void) memcpy (held + client->held_size, data, size);

	client->held = held;
	client->held_size += size;

}

void http2_client_send_raw (Http2TestClient *client, const void *data, const size_t size) {

	if (client->holds) http2_client_keep (client, data, size);

	else if (client->tls) {
		size_t written = 0;
		if (size) test_check_int_eq (SSL_write_ex (client->tls->ssl, data, size, &written), 1, NULL);
	}

	else raw_send (client->fd, data, size);

}

// the bytes that are already decrypted are read without waiting for the socket
static bool http2_client_readable (const Http2TestClient *client, const int timeout) {

	bool readable = client->tls && (SSL_pending (client->tls->ssl) > 0);

	if (!readable) {
		struct pollfd pfd = { client->fd, POLLIN, 0 };
		readable = (poll (&pfd, 1, timeout) == 1);
	}

	return readable;

}

// returns the bytes that were read, 0 when the connection ended
static ssize_t http2_client_receive (Http2TestClient *client, u8 *buffer, const size_t size) {

	ssize_t received = 0;

	if (client->tls) {
		size_t read = 0;
		received = (SSL_read_ex (client->tls->ssl, buffer, size, &read) == 1) ? (ssize_t) read : 0;
		ERR_clear_error ();
	}

	else {
		do {
			received = recv (client->fd, buffer, size, 0);
		} while ((received < 0) && (errno == EINTR));

		if (received < 0) received = 0;
	}

	return received;

}

// reads once, waiting up to timeout milliseconds
static void http2_client_read_once (Http2TestClient *client, const int timeout) {

	if (http2_client_readable (client, timeout)) {
		if ((client->size - client->used) < HTTP2_TEST_CLIENT_READ_SIZE) {
			client->size *= 2;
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

	http2_client_init (client);

}

void http2_client_open_fd (Http2TestClient *client, const int fd) {

	(void) memset (client, 0, sizeof (Http2TestClient));

	client->fd = fd;

	http2_client_init (client);

}

void http2_client_open_tls (Http2TestClient *client, RawTls *tls) {

	(void) memset (client, 0, sizeof (Http2TestClient));

	client->fd = tls->fd;
	client->tls = tls;

	http2_client_init (client);

}

void http2_client_close (Http2TestClient *client) {

	if (client->tls) raw_tls_close (client->tls);
	else (void) close (client->fd);

	http2_hpack_encoder_delete (client->encoder);
	http2_hpack_decoder_delete (client->decoder);

	free (client->buffer);
	free (client->block);
	free (client->held);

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

	Http2TestField fields[HTTP2_TEST_CLIENT_MAX_FIELDS];
	test_check (n_extra <= (HTTP2_TEST_CLIENT_MAX_FIELDS - 4), "too many fields");

	fields[0].name = ":method";
	fields[0].value = method;
	fields[1].name = ":scheme";
	fields[1].value = http2_client_scheme;
	fields[2].name = ":path";
	fields[2].value = path;
	fields[3].name = ":authority";
	fields[3].value = http2_client_authority;

	for (unsigned int index = 0; index < n_extra; index++) fields[4 + index] = extra[index];

	http2_client_send_headers (client, stream_id, fields, 4 + n_extra, end_stream);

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

// the windows are closed: only the updates of the server open them, nothing else arrives while the request is sent
static void http2_client_wait_window (Http2TestClient *client, const u32 stream_id) {

	const double deadline = test_wait_now () + ((double) HTTP2_TEST_CLIENT_TIMEOUT / HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND);

	while (!http2_client_data_fits (client, stream_id, 1) && (test_wait_now () < deadline)) {
		Http2TestFrame frame;
		// a short wait: an update of a window is handled inside, and the windows are looked at again after it
		if (http2_client_next (client, &frame, HTTP2_TEST_CLIENT_WINDOW_STEP)) {
			where;
			(void) fprintf (
				stderr, "frame %s of stream %u while the client sends\n",
				http2_frame_type_to_string (frame.header.type), frame.header.stream_id
			);
			exit (1);
		}

		test_check_false (client->closed);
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

static void http2_client_keep_goaway (Http2TestClient *client, const Http2TestFrame *frame) {

	test_check_unsigned_eq (frame->header.stream_id, 0, NULL);
	test_check (frame->header.length >= HTTP2_FRAME_GOAWAY_MIN_SIZE, "the GOAWAY is too short");
	test_check_unsigned_eq (
		http2_frame_word_read (frame->payload + HTTP2_FRAME_WORD_SIZE), HTTP2_ERROR_NO_ERROR, NULL
	);

	test_check (client->n_goaways < HTTP2_TEST_CLIENT_MAX_GOAWAYS, "the server sent too many GOAWAY frames");
	client->goaway_streams[client->n_goaways] = http2_frame_word_read (frame->payload) & HTTP2_STREAM_ID_MAX;
	client->n_goaways += 1;

}

void http2_client_answer_ping (Http2TestClient *client) {

	http2_client_send_frame (
		client, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0, client->ping, HTTP2_FRAME_PING_SIZE
	);

}

static void http2_client_keep_ping (Http2TestClient *client, const Http2TestFrame *frame) {

	test_check_unsigned_eq (frame->header.length, HTTP2_FRAME_PING_SIZE, NULL);
	(void) memcpy (client->ping, frame->payload, HTTP2_FRAME_PING_SIZE);
	client->n_pings += 1;

	if (client->answer_pings) http2_client_answer_ping (client);

}

// the frames of a server that stops, for a client that keeps them
static bool http2_client_keeps (Http2TestClient *client, const Http2TestFrame *frame) {

	bool kept = false;

	if (client->keep_goaways && (frame->header.type == HTTP2_FRAME_TYPE_GOAWAY)) {
		http2_client_keep_goaway (client, frame);
		kept = true;
	}

	else if (
		client->keep_goaways && (frame->header.type == HTTP2_FRAME_TYPE_PING)
		&& !(frame->header.flags & HTTP2_FRAME_FLAG_ACK)
	) {
		http2_client_keep_ping (client, frame);
		kept = true;
	}

	return kept;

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

	else handled = http2_client_keeps (client, frame);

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

void http2_client_wait_goaways (Http2TestClient *client, const unsigned int expected) {

	const double deadline = test_wait_now () + ((double) HTTP2_TEST_CLIENT_TIMEOUT / HTTP2_TEST_CLIENT_MILLISECONDS_PER_SECOND);

	while ((client->n_goaways < expected) && !client->closed && (test_wait_now () < deadline)) {
		Http2TestFrame frame;
		test_check (!http2_client_next (client, &frame, HTTP2_TEST_CLIENT_POLL), "a frame that is not a GOAWAY arrived");
	}

	test_check_unsigned_eq (client->n_goaways, expected, "the GOAWAY frames of the server");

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
	http2_client_copy (response->values[response->n_fields], HTTP2_TEST_CLIENT_VALUE_SIZE, field->value, field->value_length);

	if (!strcmp (response->names[response->n_fields], ":status")) response->status = (unsigned int) atoi (response->values[response->n_fields]);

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

// the data of a response is given back right away when the client does it
static void http2_client_give_back (Http2TestClient *client, const u32 stream_id, const u32 length) {

	if (client->auto_window && length) {
		http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, length);
		http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, stream_id, length);
	}

}

static void http2_client_on_data (Http2TestClient *client, Http2TestResponse *response, const Http2TestFrame *frame) {

	const u8 *data = NULL;
	size_t length = 0;
	test_check_true (http2_frame_data (&frame->header, frame->payload, &data, &length));

	test_check_false (response->ended);
	test_check (response->n_fields > 0, "DATA before the HEADERS of the response");

	if ((response->body_size + length) > response->body_capacity) {
		response->body_capacity = (response->body_size + length) * 2;
		response->body = (u8 *) realloc (response->body, response->body_capacity);
		test_check_ptr (response->body);
	}

	if (length) (void) memcpy (response->body + response->body_size, data, length);
	response->body_size += length;

	response->n_data_frames += 1;
	if (frame->header.length > response->max_data_frame) response->max_data_frame = frame->header.length;

	if (frame->header.flags & HTTP2_FRAME_FLAG_END_STREAM) response->ended = true;

	http2_client_give_back (client, frame->header.stream_id, frame->header.length);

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

bool http2_client_collect_arrived (Http2TestClient *client, Http2TestResponse *responses, const unsigned int count) {

	bool goes_on = true;
	while (goes_on && !http2_client_all_ended (responses, count)) {
		Http2TestFrame frame;
		(void) memset (&frame, 0, sizeof (Http2TestFrame));

		if (http2_client_take (client, &frame)) {
			if (!http2_client_handles (client, &frame)) goes_on = http2_client_on_frame (client, responses, count, &frame);

			http2_client_frame_delete (&frame);
		}

		else if (!client->closed && http2_client_readable (client, 0)) http2_client_read_once (client, 0);

		else goes_on = false;
	}

	return http2_client_all_ended (responses, count);

}

void http2_client_head (Http2TestClient *client, Http2TestResponse *response) {

	Http2TestFrame frame;
	test_check (http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT), "the head did not arrive");
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (frame.header.stream_id, response->stream_id, NULL);

	http2_client_on_headers (client, response, &frame);

	http2_client_frame_delete (&frame);

}

void http2_client_get (Http2TestClient *client, const u32 stream_id, const char *path, Http2TestResponse *response) {

	http2_client_response_init (response, stream_id);

	http2_client_request (client, stream_id, "GET", path, NULL, 0, true);

	test_check (http2_client_collect (client, response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

}

#pragma endregion
