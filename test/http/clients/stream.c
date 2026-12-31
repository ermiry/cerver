#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/clients/client.h>
#include "cerver/http/clients/internal.h"
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/http2/stream.h>
#include <cerver/http/requests/method.h>

#include "../../test.h"
#include "../http.h"

// the HTTP/2 of a connection of a client, without a connection: the test is its server, writes each frame that
// arrives and reads each one that goes out

#define STREAM_TEST_URL						"http://localhost:8080/path?query=1"
// the header list of a GET of it: the names and the values of its four fields, and 32 bytes for each one
#define STREAM_TEST_LIST_SIZE				191

#define STREAM_TEST_MAX_RESPONSE			(1 << 21)
#define STREAM_TEST_BUFFER_SIZE				(1 << 15)
#define STREAM_TEST_PIECE_SIZE				(1 << 14)
#define STREAM_TEST_FRAME_TYPES				16

// a body over the default window of a connection of HTTP/2
#define STREAM_TEST_BODY_SIZE				100000

// more than what the defenses take of frames without a use in a window of time, that does not move in these tests
#define STREAM_TEST_MANY					5000
#define STREAM_TEST_CANCELLED				10000

// a value that fits in the table, and the times that make a list over the limit of the client
#define STREAM_TEST_LARGE_VALUE				3000
#define STREAM_TEST_LARGE_FIELDS			30

// the fields of a head that make the table of its connection grow, and a name or a value of them
#define STREAM_TEST_GROW_FIELDS				30
#define STREAM_TEST_GROW_SIZE				32

#define STREAM_TEST_LIMIT					10
#define STREAM_TEST_STATUS_OK				"200"

typedef struct StreamTest {

	CerverHttpClient client;
	HttpClientSession *session;

	// what its server reads
	size_t preface;
	Http2FrameParser parser;
	Http2HpackDecoder *decoder;

	unsigned int frames[STREAM_TEST_FRAME_TYPES];
	unsigned int answers;
	u64 data;
	bool ended;
	u32 last_stream;
	u32 last_code;
	char fields[STREAM_TEST_BUFFER_SIZE];

	// what its server writes
	Http2HpackEncoder *encoder;

} StreamTest;

#pragma region server

static int stream_test_on_field (void *data, const Http2HpackField *field) {

	StreamTest *test = (StreamTest *) data;

	const size_t used = strlen (test->fields);

	(void) snprintf (
		test->fields + used, STREAM_TEST_BUFFER_SIZE - used, "%.*s=%.*s%s;",
		(int) field->name_length, field->name, (int) field->value_length, field->value, field->sensitive ? "!" : ""
	);

	return 0;

}

static int stream_test_on_frame (Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload) {

	StreamTest *test = (StreamTest *) parser->data;

	test->frames[frame->type] += 1;

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_HEADERS:
			test->fields[0] = '\0';
			test->last_stream = frame->stream_id;
			test_check_unsigned_eq (
				http2_hpack_decode (test->decoder, payload, frame->length, 0, stream_test_on_field, test),
				HTTP2_HPACK_ERROR_NONE, NULL
			);
			break;

		case HTTP2_FRAME_TYPE_DATA: test->data += frame->length; break;

		case HTTP2_FRAME_TYPE_RST_STREAM: test->last_code = http2_frame_word_read (payload); break;

		case HTTP2_FRAME_TYPE_GOAWAY:
			test->last_code = http2_frame_word_read (payload + HTTP2_FRAME_WORD_SIZE);
			break;

		case HTTP2_FRAME_TYPE_SETTINGS:
		case HTTP2_FRAME_TYPE_PING:
			if (frame->flags & HTTP2_FRAME_FLAG_ACK) test->answers += 1;
			break;

		default: break;
	}

	if ((frame->type == HTTP2_FRAME_TYPE_HEADERS) || (frame->type == HTTP2_FRAME_TYPE_DATA)) {
		test->ended = (frame->flags & HTTP2_FRAME_FLAG_END_STREAM);
	}

	return 0;

}

// its server reads some of the bytes that the session has, false when there are none
static bool stream_test_read (StreamTest *test, const size_t most) {

	size_t length = 0;
	const u8 *bytes = http_client_session_output (test->session, &length);

	if (bytes) {
		http_client_session_delivered (test->session);

		if (length > most) length = most;

		const size_t missing = HTTP2_CLIENT_PREFACE_SIZE - test->preface;
		const size_t preface = (length < missing) ? length : missing;

		test_check (!memcmp (bytes, &(HTTP2_CLIENT_PREFACE)[test->preface], preface), "the preface is not valid");
		test->preface += preface;

		(void) http2_frame_parser_execute (&test->parser, bytes + preface, length - preface);
		test_check_unsigned_eq (test->parser.error, HTTP2_ERROR_NO_ERROR, NULL);

		http_client_session_sent (test->session, length);
	}

	return bytes != NULL;

}

static void stream_test_flush (StreamTest *test) {

	while (stream_test_read (test, SIZE_MAX)) {}

}

static void stream_test_frame (
	StreamTest *test, const u8 type, const u8 flags, const u32 stream_id, const void *payload, const size_t length
) {

	static u8 bytes[HTTP2_FRAME_HEADER_SIZE + STREAM_TEST_BUFFER_SIZE];

	const Http2Frame frame = { .length = (u32) length, .type = type, .flags = flags, .stream_id = stream_id };
	http2_frame_header_write (bytes, &frame);

	if (length) (void) memcpy (bytes + HTTP2_FRAME_HEADER_SIZE, payload, length);

	http_client_session_received (test->session, bytes, HTTP2_FRAME_HEADER_SIZE + length, 0);

}

