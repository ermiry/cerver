#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <netinet/in.h>
#include <sys/socket.h>

#include <cerver/types/types.h>

#include "cerver/crypto/provider.h"

#include "cerver/events/internal.h"

#include "cerver/http/http2/internal.h"
#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

#include "cerver/tls/internal.h"

#include "../test.h"
#include "client.h"

#define H3_CLIENT_ID_LENGTH			8
#define H3_CLIENT_WINDOW			(1 << 18)
#define H3_CLIENT_STREAMS			8
#define H3_CLIENT_IDLE				30000
// the microseconds of a wait for something, and the milliseconds of a step
#define H3_CLIENT_TIME				((u64) 20 * 1000 * 1000)
#define H3_CLIENT_STEP				10
#define H3_CLIENT_BYTES				4096
#define H3_CLIENT_SECTION_MAX		(1 << 16)

static CryptoTlsContext *h3_client_context = NULL;

static u64 h3_client_time (void) { return event_clock_nanoseconds () / 1000; }

#pragma region connection

void h3_client_context_create (const TestCertificates *certificates, const bool certificate) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_alpn (settings, HTTP3_ALPN), 0, NULL);
	if (certificate) test_check_unsigned_eq (
		tls_settings_set_client_certificate (settings, certificates->client_chain, certificates->client_key), 0, NULL
	);

	char error[TLS_ERROR_SIZE] = { 0 };
	h3_client_context = cerver_crypto_provider_tls_context_create (settings, false, false, error, sizeof (error));
	test_check_ptr (h3_client_context);

	tls_settings_delete (settings);

}

void h3_client_context_delete (void) {

	cerver_crypto_provider_tls_context_release (h3_client_context);
	h3_client_context = NULL;

}

static u8 h3_client_id (void *owner, QuicConnectionId *id, u8 *token) {

	static u32 counter = 0;
	counter += 1;

	(void) owner;
	(void) memset (id, 0, sizeof (QuicConnectionId));
	id->length = H3_CLIENT_ID_LENGTH;
	id->bytes[0] = 6;
	(void) memcpy (id->bytes + 4, &counter, sizeof (counter));
	(void) memset (token, 0, QUIC_RESET_TOKEN_SIZE);
	(void) memcpy (token, &counter, sizeof (counter));

	return 0;

}

static void h3_client_parameters (QuicParameters *parameters, const u64 window) {

	quic_parameters_init (parameters);
	parameters->idle_timeout = H3_CLIENT_IDLE;
	parameters->data = H3_CLIENT_WINDOW * 4;
	parameters->stream_data_bidi_local = window;
	parameters->stream_data_uni = H3_CLIENT_WINDOW;
	parameters->streams_uni = H3_CLIENT_STREAMS;
	quic_parameters_mark (parameters, QUIC_PARAMETER_IDLE_TIMEOUT);
	quic_parameters_mark (parameters, QUIC_PARAMETER_DATA);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAM_DATA_UNI);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAMS_UNI);

}

static void h3_client_send (H3Client *client) {

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = bytes;

	while (quic_connection_send (client->connection, &datagram, sizeof (bytes), h3_client_time ())) {
		(void) sendto (
			client->fd, bytes, datagram.length, 0, (const struct sockaddr *) &datagram.peer, sizeof (struct sockaddr_in)
		);
	}

}

