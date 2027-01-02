#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/requests/method.h>

#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

#include "../test.h"
#include "http3.h"

#define CONNECTION_TEST_DATA			1048576
#define CONNECTION_TEST_WINDOW			65536
#define CONNECTION_TEST_STREAMS			8
#define CONNECTION_TEST_PACKET			1200
#define CONNECTION_TEST_LOG				4096
#define CONNECTION_TEST_BYTES			16384
#define CONNECTION_TEST_SECTION			4096
#define CONNECTION_TEST_TARGET			256
#define CONNECTION_TEST_FIELDS			64
#define CONNECTION_TEST_BODY			300000

// the two sides, and all that the owner of the requests was told
typedef struct ConnectionTest {

	QuicStreams client;
	QuicStreams server;
	Http3Connection *http3;
	QuicStream *control;

	char log[CONNECTION_TEST_LOG];
	size_t logged;
	Http3Stream *last;

	// what the owner does
	bool refuses;
	bool resets;
	size_t takes;
	bool limited;

} ConnectionTest;

typedef struct ConnectionBytes {

	u8 bytes[CONNECTION_TEST_BYTES];
	QuicWriter writer;

} ConnectionBytes;

CERVER_PRINTF_FORMAT (2, 3)
static void connection_log (ConnectionTest *test, const char *format, ...) {

	va_list list;
	va_start (list, format);
	const int length = vsnprintf (test->log + test->logged, CONNECTION_TEST_LOG - test->logged, format, list);
	va_end (list);

	test_check_true ((length >= 0) && ((size_t) length < (CONNECTION_TEST_LOG - test->logged)));
	test->logged += (size_t) length;

}

static u8 connection_request (
	void *owner, Http3Stream *stream, const CerverHttpHead *head, const Http2RequestError error, const bool ended
) {

	ConnectionTest *test = (ConnectionTest *) owner;

	if (head) {
		test_check_unsigned_eq (head->major, HTTP3_REQUEST_VERSION_MAJOR, NULL);
		connection_log (
			test, "%llu %s %.*s%s%s\n", (unsigned long long) stream->quic->id,
			cerver_http_method_to_string ((CerverHttpMethod) head->method),
			(int) head->target.length, head->base + head->target.offset,
			(head->flags & CERVER_HTTP_HEAD_STREAMED) ? " streamed" : "", ended ? " ended" : ""
		);
	}

	else connection_log (test, "%llu error %d\n", (unsigned long long) stream->quic->id, (int) error);

	test->last = stream;
	if (test->resets) http3_stream_reset (stream, HTTP3_ERROR_INTERNAL_ERROR);

	return test->refuses ? 1 : 0;

}

static size_t connection_body (void *owner, Http3Stream *stream, const u8 *bytes, const size_t length) {

	ConnectionTest *test = (ConnectionTest *) owner;

	const size_t taken = (test->limited && (test->takes < length)) ? test->takes : length;
	if (test->limited) test->takes -= taken;
	if (taken) connection_log (test, "%llu body %.*s\n", (unsigned long long) stream->quic->id, (int) taken, (const char *) bytes);

	return taken;

}

static void connection_ended (void *owner, Http3Stream *stream) {

	connection_log ((ConnectionTest *) owner, "%llu ended\n", (unsigned long long) stream->quic->id);

}

static void connection_left (void *owner, Http3Stream *stream) {

	connection_log ((ConnectionTest *) owner, "%llu left\n", (unsigned long long) stream->quic->id);

}