static void stream_test_word (StreamTest *test, const u8 type, const u32 stream_id, const u32 value) {

	u8 payload[HTTP2_FRAME_WORD_SIZE] = { 0 };
	http2_frame_word_write (payload, value);

	stream_test_frame (test, type, 0, stream_id, payload, HTTP2_FRAME_WORD_SIZE);

}

static void stream_test_setting (StreamTest *test, const u16 setting, const u32 value) {

	u8 payload[HTTP2_FRAME_SETTING_SIZE] = { 0 };
	http2_frame_setting_write (payload, setting, value);

	stream_test_frame (test, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, payload, HTTP2_FRAME_SETTING_SIZE);

}

static void stream_test_goaway (StreamTest *test, const u32 last_id, const Http2Error error) {

	u8 payload[HTTP2_FRAME_GOAWAY_MIN_SIZE] = { 0 };
	http2_frame_word_write (payload, last_id);
	http2_frame_word_write (payload + HTTP2_FRAME_WORD_SIZE, (u32) error);

	stream_test_frame (test, HTTP2_FRAME_TYPE_GOAWAY, 0, 0, payload, HTTP2_FRAME_GOAWAY_MIN_SIZE);

}

// a header block with the fields of a list of names and values, that ends with NULL
static void stream_test_headers (StreamTest *test, const u32 stream_id, const bool ends, const char *const *list) {

	http2_hpack_encoder_begin (test->encoder);

	for (size_t idx = 0; list[idx]; idx += 2) {
		const Http2HpackField field = {
			.name = list[idx], .name_length = strlen (list[idx]),
			.value = list[idx + 1], .value_length = strlen (list[idx + 1]), .sensitive = false
		};

		(void) http2_hpack_encoder_add (test->encoder, &field);
	}

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (test->encoder, &size);

	stream_test_frame (
		test, HTTP2_FRAME_TYPE_HEADERS,
		(u8) (HTTP2_FRAME_FLAG_END_HEADERS | (ends ? HTTP2_FRAME_FLAG_END_STREAM : 0)), stream_id, block, size
	);

}

static void stream_test_status (StreamTest *test, const u32 stream_id, const char *status, const bool ends) {

	const char *const list[] = { ":status", status, NULL };

	stream_test_headers (test, stream_id, ends, list);

}

static void stream_test_data (StreamTest *test, const u32 stream_id, const char *data, const bool ends) {

	stream_test_frame (
		test, HTTP2_FRAME_TYPE_DATA, ends ? HTTP2_FRAME_FLAG_END_STREAM : 0, stream_id, data, strlen (data)
	);

}

#pragma endregion

#pragma region client

static StreamTest *stream_test_new (void) {

	StreamTest *test = (StreamTest *) calloc (1, sizeof (StreamTest));
	test_check_ptr (test);

	test->client.http2 = CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE;
	test->client.max_response_size = STREAM_TEST_MAX_RESPONSE;

	test->session = http_client_session_create (0);
	test_check_ptr (test->session);

	http2_frame_parser_init (&test->parser, stream_test_on_frame, test, HTTP2_FRAME_DEFAULT_MAX_SIZE);
	test->decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test->encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);

	return test;

}

// a session whose server sent its SETTINGS
static StreamTest *stream_test_open (void) {

	StreamTest *test = stream_test_new ();

	stream_test_frame (test, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, NULL, 0);
	stream_test_flush (test);

	return test;

}

static void stream_test_delete (StreamTest *test) {

	http_client_session_closed (test->session, 0);

	CerverHttpClientRequest *request = http_client_session_take (test->session);
	while (request) {
		cerver_http_client_request_delete (request);
		request = http_client_session_take (test->session);
	}

	http_client_session_delete (test->session);

	http2_frame_parser_end (&test->parser);
	http2_hpack_decoder_delete (test->decoder);
	http2_hpack_encoder_delete (test->encoder);

	free (test);

}

static CerverHttpClientRequest *stream_test_request (StreamTest *test, const CerverHttpMethod method) {

	CerverHttpClientRequest *request = cerver_http_client_request_create (&test->client, method, STREAM_TEST_URL);
	test_check_ptr (request);

	http_client_response_start (request);

	return request;

}

static CerverHttpClientRequest *stream_test_add (StreamTest *test) {

	CerverHttpClientRequest *request = stream_test_request (test, REQUEST_METHOD_GET);
	http_client_session_add (test->session, request, 0);

	return request;

}

static CerverHttpClientRequest *stream_test_send (StreamTest *test) {

	CerverHttpClientRequest *request = stream_test_add (test);
	stream_test_flush (test);

	return request;

}

// the next request that ended is the one of the test, and ended like this
static void stream_test_ended (
	StreamTest *test, CerverHttpClientRequest *request,
	const HttpClientStreamEnd end, const CerverHttpClientError error
) {

	test_check_ptr_eq (http_client_session_take (test->session), request);
	test_check_unsigned_eq (request->stream.end, end, NULL);
	test_check_unsigned_eq (request->response.error, error, NULL);

	cerver_http_client_request_delete (request);

}

static void stream_test_done (StreamTest *test, CerverHttpClientRequest *request) {

	stream_test_ended (test, request, HTTP_CLIENT_STREAM_END_DONE, CERVER_HTTP_CLIENT_ERROR_NONE);

}

// the session ended by an error of its server, that it was told
static void stream_test_failed (StreamTest *test, const Http2Error error) {

	test_check (test->session->failed, "the session goes on");
	test_check_unsigned_eq (test->session->error, error, NULL);

	stream_test_flush (test);
	test_check_unsigned_eq (test->frames[HTTP2_FRAME_TYPE_GOAWAY], 1, NULL);
	test_check_unsigned_eq (test->last_code, error, NULL);

	stream_test_delete (test);

}