static H3Client *h3_client_begin_window (const u16 port, const u64 window) {

	static u32 counter = 0;
	counter += 1;

	H3Client *client = (H3Client *) calloc (1, sizeof (H3Client));
	test_check_ptr (client);

	struct sockaddr_storage server;
	(void) memset (&server, 0, sizeof (struct sockaddr_storage));
	struct sockaddr_in *four = (struct sockaddr_in *) &server;
	four->sin_family = AF_INET;
	four->sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	client->address = server;
	four->sin_port = htons (port);

	client->fd = socket (AF_INET, SOCK_DGRAM, 0);
	test_check_true (client->fd >= 0);
	test_check_int_eq (fcntl (client->fd, F_SETFL, O_NONBLOCK), 0, NULL);
	test_check_int_eq (bind (client->fd, (const struct sockaddr *) &client->address, sizeof (struct sockaddr_in)), 0, NULL);
	socklen_t size = sizeof (struct sockaddr_storage);
	test_check_int_eq (getsockname (client->fd, (struct sockaddr *) &client->address, &size), 0, NULL);

	QuicParameters parameters;
	h3_client_parameters (&parameters, window);

	u8 own[H3_CLIENT_ID_LENGTH] = { 5 };
	(void) memcpy (own + 4, &counter, sizeof (counter));
	u8 original[H3_CLIENT_ID_LENGTH];
	for (size_t i = 0; i < sizeof (original); i++) original[i] = (u8) (counter * (37 + i));

	const QuicIdsOwner ids = { NULL, h3_client_id, NULL };
	QuicConnectionOptions options;
	(void) memset (&options, 0, sizeof (QuicConnectionOptions));
	options.context = h3_client_context;
	options.parameters = &parameters;
	options.server_name = "localhost";
	options.peer = server;
	options.local = client->address;
	options.ids = &ids;
	test_check_unsigned_eq (quic_connection_id_set (&options.own_id, own, sizeof (own)), 0, NULL);
	test_check_unsigned_eq (quic_connection_id_set (&options.original_id, original, sizeof (original)), 0, NULL);

	client->connection = quic_connection_create (&options);
	test_check_ptr (client->connection);

	return client;

}

// what its server sent waits for a round trip before it is taken
void h3_client_far_step (H3Client *client, const unsigned int round_trip) {

	h3_client_send (client);
	(void) usleep (round_trip);
	h3_client_step (client);

}

H3Client *h3_client_begin (const u16 port) { return h3_client_begin_window (port, H3_CLIENT_WINDOW); }

H3Client *h3_client_create (const u16 port) { return h3_client_create_window (port, H3_CLIENT_WINDOW); }

H3Client *h3_client_create_window (const u16 port, const u64 window) { return h3_client_create_far (port, window, 0); }

H3Client *h3_client_create_far (const u16 port, const u64 window, const unsigned int round_trip) {

	H3Client *client = h3_client_begin_window (port, window);

	const u64 end = h3_client_time () + (H3_CLIENT_TIME * test_time_scale ());
	while (client->connection->state < QUIC_CONNECTION_STATE_CONFIRMED) {
		if (round_trip) h3_client_far_step (client, round_trip);
		else h3_client_step (client);
		test_check (h3_client_time () < end, "the handshake did not end");
	}

	// its control stream, with empty settings
	const u8 start[] = { HTTP3_STREAM_TYPE_CONTROL, HTTP3_FRAME_TYPE_SETTINGS, 0 };
	client->control = quic_streams_open (&client->connection->streams, false);
	if (!client->control) (void) fprintf (
		stderr, "the connection ended when it started: state %d, error %llu\n",
		(int) client->connection->state, (unsigned long long) client->connection->error
	);
	test_check_ptr (client->control);
	test_check_true (quic_stream_write (client->control, start, sizeof (start), false) == sizeof (start));

	return client;

}

void h3_client_delete (H3Client *client) {

	if (quic_connection_is_open (client->connection)) {
		quic_connection_close (client->connection, HTTP3_ERROR_NO_ERROR);
		h3_client_send (client);
	}

	quic_connection_delete (client->connection);
	(void) close (client->fd);

	for (size_t i = 0; i < client->count; i++) {
		free (client->exchanges[i].received);
		free (client->exchanges[i].section);
	}

	free (client);

}

#pragma endregion

#pragma region request

static void h3_client_field (QuicWriter *writer, const char *name, const char *value) {

	const Http2HpackField field = { name, strlen (name), value, strlen (value), false };
	test_check_unsigned_eq (http3_qpack_field_write (writer, &field), 0, NULL);

}