// all that a side has to send arrives to the other one, in order
static void connection_move (QuicStreams *from, QuicStreams *to) {

	while (quic_streams_wait (from)) {
		// with its own size, so a read past its end is seen
		u8 *bytes = (u8 *) malloc (CONNECTION_TEST_PACKET);
		test_check_ptr (bytes);

		QuicSentPacket packet;
		(void) memset (&packet, 0, sizeof (QuicSentPacket));
		QuicWriter writer;
		quic_writer_init (&writer, bytes, CONNECTION_TEST_PACKET);
		quic_streams_write (from, &writer, &packet);
		test_check_true (writer.length > 0);

		QuicReader reader;
		quic_reader_init (&reader, bytes, writer.length);
		while (quic_reader_left (&reader)) {
			QuicFrame frame;
			bool refused = false;
			test_check_int_eq (quic_frame_read (&reader, QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL);
			test_check_int_eq (quic_streams_receive (to, &frame, &refused), QUIC_ERROR_NONE, NULL);
			test_check_false (refused);
		}

		for (unsigned int i = 0; i < packet.n_frames; i++) {
			test_check_unsigned_eq (quic_streams_done (from, &packet.frames[i], false), 0, NULL);
		}

		free (bytes);
	}

}

static Http3Error connection_turn (ConnectionTest *test) {

	connection_move (&test->client, &test->server);
	const Http3Error error = http3_connection_receive (test->http3);
	connection_move (&test->server, &test->client);
	connection_move (&test->client, &test->server);

	return error;

}

static void connection_parameters (QuicParameters *parameters) {

	quic_parameters_init (parameters);
	parameters->data = CONNECTION_TEST_DATA;
	parameters->stream_data_bidi_local = CONNECTION_TEST_WINDOW;
	parameters->stream_data_bidi_remote = CONNECTION_TEST_WINDOW;
	parameters->stream_data_uni = CONNECTION_TEST_WINDOW;
	parameters->streams_bidi = CONNECTION_TEST_STREAMS;
	parameters->streams_uni = CONNECTION_TEST_STREAMS;

}

static void connection_options (ConnectionTest *test, Http3Options *options) {

	(void) memset (options, 0, sizeof (Http3Options));
	options->limits.target_size = CONNECTION_TEST_TARGET;
	options->limits.fields_size = CONNECTION_TEST_SECTION;
	options->limits.fields = CONNECTION_TEST_FIELDS;
	options->max_field_section_size = CONNECTION_TEST_SECTION;
	options->websockets = true;
	options->owner.request = connection_request;
	options->owner.body = connection_body;
	options->owner.ended = connection_ended;
	options->owner.left = connection_left;
	options->owner_data = test;

}

// without the stream of control of the client
static ConnectionTest *connection_test_create (void) {

	ConnectionTest *test = (ConnectionTest *) calloc (1, sizeof (ConnectionTest));
	test_check_ptr (test);

	QuicParameters parameters;
	connection_parameters (&parameters);
	quic_streams_init (&test->client, false, &parameters);
	quic_streams_init (&test->server, true, &parameters);
	quic_streams_start (&test->client, &parameters);
	quic_streams_start (&test->server, &parameters);

	Http3Options options;
	connection_options (test, &options);
	test->http3 = http3_connection_create (&test->server, &options);
	test_check_ptr (test->http3);

	return test;

}

static void connection_test_delete (ConnectionTest *test) {

	http3_connection_delete (test->http3);
	quic_streams_end (&test->client);
	quic_streams_end (&test->server);
	free (test);

}

static void connection_write (QuicStream *stream, const void *bytes, const size_t length, const bool end) {

	test_check_unsigned_eq (quic_stream_write (stream, (const u8 *) bytes, length, end), length, NULL);

}

// a stream of one way with some bytes
static QuicStream *connection_uni (ConnectionTest *test, const void *bytes, const size_t length, const bool end) {

	QuicStream *stream = quic_streams_open (&test->client, false);
	test_check_ptr (stream);
	connection_write (stream, bytes, length, end);

	return stream;

}

static ConnectionTest *connection_test_ready (void) {

	ConnectionTest *test = connection_test_create ();

	static const u8 control[] = { 0x00, 0x04, 0x00 };
	test->control = connection_uni (test, control, sizeof (control), false);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);

	return test;

}

static void connection_begin (ConnectionBytes *bytes) {

	quic_writer_init (&bytes->writer, bytes->bytes, sizeof (bytes->bytes));

}

static void connection_frame (ConnectionBytes *bytes, const u64 type, const void *payload, const size_t length) {

	test_check_unsigned_eq (http3_frame_header_write (&bytes->writer, type, length), 0, NULL);
	test_check_true ((sizeof (bytes->bytes) - bytes->writer.length) >= length);
	if (length) (void) memcpy (bytes->bytes + bytes->writer.length, payload, length);
	bytes->writer.length += length;

}

// a HEADERS with pairs of names and values, until a NULL
static void connection_fields (ConnectionBytes *bytes, const char *name, ...) {

	u8 section[CONNECTION_TEST_BYTES / 2];
	QuicWriter writer;
	quic_writer_init (&writer, section, sizeof (section));
	test_check_unsigned_eq (http3_qpack_prefix_write (&writer), 0, NULL);

	va_list list;
	va_start (list, name);
	while (name) {
		const char *value = va_arg (list, const char *);
		const Http2HpackField field = { name, strlen (name), value, strlen (value), false };
		test_check_unsigned_eq (http3_qpack_field_write (&writer, &field), 0, NULL);
		name = va_arg (list, const char *);
	}
	va_end (list);

	connection_frame (bytes, HTTP3_FRAME_TYPE_HEADERS, section, writer.length);

}