// every byte that arrived was given back, or waits to be
static void stream_test_window (const StreamTest *test) {

	test_check_unsigned_eq (
		(u64) test->session->receive_window + test->session->unacknowledged, HTTP_CLIENT_SESSION_WINDOW, NULL
	);

}

#pragma endregion

#pragma region requests

static void test_stream_request (void) {

	StreamTest *test = stream_test_new ();

	CerverHttpClientRequest *request = stream_test_request (test, REQUEST_METHOD_POST);
	test_check_unsigned_eq (cerver_http_client_request_add_header (request, "X-Custom", " value "), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_add_header (request, "Connection", "close"), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_add_header (request, "Authorization", "secret"), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_set_body (request, "text/plain", "body", 4), 0, NULL);

	// one request goes before the SETTINGS of its server, and only one
	test_check_unsigned_eq (http_client_session_room (test->session), 1, NULL);
	http_client_session_add (test->session, request, 0);
	test_check_unsigned_eq (http_client_session_room (test->session), 0, NULL);

	stream_test_flush (test);

	test_check_unsigned_eq (test->frames[HTTP2_FRAME_TYPE_SETTINGS], 1, NULL);
	test_check_unsigned_eq (test->frames[HTTP2_FRAME_TYPE_WINDOW_UPDATE], 1, NULL);
	test_check_unsigned_eq (test->frames[HTTP2_FRAME_TYPE_HEADERS], 1, NULL);
	test_check_unsigned_eq (test->last_stream, 1, NULL);
	test_check_str_eq (
		test->fields,
		":method=POST;:scheme=http;:authority=localhost:8080;:path=/path?query=1;x-custom=value;"
		"authorization=secret!;content-type=text/plain;content-length=4;", NULL
	);
	test_check_unsigned_eq (test->data, 4, NULL);
	test_check (test->ended, "the stream did not end");

	stream_test_frame (test, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, NULL, 0);
	test_check_unsigned_eq (http_client_session_room (test->session), HTTP_CLIENT_SESSION_STREAMS - 1, NULL);
	stream_test_flush (test);
	test_check_unsigned_eq (test->answers, 1, NULL);

	const char *const early[] = { ":status", "103", "link", "</style.css>", NULL };
	stream_test_headers (test, 1, false, early);

	const char *const head[] = { ":status", "201", "content-type", "text/plain", "content-length", "5", "x-empty", "", NULL };
	stream_test_headers (test, 1, false, head);
	stream_test_data (test, 1, "he", false);
	stream_test_data (test, 1, "llo", false);

	const char *const trailers[] = { "x-trailer", "value", NULL };
	stream_test_headers (test, 1, true, trailers);

	const CerverHttpClientResponse *response = &request->response;
	test_check_unsigned_eq (cerver_http_client_response_status (response), 201, NULL);
	test_check_str_eq (cerver_http_client_response_header (response, "Content-Type").data, "text/plain", NULL);
	test_check_str_eq (cerver_http_client_response_header (response, "x-empty").data, "", NULL);
	test_check_null_ptr (cerver_http_client_response_header (response, "link").data);
	test_check_str_eq (cerver_http_client_response_body (response).data, "hello", NULL);
	test_check_unsigned_eq (cerver_http_client_response_body (response).length, 5, NULL);

	stream_test_done (test, request);
	stream_test_window (test);

	stream_test_delete (test);

}

static void test_stream_room (void) {

	StreamTest *test = stream_test_open ();

	stream_test_setting (test, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, STREAM_TEST_LIMIT);
	test_check_unsigned_eq (http_client_session_room (test->session), STREAM_TEST_LIMIT, NULL);

	(void) stream_test_send (test);
	test_check_unsigned_eq (http_client_session_room (test->session), STREAM_TEST_LIMIT - 1, NULL);

	stream_test_setting (test, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, 0);
	test_check_unsigned_eq (http_client_session_room (test->session), 0, NULL);

	stream_test_setting (test, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, 0xFFFFFFFFU);
	test_check_unsigned_eq (http_client_session_room (test->session), HTTP_CLIENT_SESSION_STREAMS - 1, NULL);

	// the last id is used, and it is still one of the client
	test->session->next_stream_id = HTTP2_STREAM_ID_MAX;
	CerverHttpClientRequest *last = stream_test_send (test);
	test_check_unsigned_eq (http_client_session_room (test->session), 0, NULL);
	stream_test_status (test, HTTP2_STREAM_ID_MAX, STREAM_TEST_STATUS_OK, true);
	stream_test_done (test, last);

	stream_test_delete (test);

}

// what can not go in HTTP/2 fails alone, without an id
static void test_stream_not_encodable (void) {

	StreamTest *test = stream_test_open ();

	CerverHttpClientRequest *tunnel = stream_test_request (test, REQUEST_METHOD_CONNECT);
	http_client_session_add (test->session, tunnel, 0);
	stream_test_ended (test, tunnel, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_SEND);

	// neither can a list that its server does not take, also by one byte
	stream_test_setting (test, HTTP2_SETTING_MAX_HEADER_LIST_SIZE, STREAM_TEST_LIST_SIZE - 1);
	CerverHttpClientRequest *large = stream_test_add (test);
	stream_test_ended (test, large, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_SEND);

	stream_test_setting (test, HTTP2_SETTING_MAX_HEADER_LIST_SIZE, STREAM_TEST_LIST_SIZE);
	(void) stream_test_send (test);
	test_check_unsigned_eq (test->last_stream, 1, NULL);

	stream_test_delete (test);

}