H3Exchange *h3_client_ask (
	H3Client *client, const char *method, const char *path, const void *body, const size_t length, const long said
) {

	test_check_true (client->count < H3_CLIENT_EXCHANGES);
	H3Exchange *exchange = &client->exchanges[client->count];
	client->count += 1;

	exchange->stream = quic_streams_open (&client->connection->streams, true);
	test_check_ptr (exchange->stream);

	u8 section[H3_CLIENT_BYTES];
	QuicWriter writer;
	quic_writer_init (&writer, section, sizeof (section));
	test_check_unsigned_eq (http3_qpack_prefix_write (&writer), 0, NULL);
	h3_client_field (&writer, ":method", method);
	h3_client_field (&writer, ":scheme", "https");
	h3_client_field (&writer, ":authority", "localhost");
	h3_client_field (&writer, ":path", path);
	if (said >= 0) {
		char value[H3_CLIENT_FIELD_SIZE];
		(void) snprintf (value, sizeof (value), "%ld", said);
		h3_client_field (&writer, "content-length", value);
	}
	for (size_t i = 0; i < client->extra; i++) {
		char name[H3_CLIENT_FIELD_SIZE];
		char value[H3_CLIENT_FIELD_SIZE * 8];
		(void) snprintf (name, sizeof (name), "x-extra-%lu", (unsigned long) i);
		test_check_true (client->extra_size < sizeof (value));
		(void) memset (value, 'v', client->extra_size);
		value[client->extra_size] = '\0';
		h3_client_field (&writer, name, value);
	}

	u8 bytes[H3_CLIENT_BYTES * 2];
	QuicWriter frames;
	quic_writer_init (&frames, bytes, sizeof (bytes));
	test_check_unsigned_eq (http3_frame_header_write (&frames, HTTP3_FRAME_TYPE_HEADERS, writer.length), 0, NULL);
	(void) memcpy (bytes + frames.length, section, writer.length);
	frames.length += writer.length;
	if (length) test_check_unsigned_eq (http3_frame_header_write (&frames, HTTP3_FRAME_TYPE_DATA, length), 0, NULL);

	exchange->body = (const u8 *) body;
	exchange->body_left = length;
	test_check_true (quic_stream_write (exchange->stream, bytes, frames.length, !length && (said >= -1)) == frames.length);

	return exchange;

}

H3Exchange *h3_client_tunnel (H3Client *client, const char *path) {

	test_check_true (client->count < H3_CLIENT_EXCHANGES);
	H3Exchange *exchange = &client->exchanges[client->count];
	client->count += 1;

	exchange->keeps = true;
	exchange->stream = quic_streams_open (&client->connection->streams, true);
	test_check_ptr (exchange->stream);

	u8 section[H3_CLIENT_BYTES];
	QuicWriter writer;
	quic_writer_init (&writer, section, sizeof (section));
	test_check_unsigned_eq (http3_qpack_prefix_write (&writer), 0, NULL);
	h3_client_field (&writer, ":method", "CONNECT");
	h3_client_field (&writer, ":protocol", "websocket");
	h3_client_field (&writer, ":scheme", "https");
	h3_client_field (&writer, ":authority", "localhost");
	h3_client_field (&writer, ":path", path);
	h3_client_field (&writer, "sec-websocket-version", "13");

	u8 bytes[H3_CLIENT_BYTES * 2];
	QuicWriter frame;
	quic_writer_init (&frame, bytes, sizeof (bytes));
	test_check_unsigned_eq (http3_frame_header_write (&frame, HTTP3_FRAME_TYPE_HEADERS, writer.length), 0, NULL);
	(void) memcpy (bytes + frame.length, section, writer.length);
	frame.length += writer.length;
	test_check_true (quic_stream_write (exchange->stream, bytes, frame.length, false) == frame.length);

	return exchange;

}

void h3_client_say (H3Client *client, H3Exchange *exchange, const void *bytes, const size_t length) {

	u8 header[QUIC_DATAGRAM_SIZE_MIN];
	QuicWriter frame;
	quic_writer_init (&frame, header, sizeof (header));
	test_check_unsigned_eq (http3_frame_header_write (&frame, HTTP3_FRAME_TYPE_DATA, length), 0, NULL);

	exchange->body = header;
	exchange->body_left = frame.length;
	while (exchange->body_left && !exchange->ended) h3_client_step (client);

	exchange->body = (const u8 *) bytes;
	exchange->body_left = exchange->ended ? 0 : length;
	while (exchange->body_left && !exchange->ended) h3_client_step (client);

	exchange->body_left = 0;

}

void h3_client_leave (H3Exchange *exchange) {

	if (exchange->stream && !exchange->ended) {
		quic_stream_reset (exchange->stream, HTTP3_ERROR_REQUEST_CANCELLED);
		quic_stream_stop (exchange->stream, HTTP3_ERROR_REQUEST_CANCELLED);
		quic_stream_release (exchange->stream);
		exchange->stream = NULL;
		exchange->ended = true;
		exchange->cancelled = true;
	}

}

