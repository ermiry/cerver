#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/http/core/connection.h"

#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

#include "../test.h"
#include "http3.h"

#define RESPONSE_TEST_DATA				1048576
#define RESPONSE_TEST_PACKET			1200
#define RESPONSE_TEST_HEAD				1024
#define RESPONSE_TEST_TEXT				1024
#define RESPONSE_TEST_SECTION			4096

// a request to answer, and what its client gets
typedef struct ResponseTest {

	QuicStreams quic;
	Http3Stream stream;
	Http3Response response;

	u8 *bytes;
	size_t length;
	bool ended;

} ResponseTest;

typedef struct ResponseHead {

	char bytes[RESPONSE_TEST_HEAD];
	size_t size;

} ResponseHead;

static void response_test_start (ResponseTest *test) {

	(void) memset (test, 0, sizeof (ResponseTest));

	QuicParameters parameters;
	quic_parameters_init (&parameters);
	parameters.data = RESPONSE_TEST_DATA;
	parameters.stream_data_bidi_local = RESPONSE_TEST_DATA;
	parameters.stream_data_bidi_remote = RESPONSE_TEST_DATA;
	parameters.streams_bidi = 1;
	quic_streams_init (&test->quic, true, &parameters);
	quic_streams_start (&test->quic, &parameters);

	test->stream.quic = quic_streams_open (&test->quic, true);
	test_check_ptr (test->stream.quic);
	test->bytes = (u8 *) malloc (RESPONSE_TEST_DATA);
	test_check_ptr (test->bytes);

}

static void response_test_end (ResponseTest *test) {

	quic_streams_end (&test->quic);
	free (test->bytes);

}