#define connection_get(bytes, path, ...)													\
	connection_fields (																		\
		bytes, ":method", "GET", ":scheme", "https", ":authority", "localhost", ":path", path, __VA_ARGS__	\
	)

#define connection_post(bytes, ...)															\
	connection_fields (																		\
		bytes, ":method", "POST", ":scheme", "https", ":authority", "localhost", ":path", "/up", __VA_ARGS__	\
	)

static QuicStream *connection_send (ConnectionTest *test, const ConnectionBytes *bytes, const bool end) {

	QuicStream *stream = quic_streams_open (&test->client, true);
	test_check_ptr (stream);
	connection_write (stream, bytes->bytes, bytes->writer.length, end);

	return stream;

}

static void connection_said (ConnectionTest *test, const char *expected) {

	test_check_str_eq (test->log, expected, NULL);
	test->logged = 0;
	test->log[0] = '\0';

}

// what the server says at the start
static void test_connection_settings (void) {

	ConnectionTest *test = connection_test_create ();
	(void) connection_turn (test);

	QuicStream *control = quic_streams_accept (&test->client);
	test_check_ptr (control);
	test_check_false (control->sends);

	// the type of the stream, a SETTINGS of 5 bytes, 4096 for the fields and the WebSockets
	static const u8 expected[] = { 0x00, 0x04, 0x05, 0x06, 0x50, 0x00, 0x08, 0x01 };
	const u8 *bytes = NULL;
	test_check_unsigned_eq (quic_stream_peek (control, &bytes), sizeof (expected), NULL);
	test_check_int_eq (memcmp (bytes, expected, sizeof (expected)), 0, NULL);
	quic_stream_read (control, sizeof (expected));

	// first that the end is near, then the end; it is never said twice
	test_check_unsigned_eq (http3_connection_goaway (test->http3, false), 0, NULL);
	test_check_unsigned_eq (http3_connection_goaway (test->http3, false), 0, NULL);
	test_check_unsigned_eq (http3_connection_goaway (test->http3, true), 0, NULL);
	test_check_unsigned_eq (http3_connection_goaway (test->http3, true), 0, NULL);
	test_check_unsigned_eq (http3_connection_goaway (test->http3, false), 0, NULL);
	(void) connection_turn (test);

	static const u8 goaway[] = { 0x07, 0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfc, 0x07, 0x01, 0x00 };
	test_check_unsigned_eq (quic_stream_peek (control, &bytes), sizeof (goaway), NULL);
	test_check_int_eq (memcmp (bytes, goaway, sizeof (goaway)), 0, NULL);

	connection_test_delete (test);

	// a client that lets no stream of one way can not be told the settings
	QuicParameters parameters;
	connection_parameters (&parameters);
	QuicStreams server;
	quic_streams_init (&server, true, &parameters);
	parameters.streams_uni = 0;
	quic_streams_start (&server, &parameters);

	Http3Options options;
	connection_options (NULL, &options);
	test_check_null_ptr (http3_connection_create (&server, &options));
	quic_streams_end (&server);

}

// a request with a body and trailers, in two pieces that are cut in each place
static void test_connection_pieces (void) {

	ConnectionBytes bytes;
	connection_begin (&bytes);
	connection_frame (&bytes, 0x21, "unknown", 7);
	connection_post (&bytes, "content-length", "5", "user-agent", "a client of the tests", NULL);
	connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "", 0);
	connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "hello", 5);
	connection_frame (&bytes, 0x21, "", 0);
	connection_fields (&bytes, "checksum", "1", NULL);

	const size_t whole = bytes.writer.length;
	for (size_t cut = 0; cut <= whole; cut++) {
		ConnectionTest *test = connection_test_ready ();

		bytes.writer.length = cut;
		QuicStream *stream = connection_send (test, &bytes, false);
		test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
		connection_write (stream, bytes.bytes + cut, whole - cut, true);
		test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);

		// the body can be told in two parts
		char *split = strstr (test->log, "\n0 body ");
		test_check_ptr (split);
		char *second = strstr (split + 1, "\n0 body ");
		if (second) (void) memmove (second, second + strlen ("\n0 body "), strlen (second + strlen ("\n0 body ")) + 1);
		connection_said (test, "0 POST /up\n0 body hello\n0 ended\n");

		connection_test_delete (test);
	}

	// one byte each time
	ConnectionTest *test = connection_test_ready ();
	QuicStream *stream = quic_streams_open (&test->client, true);
	test_check_ptr (stream);
	for (size_t i = 0; i < whole; i++) {
		connection_write (stream, bytes.bytes + i, 1, i == (whole - 1));
		test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	}
	connection_said (test, "0 POST /up\n0 body h\n0 body e\n0 body l\n0 body l\n0 body o\n0 ended\n");
	connection_test_delete (test);

}