#pragma endregion

#pragma region response

static int h3_client_response_field (void *data, const Http2HpackField *field) {

	H3Exchange *exchange = (H3Exchange *) data;

	if ((field->name_length == 7) && !memcmp (field->name, ":status", 7)) {
		exchange->status = 0;
		for (size_t i = 0; i < field->value_length; i++) exchange->status = (exchange->status * 10) + (unsigned int) (field->value[i] - '0');
	}

	else if ((field->name_length == 7) && !memcmp (field->name, "alt-svc", 7)) {
		(void) snprintf (exchange->alt_svc, sizeof (exchange->alt_svc), "%.*s", (int) field->value_length, field->value);
	}

	return 0;

}

static void h3_client_frame_bytes (H3Exchange *exchange, const u8 *bytes, const size_t length) {

	if (exchange->frame_type == HTTP3_FRAME_TYPE_HEADERS) {
		(void) memcpy (exchange->section + exchange->section_length, bytes, length);
		exchange->section_length += length;
	}

	else if (exchange->frame_type == HTTP3_FRAME_TYPE_DATA) {
		test_check_true (exchange->n_heads > 0);
		exchange->received = (char *) realloc (exchange->received, exchange->length + length + 1);
		test_check_ptr (exchange->received);
		(void) memcpy (exchange->received + exchange->length, bytes, length);
		exchange->length += length;
		exchange->received[exchange->length] = '\0';
	}

}

static void h3_client_frame_end (H3Exchange *exchange) {

	if (exchange->frame_type == HTTP3_FRAME_TYPE_HEADERS) {
		Http3Qpack qpack;
		(void) memset (&qpack, 0, sizeof (Http3Qpack));
		test_check_int_eq (http3_qpack_decode (
			&qpack, exchange->section, exchange->section_length, H3_CLIENT_SECTION_MAX, h3_client_response_field, exchange
		), HTTP3_QPACK_RESULT_NONE, NULL);
		http3_qpack_end (&qpack);
		exchange->n_heads += 1;
		free (exchange->section);
		exchange->section = NULL;
		exchange->section_length = 0;
	}

	exchange->in_frame = false;

}

static size_t h3_client_frames (H3Exchange *exchange, const u8 *bytes, const size_t length) {

	size_t taken = 0;

	if (!exchange->in_frame) {
		u64 values[2] = { 0, 0 };
		if (http3_header_read (&exchange->header, bytes, length, 2, values, &taken)) {
			exchange->in_frame = true;
			exchange->frame_type = values[0];
			exchange->frame_left = values[1];
			if (exchange->frame_type == HTTP3_FRAME_TYPE_HEADERS) {
				test_check_true (exchange->frame_left < H3_CLIENT_SECTION_MAX);
				exchange->section = (u8 *) malloc ((size_t) exchange->frame_left + 1);
				test_check_ptr (exchange->section);
			}
		}
	}

	else {
		taken = (exchange->frame_left < length) ? (size_t) exchange->frame_left : length;
		h3_client_frame_bytes (exchange, bytes, taken);
		exchange->frame_left -= taken;
	}

	if (exchange->in_frame && !exchange->frame_left) h3_client_frame_end (exchange);

	return taken;

}

static void h3_client_exchange_step (H3Client *client, H3Exchange *exchange) {

	const u8 *data = NULL;
	size_t ready = 0;
	while ((!client->paced || client->budget) && ((ready = quic_stream_peek (exchange->stream, &data)) > 0)) {
		if (client->paced && (ready > client->budget)) ready = client->budget;

		const size_t taken = h3_client_frames (exchange, data, ready);
		if (client->paced) client->budget -= taken;

		quic_stream_read (exchange->stream, taken);
	}

	size_t sent = 1;
	while (exchange->body_left && sent) {
		sent = quic_stream_write (exchange->stream, exchange->body, exchange->body_left, !exchange->keeps);
		exchange->body += sent;
		exchange->body_left -= sent;
	}

	const QuicStreamState state = quic_stream_state (exchange->stream, &exchange->error);
	if (state != QUIC_STREAM_STATE_OPEN) {
		exchange->ended = true;
		exchange->cancelled = (state != QUIC_STREAM_STATE_ENDED);
		if (!exchange->cancelled) test_check_true (!exchange->in_frame);
		quic_stream_release (exchange->stream);
		exchange->stream = NULL;
	}

}