// the client takes all that there is
static void response_move (ResponseTest *test) {

	while (quic_streams_wait (&test->quic)) {
		u8 bytes[RESPONSE_TEST_PACKET];
		QuicSentPacket packet;
		(void) memset (&packet, 0, sizeof (QuicSentPacket));
		QuicWriter writer;
		quic_writer_init (&writer, bytes, sizeof (bytes));
		quic_streams_write (&test->quic, &writer, &packet);

		QuicReader reader;
		quic_reader_init (&reader, bytes, writer.length);
		while (quic_reader_left (&reader)) {
			QuicFrame frame;
			test_check_int_eq (quic_frame_read (&reader, QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL);
			if (frame.type == QUIC_FRAME_TYPE_STREAM) {
				test_check_unsigned_eq (frame.as.data.offset, test->length, NULL);
				if (frame.as.data.length) (void) memcpy (test->bytes + test->length, frame.as.data.data, frame.as.data.length);
				test->length += frame.as.data.length;
				test->ended = frame.as.data.end;
			}
		}

		for (unsigned int i = 0; i < packet.n_frames; i++) {
			test_check_unsigned_eq (quic_streams_done (&test->quic, &packet.frames[i], false), 0, NULL);
		}
	}

}

static void response_head (ResponseHead *head, const unsigned int status, const u8 flags) {

	const u32 word = status;
	(void) memcpy (head->bytes, &word, sizeof (u32));
	head->bytes[sizeof (u32)] = (char) flags;
	head->size = HTTP_CONNECTION_HEAD_SIZE;

}

static void response_head_add (ResponseHead *head, const char *name, const char *value) {

	const u16 name_length = (u16) strlen (name);
	const u32 value_length = (u32) strlen (value);
	test_check_true ((head->size + HTTP_CONNECTION_HEAD_FIELD_SIZE + name_length + value_length) <= RESPONSE_TEST_HEAD);

	(void) memcpy (head->bytes + head->size, &name_length, sizeof (u16));
	(void) memcpy (head->bytes + head->size + sizeof (u16), &value_length, sizeof (u32));
	head->size += HTTP_CONNECTION_HEAD_FIELD_SIZE;
	(void) memcpy (head->bytes + head->size, name, name_length);
	(void) memcpy (head->bytes + head->size + name_length, value, value_length);
	head->size += (size_t) name_length + value_length;

}

// with its own size, so a read past its end is seen
static Http3ResponseResult response_send (ResponseTest *test, const ResponseHead *head, const size_t size) {

	char *copy = (char *) malloc (size ? size : 1);
	test_check_ptr (copy);
	(void) memcpy (copy, head->bytes, size);

	const Http3ResponseResult result = http3_response_head_send (&test->response, &test->stream, copy, size);
	free (copy);

	return result;

}

typedef struct ResponseText {

	char text[RESPONSE_TEST_TEXT];
	size_t length;

} ResponseText;

static int response_field (void *data, const Http2HpackField *field) {

	ResponseText *text = (ResponseText *) data;

	const int length = snprintf (
		text->text + text->length, RESPONSE_TEST_TEXT - text->length, "%.*s=%.*s\n",
		(int) field->name_length, field->name, (int) field->value_length, field->value
	);
	test_check_true ((length > 0) && ((size_t) length < (RESPONSE_TEST_TEXT - text->length)));
	text->length += (size_t) length;

	return 0;

}

// all that the client got: each HEADERS with its fields, and each DATA with its bytes
static void response_said (ResponseTest *test, const bool ended, const char *expected) {

	response_move (test);

	ResponseText text = { { 0 }, 0 };
	Http3Qpack qpack;
	(void) memset (&qpack, 0, sizeof (Http3Qpack));

	size_t position = 0;
	while (position < test->length) {
		Http3Header header;
		(void) memset (&header, 0, sizeof (Http3Header));
		u64 values[2] = { 0, 0 };
		size_t taken = 0;
		test_check_true (http3_header_read (&header, test->bytes + position, test->length - position, 2, values, &taken));
		position += taken;
		test_check_true (values[1] <= (test->length - position));

		if (values[0] == HTTP3_FRAME_TYPE_HEADERS) {
			test_check_int_eq (http3_qpack_decode (
				&qpack, test->bytes + position, (size_t) values[1], RESPONSE_TEST_SECTION, response_field, &text
			), HTTP3_QPACK_RESULT_NONE, NULL);
		}

		else {
			test_check_unsigned_eq (values[0], HTTP3_FRAME_TYPE_DATA, NULL);
			const Http2HpackField body = { "body", 4, (const char *) test->bytes + position, (size_t) values[1], false };
			(void) response_field (&text, &body);
		}

		position += (size_t) values[1];
	}

	http3_qpack_end (&qpack);

	test_check_str_eq (text.text, expected, NULL);
	test_check_true (test->ended == ended);

}

static void test_response_head (void) {

	ResponseTest test;
	response_test_start (&test);

	// an interim one, then the final one without what is only of HTTP/1.1
	ResponseHead head;
	response_head (&head, 103, 0);
	response_head_add (&head, "Link", "</a.css>");
	test_check_int_eq (response_send (&test, &head, head.size), HTTP3_RESPONSE_RESULT_SENT, NULL);
	test_check_false (test.response.head_sent);

	response_head (&head, 200, 0);
	response_head_add (&head, "Content-Type", " text/plain\t");
	response_head_add (&head, "Connection", "keep-alive");
	response_head_add (&head, "Transfer-Encoding", "chunked");
	response_head_add (&head, "Upgrade", "h2c");
	response_head_add (&head, "Content-Length", "5");
	response_head_add (&head, "X-Empty", "");
	test_check_int_eq (response_send (&test, &head, head.size), HTTP3_RESPONSE_RESULT_SENT, NULL);
	test_check_true (test.response.head_sent);

	// only one
	test_check_int_eq (response_send (&test, &head, head.size), HTTP3_RESPONSE_RESULT_FAILED, NULL);

	size_t sent = 0;
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, (const u8 *) "hel", 3, &sent), HTTP3_RESPONSE_RESULT_SENT, NULL);
	test_check_unsigned_eq (sent, 3, NULL);
	test_check_unsigned_eq (http3_response_end (&test.response, &test.stream), 1, NULL);

	// more than what is left is not sent, and what follows the end is dropped
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, (const u8 *) "lo!", 3, &sent), HTTP3_RESPONSE_RESULT_FAILED, NULL);
	test_check_unsigned_eq (sent, 0, NULL);
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, (const u8 *) "lo", 2, &sent), HTTP3_RESPONSE_RESULT_SENT, NULL);
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, (const u8 *) "more", 4, &sent), HTTP3_RESPONSE_RESULT_SENT, NULL);
	test_check_unsigned_eq (sent, 4, NULL);
	test_check_unsigned_eq (http3_response_end (&test.response, &test.stream), 0, NULL);

	response_said (
		&test, true,
		":status=103\nlink=</a.css>\n"
		":status=200\ncontent-type=text/plain\ncontent-length=5\nx-empty=\nbody=hel\nbody=lo\n"
	);
	response_test_end (&test);

}

static void test_response_end (void) {

	// the one of a HEAD: it says a length, and has no body
	ResponseTest test;
	response_test_start (&test);
	ResponseHead head;
	response_head (&head, 200, HTTP_CONNECTION_HEAD_FLAG_END);
	response_head_add (&head, "Content-Length", "500");
	test_check_int_eq (response_send (&test, &head, head.size), HTTP3_RESPONSE_RESULT_SENT, NULL);
	test_check_unsigned_eq (http3_response_end (&test.response, &test.stream), 0, NULL);
	response_said (&test, true, ":status=200\ncontent-length=500\n");
	response_test_end (&test);

	// one that does not say its length ends when it is told
	response_test_start (&test);
	response_head (&head, 200, 0);
	size_t sent = 0;
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, (const u8 *) "a", 1, &sent), HTTP3_RESPONSE_RESULT_FAILED, NULL);
	test_check_unsigned_eq (http3_response_end (&test.response, &test.stream), 1, NULL);
	test_check_int_eq (response_send (&test, &head, head.size), HTTP3_RESPONSE_RESULT_SENT, NULL);
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, (const u8 *) "a", 1, &sent), HTTP3_RESPONSE_RESULT_SENT, NULL);
	response_said (&test, false, ":status=200\nbody=a\n");
	test_check_unsigned_eq (http3_response_end (&test.response, &test.stream), 0, NULL);
	response_said (&test, true, ":status=200\nbody=a\n");
	response_test_end (&test);

}