static void test_stream_body (void) {

	StreamTest *test = stream_test_open ();

	char *body = (char *) calloc (1, STREAM_TEST_BODY_SIZE);
	CerverHttpClientRequest *request = stream_test_request (test, REQUEST_METHOD_POST);
	(void) cerver_http_client_request_set_body (request, NULL, body, STREAM_TEST_BODY_SIZE);
	free (body);

	http_client_session_add (test->session, request, 0);
	stream_test_flush (test);
	test_check_unsigned_eq (test->data, HTTP2_WINDOW_DEFAULT_SIZE, NULL);

	// both windows have to let it go
	stream_test_word (test, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, STREAM_TEST_BODY_SIZE);
	stream_test_flush (test);
	test_check_unsigned_eq (test->data, HTTP2_WINDOW_DEFAULT_SIZE, NULL);

	stream_test_word (test, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, 1);
	stream_test_flush (test);
	test_check_unsigned_eq (test->data, HTTP2_WINDOW_DEFAULT_SIZE + 1, NULL);

	stream_test_setting (test, HTTP2_SETTING_INITIAL_WINDOW_SIZE, STREAM_TEST_BODY_SIZE);
	stream_test_flush (test);
	test_check_unsigned_eq (test->data, STREAM_TEST_BODY_SIZE, NULL);
	test_check (test->ended, "the stream did not end");

	stream_test_status (test, 1, STREAM_TEST_STATUS_OK, true);
	stream_test_done (test, request);

	// a server answers before the whole body: the rest is not sent, and the response is good
	request = stream_test_request (test, REQUEST_METHOD_POST);
	char *large = (char *) calloc (1, STREAM_TEST_MAX_RESPONSE);
	(void) cerver_http_client_request_set_body (request, NULL, large, STREAM_TEST_MAX_RESPONSE);
	free (large);

	http_client_session_add (test->session, request, 0);
	stream_test_flush (test);
	stream_test_status (test, 3, "413", true);
	stream_test_flush (test);
	test_check_unsigned_eq (test->frames[HTTP2_FRAME_TYPE_RST_STREAM], 1, NULL);
	test_check_unsigned_eq (test->last_code, HTTP2_ERROR_CANCEL, NULL);
	stream_test_done (test, request);

	stream_test_delete (test);

}

// two bodies share the window of their connection, by turns
static void test_stream_bodies (void) {

	StreamTest *test = stream_test_open ();

	char *body = (char *) calloc (1, HTTP2_WINDOW_DEFAULT_SIZE);

	CerverHttpClientRequest *requests[2] = { NULL, NULL };
	for (unsigned int idx = 0; idx < 2; idx++) {
		requests[idx] = stream_test_request (test, REQUEST_METHOD_POST);
		(void) cerver_http_client_request_set_body (requests[idx], NULL, body, HTTP2_WINDOW_DEFAULT_SIZE);
		http_client_session_add (test->session, requests[idx], 0);
	}

	free (body);

	stream_test_flush (test);
	test_check_unsigned_eq (test->data, HTTP2_WINDOW_DEFAULT_SIZE, NULL);
	test_check (requests[0]->stream.framed && requests[1]->stream.framed, "a body waits for the other one");

	stream_test_word (test, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_DEFAULT_SIZE);
	stream_test_flush (test);
	test_check_unsigned_eq (test->data, 2 * HTTP2_WINDOW_DEFAULT_SIZE, NULL);

	stream_test_delete (test);

}

static void test_stream_windows (void) {

	StreamTest *test = stream_test_open ();

	char *piece = (char *) calloc (1, STREAM_TEST_PIECE_SIZE);

	CerverHttpClientRequest *request = stream_test_send (test);
	stream_test_status (test, 1, STREAM_TEST_STATUS_OK, false);

	const unsigned int updates = test->frames[HTTP2_FRAME_TYPE_WINDOW_UPDATE];

	for (size_t sent = 0; sent < STREAM_TEST_MAX_RESPONSE; sent += STREAM_TEST_PIECE_SIZE) {
		stream_test_frame (test, HTTP2_FRAME_TYPE_DATA, 0, 1, piece, STREAM_TEST_PIECE_SIZE);
		stream_test_window (test);
	}

	stream_test_flush (test);
	test_check (test->frames[HTTP2_FRAME_TYPE_WINDOW_UPDATE] > updates, "no window was given back");

	// one byte over the limit of the client
	stream_test_frame (test, HTTP2_FRAME_TYPE_DATA, 0, 1, piece, 1);
	stream_test_ended (test, request, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_SIZE);
	test_check (!test->session->failed, "a large response ended its session");

	free (piece);

	stream_test_delete (test);

}

#pragma endregion

#pragma region responses

static void stream_test_malformed (const CerverHttpMethod method, const char *const *head, const char *data) {

	StreamTest *test = stream_test_open ();

	CerverHttpClientRequest *request = stream_test_request (test, method);
	http_client_session_add (test->session, request, 0);
	stream_test_flush (test);

	stream_test_headers (test, 1, !data, head);
	if (data) stream_test_data (test, 1, data, true);

	stream_test_ended (test, request, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_RESPONSE);
	test_check (!test->session->failed, "a response ended its session");

	stream_test_flush (test);
	test_check_unsigned_eq (test->last_code, HTTP2_ERROR_PROTOCOL_ERROR, NULL);

	stream_test_delete (test);

}