#pragma endregion

#pragma region run

// the frames of the control stream of its server, that is the only one that it opens: whether it has a GOAWAY
static void h3_client_control (H3Client *client) {

	if (!client->server_control) client->server_control = quic_streams_accept (&client->connection->streams);

	const u8 *data = NULL;
	size_t ready = 0;
	while (client->server_control && ((ready = quic_stream_peek (client->server_control, &data)) > 0)) {
		size_t taken = 0;
		u64 values[2] = { 0, 0 };

		if (!client->typed) client->typed = http3_header_read (&client->header, data, ready, 1, values, &taken);

		else if (client->skip) {
			taken = (client->skip < ready) ? (size_t) client->skip : ready;
			client->skip -= taken;

			if (client->in_settings) {
				test_check_true ((client->settings_length + taken) <= sizeof (client->settings));
				(void) memcpy (client->settings + client->settings_length, data, taken);
				client->settings_length += taken;
			}
		}

		else if (http3_header_read (&client->header, data, ready, 2, values, &taken)) {
			client->goaway = client->goaway || (values[0] == HTTP3_FRAME_TYPE_GOAWAY);
			client->skip = values[1];
			client->in_settings = (values[0] == HTTP3_FRAME_TYPE_SETTINGS);
		}

		quic_stream_read (client->server_control, taken);
	}

}

void h3_client_send_only (H3Client *client) { h3_client_send (client); }

void h3_client_step (H3Client *client) {

	struct pollfd descriptor = { client->fd, POLLIN, 0 };

	h3_client_send (client);

	const u64 now = h3_client_time ();
	const u64 deadline = quic_connection_deadline (client->connection);
	u64 wait = (deadline > now) ? ((deadline - now + 999) / 1000) : 0;
	client->n_steps += 1;
	client->n_expired += !wait;
	if (wait > H3_CLIENT_STEP) wait = H3_CLIENT_STEP;
	(void) poll (&descriptor, 1, (int) wait);

	u8 bytes[H3_CLIENT_BYTES];
	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = bytes;
	datagram.local = client->address;

	ssize_t length = 1;
	while (length > 0) {
		socklen_t size = sizeof (struct sockaddr_storage);
		length = recvfrom (client->fd, bytes, sizeof (bytes), 0, (struct sockaddr *) &datagram.peer, &size);
		if (length > 0) {
			datagram.length = (size_t) length;
			client->n_datagrams += 1;
			quic_connection_receive (client->connection, &datagram, h3_client_time ());
		}
	}

	quic_connection_expire (client->connection, h3_client_time ());

	if (quic_connection_is_open (client->connection)) {
		h3_client_control (client);
		for (size_t i = 0; !client->stopped && (i < client->count); i++) {
			if (!client->exchanges[i].ended) h3_client_exchange_step (client, &client->exchanges[i]);
		}
	}

	// nothing else comes for the requests that it had
	else for (size_t i = 0; i < client->count; i++) {
		client->exchanges[i].cancelled = client->exchanges[i].cancelled || !client->exchanges[i].ended;
		client->exchanges[i].ended = true;
	}

	h3_client_send (client);

}

static bool h3_client_is_done (const H3Client *client) {

	bool done = true;
	for (size_t i = 0; done && (i < client->count); i++) done = client->exchanges[i].ended;

	return done;

}

void h3_client_wait (H3Client *client) {

	const u64 end = h3_client_time () + (H3_CLIENT_TIME * test_time_scale ());
	while (!h3_client_is_done (client)) {
		h3_client_step (client);

		if (!quic_connection_is_open (client->connection)) (void) fprintf (
			stderr, "the connection ended with %llu\n", (unsigned long long) client->connection->error
		);
		test_check (quic_connection_is_open (client->connection), "the connection ended before its requests");
		test_check (h3_client_time () < end, "the requests did not end");
	}

}

void h3_client_wait_end (H3Client *client) {

	const u64 end = h3_client_time () + (H3_CLIENT_TIME * test_time_scale ());
	while (quic_connection_is_open (client->connection)) {
		h3_client_step (client);
		test_check (h3_client_time () < end, "the connection did not end");
	}

}

#pragma endregion