static void test_connection_response (void) {

	ConnectionTest *test = connection_test_ready ();

	ConnectionBytes bytes;
	connection_begin (&bytes);
	connection_get (&bytes, "/one", NULL);
	QuicStream *stream = connection_send (test, &bytes, true);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	connection_said (test, "0 GET /one ended\n");
	test_check_unsigned_eq (test->http3->requests, 1, NULL);

	const Http2HpackField status = { ":status", 7, "200", 3, false };
	const Http2HpackField trailer = { "sum", 3, "7", 1, false };
	test_check_unsigned_eq (http3_stream_fields_send (test->last, &status, 1, false), 0, NULL);

	// a body larger than what a stream keeps
	u8 *body = (u8 *) malloc (CONNECTION_TEST_BODY);
	test_check_ptr (body);
	for (size_t i = 0; i < CONNECTION_TEST_BODY; i++) body[i] = (u8) (i * 7);

	size_t sent = 0;
	size_t received = 0;
	unsigned int heads = 0;
	Http3Header header;
	(void) memset (&header, 0, sizeof (Http3Header));
	u64 frame[2] = { 0, 0 };
	bool full = false;
	bool finished = false;

	while (quic_stream_state (stream, NULL) == QUIC_STREAM_STATE_OPEN) {
		if (sent < CONNECTION_TEST_BODY) {
			const size_t taken = http3_stream_data_send (test->last, body + sent, CONNECTION_TEST_BODY - sent, false);
			sent += taken;
			full = full || (sent < CONNECTION_TEST_BODY);
		}

		else if (!finished && !http3_stream_fields_send (test->last, &trailer, 1, true)) {
			http3_stream_finish (test->last);
			finished = true;
		}

		test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);

		const u8 *part = NULL;
		size_t length = 0;
		while ((length = quic_stream_peek (stream, &part))) {
			size_t taken = 0;
			if (!frame[1]) {
				(void) http3_header_read (&header, part, length, 2, frame, &taken);
				if (frame[1] && (frame[0] == HTTP3_FRAME_TYPE_HEADERS)) heads += 1;
			}

			else {
				taken = (frame[1] < length) ? (size_t) frame[1] : length;
				frame[1] -= taken;
				if (frame[0] == HTTP3_FRAME_TYPE_DATA) {
					test_check_int_eq (memcmp (part, body + received, taken), 0, NULL);
					received += taken;
				}
			}
			quic_stream_read (stream, taken);
		}
	}

	test_check_int_eq (quic_stream_state (stream, NULL), QUIC_STREAM_STATE_ENDED, NULL);
	test_check_true (full);
	test_check_unsigned_eq (received, CONNECTION_TEST_BODY, NULL);
	test_check_unsigned_eq (heads, 2, NULL);
	test_check_unsigned_eq (test->http3->requests, 0, NULL);
	connection_said (test, "");

	free (body);
	connection_test_delete (test);

	// an answer before the body: the client is told to stop without an error
	test = connection_test_ready ();
	connection_begin (&bytes);
	connection_post (&bytes, NULL);
	stream = connection_send (test, &bytes, false);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	connection_said (test, "0 POST /up streamed\n");
	test_check_unsigned_eq (http3_stream_fields_send (test->last, &status, 1, true), 0, NULL);
	http3_stream_finish (test->last);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);

	u64 error = 0;
	test_check_int_eq (quic_stream_send_state (stream, &error), QUIC_STREAM_STATE_RESET, NULL);
	test_check_unsigned_eq (error, HTTP3_ERROR_NO_ERROR, NULL);
	test_check_int_eq (quic_stream_state (stream, NULL), QUIC_STREAM_STATE_OPEN, NULL);
	const u8 *data = NULL;
	test_check_true (quic_stream_peek (stream, &data) > 0);
	connection_test_delete (test);

}