static void test_stream_malformed (void) {

	const char *const none[] = { "x-name", "value", NULL };
	const char *const repeated[] = { ":status", "200", ":status", "200", NULL };
	const char *const late[] = { ":status", "200", "x-name", "value", ":path", "/", NULL };
	const char *const word[] = { ":status", "2x0", NULL };
	const char *const upper[] = { ":status", "200", "X-Name", "value", NULL };
	const char *const connection[] = { ":status", "200", "connection", "close", NULL };
	const char *const switching[] = { ":status", "101", NULL };
	const char *const informational[] = { ":status", "103", NULL };
	const char *const length[] = { ":status", "200", "content-length", "3", NULL };
	const char *const empty[] = { ":status", "204", NULL };

	stream_test_malformed (REQUEST_METHOD_GET, none, NULL);
	stream_test_malformed (REQUEST_METHOD_GET, repeated, NULL);
	stream_test_malformed (REQUEST_METHOD_GET, late, NULL);
	stream_test_malformed (REQUEST_METHOD_GET, word, NULL);
	stream_test_malformed (REQUEST_METHOD_GET, upper, NULL);
	stream_test_malformed (REQUEST_METHOD_GET, connection, NULL);
	stream_test_malformed (REQUEST_METHOD_GET, switching, NULL);
	stream_test_malformed (REQUEST_METHOD_GET, informational, NULL);
	stream_test_malformed (REQUEST_METHOD_GET, length, NULL);
	stream_test_malformed (REQUEST_METHOD_GET, length, "ab");
	stream_test_malformed (REQUEST_METHOD_GET, length, "abcd");
	stream_test_malformed (REQUEST_METHOD_GET, informational, "data");
	stream_test_malformed (REQUEST_METHOD_GET, empty, "data");
	stream_test_malformed (REQUEST_METHOD_HEAD, length, "abc");

}

// what is wrong ends the stream when it arrives: its server does not have to end it
static void test_stream_malformed_at_once (void) {

	const char *const length[] = { ":status", "200", "content-length", "3", NULL };
	const char *const trailers[] = { "x-trailer", "value", NULL };

	StreamTest *test = stream_test_open ();

	CerverHttpClientRequest *switching = stream_test_send (test);
	CerverHttpClientRequest *longer = stream_test_send (test);
	CerverHttpClientRequest *unended = stream_test_send (test);

	stream_test_status (test, 1, "101", false);
	stream_test_ended (test, switching, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_RESPONSE);

	stream_test_headers (test, 3, false, length);
	stream_test_data (test, 3, "abcd", false);
	stream_test_ended (test, longer, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_RESPONSE);

	stream_test_status (test, 5, STREAM_TEST_STATUS_OK, false);
	stream_test_headers (test, 5, false, trailers);
	stream_test_ended (test, unended, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_RESPONSE);

	stream_test_delete (test);

}

// a short block that the table makes large: only its response fails, and the table is still good
static void test_stream_large_head (void) {

	static char value[STREAM_TEST_LARGE_VALUE];
	(void) memset (value, 'a', STREAM_TEST_LARGE_VALUE - 1);

	const char *large[(STREAM_TEST_LARGE_FIELDS * 2) + 1] = { ":status", STREAM_TEST_STATUS_OK };
	for (size_t idx = 2; idx < (STREAM_TEST_LARGE_FIELDS * 2); idx += 2) {
		large[idx] = "x-large";
		large[idx + 1] = value;
	}

	StreamTest *test = stream_test_open ();

	CerverHttpClientRequest *request = stream_test_send (test);
	stream_test_headers (test, 1, true, large);
	stream_test_ended (test, request, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_SIZE);

	request = stream_test_send (test);
	large[4] = NULL;
	stream_test_headers (test, 3, true, large);
	test_check_str_eq (cerver_http_client_response_header (&request->response, "x-large").data, value, NULL);
	stream_test_done (test, request);

	stream_test_delete (test);

}

// a head that starts with a field of the table and makes it grow with the next ones: the response has its own copy
static void test_stream_table_grows (void) {

	static char names[STREAM_TEST_GROW_FIELDS][STREAM_TEST_GROW_SIZE];
	static char values[STREAM_TEST_GROW_FIELDS][STREAM_TEST_GROW_SIZE];

	const char *head[(STREAM_TEST_GROW_FIELDS * 2) + 5] = { ":status", STREAM_TEST_STATUS_OK, "x-first", "the first value" };
	for (size_t idx = 0; idx < STREAM_TEST_GROW_FIELDS; idx++) {
		(void) snprintf (names[idx], STREAM_TEST_GROW_SIZE, "x-grow-%zu", idx);
		(void) snprintf (values[idx], STREAM_TEST_GROW_SIZE, "the value %zu", idx);

		head[(idx * 2) + 4] = names[idx];
		head[(idx * 2) + 5] = values[idx];
	}

	StreamTest *test = stream_test_open ();

	// the table has the first field after this one
	CerverHttpClientRequest *request = stream_test_send (test);
	const char *const first[] = { ":status", STREAM_TEST_STATUS_OK, "x-first", "the first value", NULL };
	stream_test_headers (test, 1, true, first);
	stream_test_done (test, request);

	request = stream_test_send (test);
	stream_test_headers (test, 3, true, head);

	const CerverHttpClientResponse *response = &request->response;
	test_check_str_eq (cerver_http_client_response_header (response, "x-first").data, "the first value", NULL);
	for (size_t idx = 0; idx < STREAM_TEST_GROW_FIELDS; idx++) {
		test_check_str_eq (cerver_http_client_response_header (response, names[idx]).data, values[idx], NULL);
	}

	stream_test_done (test, request);

	stream_test_delete (test);

}

static void test_stream_without_body (void) {

	const char *const length[] = { ":status", "200", "content-length", "3", NULL };

	StreamTest *test = stream_test_open ();

	CerverHttpClientRequest *head = stream_test_request (test, REQUEST_METHOD_HEAD);
	http_client_session_add (test->session, head, 0);
	CerverHttpClientRequest *unchanged = stream_test_send (test);

	stream_test_headers (test, 1, true, length);
	stream_test_done (test, head);

	stream_test_status (test, 3, "304", false);
	stream_test_data (test, 3, "", true);
	stream_test_done (test, unchanged);

	stream_test_delete (test);

}