// a success that is not of the handshake does not open a tunnel
static void test_response_tunnel (void) {

	for (unsigned int i = 0; i < 2; i++) {
		ResponseTest test;
		response_test_start (&test);
		test.stream.tunnel = true;
		ResponseHead head;
		response_head (&head, 200, i ? HTTP_CONNECTION_HEAD_FLAG_TUNNEL : 0);
		test_check_int_eq (response_send (&test, &head, head.size), HTTP3_RESPONSE_RESULT_SENT, NULL);
		response_said (&test, false, i ? ":status=200\n" : ":status=403\n");
		response_test_end (&test);
	}

}

static void test_response_invalid (void) {

	static const unsigned int statuses[] = { 0, 99, 1000 };
	for (size_t i = 0; i < 3; i++) {
		ResponseTest test;
		response_test_start (&test);
		ResponseHead head;
		response_head (&head, statuses[i], 0);
		test_check_int_eq (response_send (&test, &head, head.size), HTTP3_RESPONSE_RESULT_FAILED, NULL);
		response_said (&test, false, "");
		response_test_end (&test);
	}

	static const char *const fields[][2] = {
		{ "", "1" }, { "a b", "1" }, { "name", "a\nb" }, { ":status", "200" }, { "content-length", "x" }
	};
	for (size_t i = 0; i < 5; i++) {
		ResponseTest test;
		response_test_start (&test);
		ResponseHead head;
		response_head (&head, 200, 0);
		response_head_add (&head, fields[i][0], fields[i][1]);
		test_check_int_eq (response_send (&test, &head, head.size), HTTP3_RESPONSE_RESULT_FAILED, NULL);
		response_said (&test, false, "");
		response_test_end (&test);
	}

	// cut in each place: only between two fields it is a head
	ResponseHead head;
	response_head (&head, 200, 0);
	const size_t first = head.size;
	response_head_add (&head, "one", "1");
	const size_t second = head.size;
	response_head_add (&head, "two", "2");
	for (size_t size = 0; size <= head.size; size++) {
		ResponseTest test;
		response_test_start (&test);
		const bool whole = (size == first) || (size == second) || (size == head.size);
		test_check_int_eq (response_send (&test, &head, size), whole ? HTTP3_RESPONSE_RESULT_SENT : HTTP3_RESPONSE_RESULT_FAILED, NULL);
		response_test_end (&test);
	}

}

// a head and a body wait for the place that their client did not make
static void test_response_waits (void) {

	ResponseTest test;
	response_test_start (&test);

	ResponseHead head;
	response_head (&head, 200, 0);
	test_check_int_eq (response_send (&test, &head, head.size), HTTP3_RESPONSE_RESULT_SENT, NULL);

	u8 *body = (u8 *) calloc (1, QUIC_STREAM_OUTPUT_MAX);
	test_check_ptr (body);
	size_t sent = 0;
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, body, QUIC_STREAM_OUTPUT_MAX, &sent), HTTP3_RESPONSE_RESULT_WAITS, NULL);
	test_check_true ((sent > 0) && (sent < QUIC_STREAM_OUTPUT_MAX));
	const size_t left = QUIC_STREAM_OUTPUT_MAX - sent;
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, body, left, &sent), HTTP3_RESPONSE_RESULT_WAITS, NULL);

	// another response of the same stream, only to see that a head waits too
	Http3Response other;
	(void) memset (&other, 0, sizeof (Http3Response));
	test_check_int_eq (http3_response_head_send (&other, &test.stream, head.bytes, head.size), HTTP3_RESPONSE_RESULT_WAITS, NULL);
	test_check_false (other.head_sent);

	response_move (&test);
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, body, left, &sent), HTTP3_RESPONSE_RESULT_SENT, NULL);
	test_check_unsigned_eq (sent, left, NULL);

	// its client does not want it
	quic_stream_reset (test.stream.quic, 0);
	test_check_int_eq (http3_response_body_send (&test.response, &test.stream, body, 1, &sent), HTTP3_RESPONSE_RESULT_FAILED, NULL);

	free (body);
	response_test_end (&test);

}

void http3_tests_response (void) {

	(void) printf ("Testing HTTP/3 response...\n");

	test_run (test_response_head);
	test_run (test_response_end);
	test_run (test_response_tunnel);
	test_run (test_response_invalid);
	test_run (test_response_waits);

}