// the owner takes a body little by little
static void test_connection_waits (void) {

	ConnectionTest *test = connection_test_ready ();
	test->limited = true;
	test->takes = 2;

	ConnectionBytes bytes;
	connection_begin (&bytes);
	connection_post (&bytes, NULL);
	connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "hello", 5);
	(void) connection_send (test, &bytes, true);

	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	connection_said (test, "0 POST /up streamed\n0 body he\n");
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	connection_said (test, "");

	test->takes = 3;
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	connection_said (test, "0 body llo\n0 ended\n");

	connection_test_delete (test);

}

// only the stream of control of the client is there
static void connection_check_alone (const ConnectionTest *test) {

	test_check_ptr (test->http3->streams);
	test_check_int_eq (test->http3->streams->kind, HTTP3_STREAM_KIND_CONTROL, NULL);
	test_check_null_ptr (test->http3->streams->next);

}

// a request that is not valid, or that can not be taken, only ends its stream
static void connection_check_reset (const ConnectionBytes *bytes, const bool end, const Http3Error expected, const char *said) {

	ConnectionTest *test = connection_test_ready ();

	QuicStream *stream = connection_send (test, bytes, end);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	connection_said (test, said);

	u64 error = 0;
	test_check_int_eq (quic_stream_state (stream, &error), QUIC_STREAM_STATE_RESET, NULL);
	test_check_unsigned_eq (error, expected, NULL);
	test_check_unsigned_eq (test->http3->requests, 0, NULL);
	connection_check_alone (test);

	// the next one goes on
	ConnectionBytes next;
	connection_begin (&next);
	connection_get (&next, "/next", NULL);
	(void) connection_send (test, &next, true);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	connection_said (test, "4 GET /next ended\n");

	connection_test_delete (test);

}

static void test_connection_malformed (void) {

	ConnectionBytes bytes;

	connection_begin (&bytes);
	connection_check_reset (&bytes, true, HTTP3_ERROR_REQUEST_INCOMPLETE, "");

	connection_frame (&bytes, 0x21, "unknown", 7);
	connection_check_reset (&bytes, true, HTTP3_ERROR_REQUEST_INCOMPLETE, "");

	connection_begin (&bytes);
	connection_get (&bytes, "/", "Upper", "1", "connection", "close", NULL);
	connection_check_reset (&bytes, true, HTTP3_ERROR_MESSAGE_ERROR, "");

	connection_begin (&bytes);
	connection_fields (&bytes, ":method", "GET", ":path", "/", NULL);
	connection_check_reset (&bytes, true, HTTP3_ERROR_MESSAGE_ERROR, "");

	connection_begin (&bytes);
	connection_get (&bytes, "/", "host", "another", NULL);
	connection_check_reset (&bytes, false, HTTP3_ERROR_MESSAGE_ERROR, "");

	// less bytes than it said, with a body and without one, and more
	connection_begin (&bytes);
	connection_post (&bytes, "content-length", "5", NULL);
	connection_check_reset (&bytes, true, HTTP3_ERROR_MESSAGE_ERROR, "");

	connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "hell", 4);
	connection_check_reset (&bytes, true, HTTP3_ERROR_MESSAGE_ERROR, "0 POST /up\n0 body hell\n0 left\n");

	connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "oo", 2);
	connection_check_reset (&bytes, false, HTTP3_ERROR_MESSAGE_ERROR, "0 POST /up\n0 body hell\n0 left\n");

	// trailers before the whole body, and ones that are not valid
	connection_begin (&bytes);
	connection_post (&bytes, "content-length", "5", NULL);
	connection_fields (&bytes, "sum", "1", NULL);
	connection_check_reset (&bytes, false, HTTP3_ERROR_MESSAGE_ERROR, "0 POST /up\n0 left\n");

	connection_begin (&bytes);
	connection_post (&bytes, NULL);
	connection_fields (&bytes, ":path", "/", NULL);
	connection_check_reset (&bytes, false, HTTP3_ERROR_MESSAGE_ERROR, "0 POST /up streamed\n0 left\n");

}