#pragma endregion

#pragma region ends

static void test_stream_goaway (void) {

	StreamTest *test = stream_test_open ();

	CerverHttpClientRequest *first = stream_test_send (test);
	CerverHttpClientRequest *second = stream_test_send (test);
	CerverHttpClientRequest *third = stream_test_send (test);

	// the first GOAWAY of a server that ends with care refuses nothing
	stream_test_goaway (test, HTTP2_STREAM_ID_MAX, HTTP2_ERROR_NO_ERROR);
	test_check_unsigned_eq (http_client_session_room (test->session), 0, NULL);
	test_check_null_ptr (http_client_session_take (test->session));

	// the last id that it has was processed, the ones after it were not
	stream_test_goaway (test, 3, HTTP2_ERROR_NO_ERROR);
	stream_test_ended (test, third, HTTP_CLIENT_STREAM_END_UNPROCESSED, CERVER_HTTP_CLIENT_ERROR_NONE);

	stream_test_status (test, 1, STREAM_TEST_STATUS_OK, true);
	stream_test_done (test, first);

	stream_test_goaway (test, 1, HTTP2_ERROR_INTERNAL_ERROR);
	stream_test_ended (test, second, HTTP_CLIENT_STREAM_END_REFUSED, CERVER_HTTP_CLIENT_ERROR_NONE);

	// what was given up is not taken back
	stream_test_goaway (test, 3, HTTP2_ERROR_NO_ERROR);
	stream_test_failed (test, HTTP2_ERROR_PROTOCOL_ERROR);

	// one that its server started to answer is not sent again
	test = stream_test_open ();
	first = stream_test_send (test);
	stream_test_status (test, 1, "103", false);
	stream_test_goaway (test, 0, HTTP2_ERROR_NO_ERROR);
	stream_test_ended (test, first, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_RECEIVE);

	stream_test_delete (test);

}

static void test_stream_reset (void) {

	StreamTest *test = stream_test_open ();

	CerverHttpClientRequest *refused = stream_test_send (test);
	CerverHttpClientRequest *answered = stream_test_send (test);
	CerverHttpClientRequest *cancelled = stream_test_send (test);

	stream_test_word (test, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_REFUSED_STREAM);
	stream_test_ended (test, refused, HTTP_CLIENT_STREAM_END_REFUSED, CERVER_HTTP_CLIENT_ERROR_NONE);

	stream_test_status (test, 3, "103", false);
	stream_test_word (test, HTTP2_FRAME_TYPE_RST_STREAM, 3, HTTP2_ERROR_REFUSED_STREAM);
	stream_test_ended (test, answered, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_RECEIVE);

	stream_test_word (test, HTTP2_FRAME_TYPE_RST_STREAM, 5, HTTP2_ERROR_CANCEL);
	stream_test_ended (test, cancelled, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_RECEIVE);

	stream_test_delete (test);

}

// only what never went out can be sent again when a connection ends
static void test_stream_closed (void) {

	StreamTest *test = stream_test_open ();

	CerverHttpClientRequest *delivered = stream_test_add (test);

	// the backend took its bytes and sent one of them; the next one is written while the rest goes out
	(void) stream_test_read (test, 1);
	CerverHttpClientRequest *waiting = stream_test_add (test);
	(void) stream_test_read (test, 1);

	http_client_session_closed (test->session, 0);

	stream_test_ended (test, delivered, HTTP_CLIENT_STREAM_END_FAILED, CERVER_HTTP_CLIENT_ERROR_RECEIVE);
	stream_test_ended (test, waiting, HTTP_CLIENT_STREAM_END_UNPROCESSED, CERVER_HTTP_CLIENT_ERROR_NONE);

	stream_test_delete (test);

}

static void test_stream_cancel (void) {

	StreamTest *test = stream_test_open ();

	CerverHttpClientRequest *request = stream_test_send (test);
	test_check (!http_client_session_cancel (test->session, request), "nothing arrived since the request");
	cerver_http_client_request_delete (request);

	stream_test_flush (test);
	test_check_unsigned_eq (test->last_code, HTTP2_ERROR_CANCEL, NULL);

	// its response was on its way
	stream_test_status (test, 1, STREAM_TEST_STATUS_OK, false);
	stream_test_data (test, 1, "data", true);
	test_check (!test->session->failed, "a late response ended its session");
	stream_test_window (test);

	CerverHttpClientRequest *other = stream_test_send (test);
	stream_test_status (test, 3, "103", false);
	test_check (http_client_session_cancel (test->session, other), "its server answered");
	cerver_http_client_request_delete (other);

	stream_test_delete (test);

}

#pragma endregion

#pragma region server errors

typedef void (*StreamTestAttack) (StreamTest *test);

static void stream_attack_push (StreamTest *test) {

	stream_test_word (test, HTTP2_FRAME_TYPE_PUSH_PROMISE, 1, 2);

}

static void stream_attack_enable_push (StreamTest *test) {

	stream_test_setting (test, HTTP2_SETTING_ENABLE_PUSH, 1);

}

static void stream_attack_even (StreamTest *test) { stream_test_status (test, 2, STREAM_TEST_STATUS_OK, true); }

static void stream_attack_idle (StreamTest *test) { stream_test_status (test, 3, STREAM_TEST_STATUS_OK, true); }

static void stream_attack_idle_data (StreamTest *test) { stream_test_data (test, 3, "data", true); }

static void stream_attack_idle_reset (StreamTest *test) {

	stream_test_word (test, HTTP2_FRAME_TYPE_RST_STREAM, 3, HTTP2_ERROR_CANCEL);

}

static void stream_attack_undelivered (StreamTest *test) {

	(void) stream_test_add (test);
	stream_test_status (test, 3, STREAM_TEST_STATUS_OK, true);

}

static void stream_attack_between (StreamTest *test) {

	stream_test_frame (test, HTTP2_FRAME_TYPE_HEADERS, 0, 1, NULL, 0);
	stream_test_data (test, 1, "data", true);

}

static void stream_attack_continuation (StreamTest *test) {

	stream_test_frame (test, HTTP2_FRAME_TYPE_CONTINUATION, HTTP2_FRAME_FLAG_END_HEADERS, 1, NULL, 0);

}

static void stream_attack_window (StreamTest *test) {

	stream_test_word (test, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_MAX_SIZE);

}

static void stream_attack_window_size (StreamTest *test) {

	stream_test_setting (test, HTTP2_SETTING_INITIAL_WINDOW_SIZE, HTTP2_WINDOW_MAX_SIZE + 1U);

}

static void stream_attack_table (StreamTest *test) {

	const u8 index = 0xFF;
	stream_test_frame (test, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS, 1, &index, sizeof (index));

}

static void stream_attack_late_data (StreamTest *test) {

	CerverHttpClientRequest *request = stream_test_send (test);
	stream_test_status (test, 3, STREAM_TEST_STATUS_OK, true);
	stream_test_done (test, request);

	stream_test_data (test, 3, "data", false);

}

static void stream_attack_continuations (StreamTest *test) {

	static const u8 bytes[STREAM_TEST_LIMIT + STREAM_TEST_LIMIT] = { 0 };

	stream_test_frame (test, HTTP2_FRAME_TYPE_HEADERS, 0, 1, NULL, 0);

	for (unsigned int idx = 0; idx < STREAM_TEST_MANY; idx++) {
		stream_test_frame (test, HTTP2_FRAME_TYPE_CONTINUATION, 0, 1, bytes, sizeof (bytes));
	}

}

static void stream_attack_pings (StreamTest *test) {

	static const u8 payload[HTTP2_FRAME_PING_SIZE] = { 0 };

	for (unsigned int idx = 0; idx < STREAM_TEST_MANY; idx++) {
		stream_test_frame (test, HTTP2_FRAME_TYPE_PING, 0, 0, payload, HTTP2_FRAME_PING_SIZE);
	}

}

// its server has the answers and does not read them
static void stream_attack_unread (StreamTest *test) {

	static const u8 payload[HTTP2_FRAME_PING_SIZE] = { 0 };

	for (unsigned int idx = 0; idx < HTTP2_ABUSE_MAX_PENDING_ANSWERS; idx++) {
		stream_test_frame (test, HTTP2_FRAME_TYPE_PING, 0, 0, payload, HTTP2_FRAME_PING_SIZE);
	}

	size_t length = 0;
	(void) http_client_session_output (test->session, &length);
	http_client_session_delivered (test->session);
	test_check (!test->session->failed, "its server did not have the chance to read");

	stream_test_frame (test, HTTP2_FRAME_TYPE_PING, 0, 0, payload, HTTP2_FRAME_PING_SIZE);

}

static void stream_attack_block (StreamTest *test) {

	static const u8 bytes[STREAM_TEST_PIECE_SIZE] = { 0 };

	stream_test_frame (test, HTTP2_FRAME_TYPE_HEADERS, 0, 1, NULL, 0);

	for (size_t sent = 0; sent <= HTTP_CLIENT_SESSION_BLOCK_SIZE; sent += sizeof (bytes)) {
		stream_test_frame (test, HTTP2_FRAME_TYPE_CONTINUATION, 0, 1, bytes, sizeof (bytes));
	}

}

static void stream_attack_settings (StreamTest *test) {

	for (unsigned int idx = 0; idx < STREAM_TEST_MANY; idx++) {
		stream_test_frame (test, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, NULL, 0);
	}

}

static void stream_attack_informational (StreamTest *test) {

	for (unsigned int idx = 0; idx < STREAM_TEST_MANY; idx++) stream_test_status (test, 1, "103", false);

}

static void stream_attack_empty (StreamTest *test) {

	stream_test_status (test, 1, STREAM_TEST_STATUS_OK, false);

	for (unsigned int idx = 0; idx < STREAM_TEST_MANY; idx++) stream_test_data (test, 1, "", false);

}