// what is answered with an error: the owner is told, and what follows is not lost
static void test_connection_limits (void) {

	static char large[CONNECTION_TEST_SECTION + 1];
	(void) memset (large, 'a', CONNECTION_TEST_SECTION);
	large[0] = '/';

	char expected[64];
	ConnectionBytes bytes;

	// a target that is too large, fields that are, and a section that is not even kept
	const size_t sizes[] = { CONNECTION_TEST_TARGET + 1, CONNECTION_TEST_SECTION - 1, CONNECTION_TEST_SECTION };
	const Http2RequestError errors[] = {
		HTTP2_REQUEST_ERROR_TARGET_SIZE, HTTP2_REQUEST_ERROR_FIELDS_SIZE, HTTP2_REQUEST_ERROR_FIELDS_SIZE
	};

	for (size_t i = 0; i < 3; i++) {
		ConnectionTest *test = connection_test_ready ();

		const char saved = large[sizes[i]];
		large[sizes[i]] = '\0';
		connection_begin (&bytes);
		if (i) connection_get (&bytes, "/", "large", large, "other", "1", NULL);
		else connection_get (&bytes, large, NULL);
		large[sizes[i]] = saved ? saved : '\0';

		connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "hello", 5);
		(void) connection_send (test, &bytes, true);
		test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);

		(void) snprintf (expected, sizeof (expected), "0 error %d\n0 body hello\n0 ended\n", (int) errors[i]);
		connection_said (test, expected);
		connection_test_delete (test);
	}

	// a method that does not exist
	ConnectionTest *test = connection_test_ready ();
	connection_begin (&bytes);
	connection_fields (&bytes, ":method", "BREW", ":scheme", "https", ":authority", "localhost", ":path", "/", NULL);
	(void) connection_send (test, &bytes, true);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	(void) snprintf (expected, sizeof (expected), "0 error %d\n", (int) HTTP2_REQUEST_ERROR_METHOD);
	connection_said (test, expected);
	connection_test_delete (test);

}

static void connection_tunnel (ConnectionBytes *bytes) {

	connection_begin (bytes);
	connection_fields (
		bytes, ":method", "CONNECT", ":protocol", "websocket", ":scheme", "https",
		":authority", "localhost", ":path", "/chat", "sec-websocket-version", "13", NULL
	);

}

static void test_connection_tunnel (void) {

	ConnectionTest *test = connection_test_ready ();

	ConnectionBytes bytes;
	connection_tunnel (&bytes);
	connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "frame", 5);
	QuicStream *stream = connection_send (test, &bytes, false);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	test_check_ptr (strstr (test->log, " /chat\n0 body frame\n"));
	test_check_true (test->last->tunnel);

	// only DATA goes in it
	connection_begin (&bytes);
	connection_fields (&bytes, "sum", "1", NULL);
	connection_write (stream, bytes.bytes, bytes.writer.length, false);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_FRAME_UNEXPECTED, NULL);

	connection_test_delete (test);

}

// what ends the whole connection, in the stream of a request
static void connection_check_error (const ConnectionBytes *bytes, const bool end, const Http3Error expected) {

	ConnectionTest *test = connection_test_ready ();

	(void) connection_send (test, bytes, end);
	test_check_int_eq (connection_turn (test), expected, NULL);

	// it says the same from there, and reads nothing else
	test_check_int_eq (http3_connection_receive (test->http3), expected, NULL);

	connection_test_delete (test);

}

static void test_connection_errors (void) {

	ConnectionBytes bytes;

	static const u64 unexpected[] = { 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0d, 0xf0700, 0xf0701 };
	for (size_t i = 0; i < (sizeof (unexpected) / sizeof (unexpected[0])); i++) {
		connection_begin (&bytes);
		connection_get (&bytes, "/", NULL);
		connection_frame (&bytes, unexpected[i], "", 0);
		connection_check_error (&bytes, false, HTTP3_ERROR_FRAME_UNEXPECTED);
	}

	connection_begin (&bytes);
	connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "hello", 5);
	connection_check_error (&bytes, false, HTTP3_ERROR_FRAME_UNEXPECTED);

	// nothing follows the trailers
	for (unsigned int i = 0; i < 2; i++) {
		connection_begin (&bytes);
		connection_get (&bytes, "/", NULL);
		connection_fields (&bytes, "sum", "1", NULL);
		if (i) connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "hello", 5);
		else connection_fields (&bytes, "sum", "1", NULL);
		connection_check_error (&bytes, false, HTTP3_ERROR_FRAME_UNEXPECTED);
	}

	// the stream ends in the header of a frame, and in its payload
	for (size_t i = 1; i < 7; i++) {
		connection_begin (&bytes);
		connection_get (&bytes, "/", NULL);
		connection_frame (&bytes, HTTP3_FRAME_TYPE_DATA, "hello", 5);
		bytes.writer.length -= i;
		connection_check_error (&bytes, true, HTTP3_ERROR_FRAME_ERROR);
	}

	// a section that is empty, or that uses the table that there is not
	connection_begin (&bytes);
	connection_frame (&bytes, HTTP3_FRAME_TYPE_HEADERS, "", 0);
	connection_check_error (&bytes, false, HTTP3_ERROR_QPACK_DECOMPRESSION_FAILED);

	connection_begin (&bytes);
	connection_get (&bytes, "/", NULL);
	connection_frame (&bytes, HTTP3_FRAME_TYPE_HEADERS, "\x03\x81\x10\x11", 4);
	connection_check_error (&bytes, false, HTTP3_ERROR_QPACK_DECOMPRESSION_FAILED);

}

typedef struct ConnectionControl {

	const char *bytes;
	size_t length;
	Http3Error error;

} ConnectionControl;

#define CONNECTION_CONTROL(bytes, error)		{ bytes, sizeof (bytes) - 1, HTTP3_ERROR_##error }

// what goes in a stream of one way, whole and one byte each time
static void test_connection_control (void) {

	static const ConnectionControl controls[] = {
		CONNECTION_CONTROL ("\x00\x04\x00", NONE),
		CONNECTION_CONTROL ("\x00\x04\x02\x06\x05", NONE),
		CONNECTION_CONTROL ("\x00\x04\x00\x21\x02zz\x0d\x01\x03\x0d\x01\x04\x07\x01\x04\x07\x01\x00", NONE),
		CONNECTION_CONTROL ("\x00\x04\x00\x80\x0f\x07\x00\x04\x04u=1", NONE),
		CONNECTION_CONTROL ("\x00\x07\x01\x00", MISSING_SETTINGS),
		CONNECTION_CONTROL ("\x00\x21\x00", MISSING_SETTINGS),
		CONNECTION_CONTROL ("\x00\x04\x00\x04\x00", FRAME_UNEXPECTED),
		CONNECTION_CONTROL ("\x00\x04\x00\x00\x00", FRAME_UNEXPECTED),
		CONNECTION_CONTROL ("\x00\x04\x00\x01\x00", FRAME_UNEXPECTED),
		CONNECTION_CONTROL ("\x00\x04\x00\x05\x00", FRAME_UNEXPECTED),
		CONNECTION_CONTROL ("\x00\x04\x00\x02\x00", FRAME_UNEXPECTED),
		CONNECTION_CONTROL ("\x00\x04\x02\x02\x00", SETTINGS_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x02\x06\x40", FRAME_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x44\x01", EXCESSIVE_LOAD),
		CONNECTION_CONTROL ("\x00\x04\x00\x03\x01\x00", ID_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x00\x0d\x01\x03\x0d\x01\x02", ID_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x00\x07\x01\x03\x07\x01\x04", ID_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x00\x07\x00", FRAME_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x00\x07\x02\x00\x00", FRAME_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x00\x07\x09", FRAME_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x00\x80\x0f\x07\x00\x01\x01", ID_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x00\x80\x0f\x07\x01\x01\x00", ID_ERROR),
		CONNECTION_CONTROL ("\x00\x04\x00\x80\x0f\x07\x00\x44\x01", EXCESSIVE_LOAD),
		CONNECTION_CONTROL ("\x01\x00", STREAM_CREATION_ERROR),
		CONNECTION_CONTROL ("\x02\x20", NONE),
		CONNECTION_CONTROL ("\x02\xc1", QPACK_ENCODER_STREAM_ERROR),
		CONNECTION_CONTROL ("\x03\x40", NONE),
		CONNECTION_CONTROL ("\x03\x81", QPACK_DECODER_STREAM_ERROR),
		CONNECTION_CONTROL ("\x21\x81", NONE)
	};

	for (size_t i = 0; i < ((sizeof (controls) / sizeof (controls[0])) * 2); i++) {
		const ConnectionControl *control = &controls[i / 2];
		ConnectionTest *test = connection_test_create ();

		QuicStream *stream = connection_uni (test, control->bytes, (i % 2) ? 1 : control->length, false);
		Http3Error error = connection_turn (test);
		for (size_t n = 1; (i % 2) && (error == HTTP3_ERROR_NONE) && (n < control->length); n++) {
			(void) quic_stream_write (stream, (const u8 *) control->bytes + n, 1, false);
			error = connection_turn (test);
		}

		if (error != control->error) (void) fprintf (stderr, "control %zu\n", i / 2);
		test_check_int_eq (error, control->error, NULL);
		connection_test_delete (test);
	}

	// each one is opened once, and never ends
	for (u8 type = 0; type < 4; type++) {
		if (type != HTTP3_STREAM_TYPE_PUSH) {
			const u8 bytes[] = { type, 0x04, 0x00 };
			const size_t length = (type == HTTP3_STREAM_TYPE_CONTROL) ? 3 : 1;

			ConnectionTest *test = connection_test_create ();
			(void) connection_uni (test, bytes, length, false);
			test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
			(void) connection_uni (test, bytes, length, false);
			test_check_int_eq (connection_turn (test), HTTP3_ERROR_STREAM_CREATION_ERROR, NULL);
			connection_test_delete (test);

			test = connection_test_create ();
			(void) connection_uni (test, bytes, length, true);
			test_check_int_eq (connection_turn (test), HTTP3_ERROR_CLOSED_CRITICAL_STREAM, NULL);
			connection_test_delete (test);

			test = connection_test_create ();
			QuicStream *stream = connection_uni (test, bytes, length, false);
			test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
			quic_stream_reset (stream, 0);
			test_check_int_eq (connection_turn (test), HTTP3_ERROR_CLOSED_CRITICAL_STREAM, NULL);
			connection_test_delete (test);
		}
	}

	// ones that say no type, more of them than the client can have at the same time
	ConnectionTest *test = connection_test_ready ();
	for (unsigned int i = 0; i < (CONNECTION_TEST_STREAMS * 4); i++) {
		(void) connection_uni (test, "", 0, true);
		test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	}
	connection_test_delete (test);

}

static void test_connection_leaves (void) {

	const Http2HpackField status = { ":status", 7, "200", 3, false };

	ConnectionBytes bytes;
	connection_begin (&bytes);
	connection_post (&bytes, NULL);

	// the client cancels its request, and then what it is answered
	for (unsigned int i = 0; i < 2; i++) {
		ConnectionTest *test = connection_test_ready ();
		QuicStream *stream = connection_send (test, &bytes, i == 1);
		test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
		test_check_unsigned_eq (http3_stream_fields_send (test->last, &status, 1, false), 0, NULL);

		if (i) quic_stream_stop (stream, HTTP3_ERROR_REQUEST_CANCELLED);
		else quic_stream_reset (stream, HTTP3_ERROR_REQUEST_CANCELLED);
		test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
		connection_said (test, i ? "0 POST /up ended\n0 left\n" : "0 POST /up streamed\n0 left\n");
		connection_check_alone (test);
		connection_test_delete (test);
	}

	// the owner refuses it, or resets it as soon as it is told
	for (unsigned int i = 0; i < 2; i++) {
		ConnectionTest *test = connection_test_ready ();
		if (i) test->resets = true;
		else test->refuses = true;
		QuicStream *stream = connection_send (test, &bytes, true);
		test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
		connection_said (test, "0 POST /up ended\n");

		u64 error = 0;
		test_check_int_eq (quic_stream_state (stream, &error), QUIC_STREAM_STATE_RESET, NULL);
		test_check_unsigned_eq (error, i ? HTTP3_ERROR_INTERNAL_ERROR : HTTP3_ERROR_REQUEST_REJECTED, NULL);
		test_check_unsigned_eq (test->http3->requests, 0, NULL);
		connection_test_delete (test);
	}

	// after the last GOAWAY the ones that were taken go on, and no other one is
	ConnectionTest *test = connection_test_ready ();
	(void) connection_send (test, &bytes, true);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	test_check_unsigned_eq (http3_connection_goaway (test->http3, true), 0, NULL);
	test_check_unsigned_eq (test->http3->goaway, 4, NULL);

	QuicStream *late = connection_send (test, &bytes, true);
	test_check_int_eq (connection_turn (test), HTTP3_ERROR_NONE, NULL);
	connection_said (test, "0 POST /up ended\n");
	u64 error = 0;
	test_check_int_eq (quic_stream_state (late, &error), QUIC_STREAM_STATE_RESET, NULL);
	test_check_unsigned_eq (error, HTTP3_ERROR_REQUEST_REJECTED, NULL);
	test_check_unsigned_eq (test->http3->requests, 1, NULL);

	// the connection ends: the owner is told of the ones that it has
	http3_connection_delete (test->http3);
	test->http3 = NULL;
	connection_said (test, "0 left\n");
	connection_test_delete (test);

}

void http3_tests_connection (void) {

	(void) printf ("Testing HTTP/3 connection...\n");

	test_run (test_connection_settings);
	test_run (test_connection_pieces);
	test_run (test_connection_response);
	test_run (test_connection_waits);
	test_run (test_connection_malformed);
	test_run (test_connection_limits);
	test_run (test_connection_tunnel);
	test_run (test_connection_errors);
	test_run (test_connection_control);
	test_run (test_connection_leaves);

}