static void stream_attack_resets (StreamTest *test) {

	for (unsigned int idx = 0; idx < STREAM_TEST_MANY; idx++) {
		stream_test_word (test, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	}

}

static void stream_attack_updates (StreamTest *test) {

	for (unsigned int idx = 0; idx < STREAM_TEST_MANY; idx++) {
		stream_test_word (test, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 1);
	}

}

// its server does not read, and sends enough to look alive: what waits for it does not grow
static void test_stream_unread_requests (void) {

	StreamTest *test = stream_test_open ();

	// the backend has bytes that do not go out
	CerverHttpClientRequest *stuck = stream_test_add (test);
	size_t length = 0;
	(void) http_client_session_output (test->session, &length);
	http_client_session_delivered (test->session);

	unsigned int added = 0;
	while (http_client_session_room (test->session) && (added < (STREAM_TEST_MANY * 10))) {
		CerverHttpClientRequest *request = stream_test_add (test);
		(void) http_client_session_cancel (test->session, request);
		cerver_http_client_request_delete (request);
		added += 1;
	}

	test_check (!http_client_session_room (test->session), "a server that does not read gets requests");
	test_check (test->session->waiting.length < (HTTP_CLIENT_SESSION_OUTPUT_LIMIT * 2), "what waits grew");
	test_check_null_ptr (http_client_session_take (test->session));

	(void) http_client_session_cancel (test->session, stuck);
	cerver_http_client_request_delete (stuck);

	stream_test_delete (test);

}

static void test_stream_attacks (void) {

	static const struct { StreamTestAttack attack; Http2Error error; } attacks[] = {
		{ stream_attack_push, HTTP2_ERROR_PROTOCOL_ERROR },
		{ stream_attack_enable_push, HTTP2_ERROR_PROTOCOL_ERROR },
		{ stream_attack_even, HTTP2_ERROR_PROTOCOL_ERROR },
		{ stream_attack_idle, HTTP2_ERROR_PROTOCOL_ERROR },
		{ stream_attack_idle_data, HTTP2_ERROR_PROTOCOL_ERROR },
		{ stream_attack_idle_reset, HTTP2_ERROR_PROTOCOL_ERROR },
		{ stream_attack_undelivered, HTTP2_ERROR_PROTOCOL_ERROR },
		{ stream_attack_between, HTTP2_ERROR_PROTOCOL_ERROR },
		{ stream_attack_continuation, HTTP2_ERROR_PROTOCOL_ERROR },
		{ stream_attack_window, HTTP2_ERROR_FLOW_CONTROL_ERROR },
		{ stream_attack_window_size, HTTP2_ERROR_FLOW_CONTROL_ERROR },
		{ stream_attack_table, HTTP2_ERROR_COMPRESSION_ERROR },
		{ stream_attack_late_data, HTTP2_ERROR_STREAM_CLOSED },
		{ stream_attack_continuations, HTTP2_ERROR_ENHANCE_YOUR_CALM },
		{ stream_attack_pings, HTTP2_ERROR_ENHANCE_YOUR_CALM },
		{ stream_attack_unread, HTTP2_ERROR_ENHANCE_YOUR_CALM },
		{ stream_attack_block, HTTP2_ERROR_ENHANCE_YOUR_CALM },
		{ stream_attack_settings, HTTP2_ERROR_ENHANCE_YOUR_CALM },
		{ stream_attack_informational, HTTP2_ERROR_ENHANCE_YOUR_CALM },
		{ stream_attack_empty, HTTP2_ERROR_ENHANCE_YOUR_CALM },
		{ stream_attack_resets, HTTP2_ERROR_ENHANCE_YOUR_CALM },
		{ stream_attack_updates, HTTP2_ERROR_ENHANCE_YOUR_CALM }
	};

	for (size_t idx = 0; idx < (sizeof (attacks) / sizeof (attacks[0])); idx++) {
		StreamTest *test = stream_test_open ();

		(void) stream_test_send (test);
		attacks[idx].attack (test);

		stream_test_failed (test, attacks[idx].error);
	}

	// a server that does not speak HTTP/2, and one whose first frame is not its SETTINGS
	StreamTest *test = stream_test_new ();
	const char *answer = "HTTP/1.1 400 Bad Request\r\n\r\n";
	http_client_session_received (test->session, (const u8 *) answer, strlen (answer), 0);
	test_check (test->session->failed, "a response of HTTP/1.1 was taken");
	stream_test_delete (test);

	test = stream_test_new ();
	stream_test_word (test, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 1);
	stream_test_failed (test, HTTP2_ERROR_PROTOCOL_ERROR);

}

// what good servers do in every response is never an attack
static void test_stream_not_attacks (void) {

	StreamTest *test = stream_test_open ();

	for (unsigned int idx = 0; idx < STREAM_TEST_MANY; idx++) {
		CerverHttpClientRequest *request = stream_test_send (test);
		const u32 id = test->last_stream;

		stream_test_status (test, id, "103", false);
		stream_test_status (test, id, STREAM_TEST_STATUS_OK, false);
		stream_test_data (test, id, "", true);
		stream_test_word (test, HTTP2_FRAME_TYPE_RST_STREAM, id, HTTP2_ERROR_NO_ERROR);

		stream_test_done (test, request);
	}

	test_check (!test->session->failed, "a good server was cut");

	// each request is cancelled, and its whole response arrives later
	for (unsigned int idx = 0; idx < STREAM_TEST_CANCELLED; idx++) {
		CerverHttpClientRequest *request = stream_test_send (test);

		(void) http_client_session_cancel (test->session, request);
		cerver_http_client_request_delete (request);
		stream_test_flush (test);

		stream_test_status (test, test->last_stream, STREAM_TEST_STATUS_OK, false);
		stream_test_data (test, test->last_stream, (idx % 2) ? "a late body" : "", true);
	}

	test_check (!test->session->failed, "a late server was cut");
	test_check_unsigned_eq (test->session->streams.count, 0, NULL);
	stream_test_window (test);

	stream_test_delete (test);

}

#pragma endregion

void http_tests_client_stream (void) {

	(void) printf ("\nTesting the HTTP/2 of the HTTP client...\n");

	test_run (test_stream_request);
	test_run (test_stream_room);
	test_run (test_stream_not_encodable);
	test_run (test_stream_body);
	test_run (test_stream_bodies);
	test_run (test_stream_windows);
	test_run (test_stream_malformed);
	test_run (test_stream_malformed_at_once);
	test_run (test_stream_large_head);
	test_run (test_stream_table_grows);
	test_run (test_stream_without_body);
	test_run (test_stream_goaway);
	test_run (test_stream_reset);
	test_run (test_stream_closed);
	test_run (test_stream_cancel);
	test_run (test_stream_unread_requests);
	test_run (test_stream_attacks);
	test_run (test_stream_not_attacks);

	(void) printf ("Done!\n");

}
