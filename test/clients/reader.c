#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/http/clients/reader.h"
#include <cerver/http/headers/fields.h>

#include "../test.h"
#include "clients.h"

// what the sink of a test keeps of a response
#define READER_TEST_BODY_SIZE				(1 << 10)
#define READER_TEST_VALUE_SIZE				(1 << 7)

// the size of the pieces of a response that is fed in parts
#define READER_TEST_WHOLE					0
#define READER_TEST_BYTE					1
#define READER_TEST_PIECE					7

// the bytes of each piece of a header without an end
#define READER_TEST_ENDLESS_PIECE			(1 << 10)

#pragma region sink

// what a sink of a test got
typedef struct ReaderTestResponse {

	unsigned int heads;
	unsigned int interims;
	unsigned int ends;

	// the status of the last head, and how many headers it had
	unsigned int status;
	unsigned int n_headers;

	// the value of the content-type of the last head
	char content_type[READER_TEST_VALUE_SIZE];

	char body[READER_TEST_BODY_SIZE];
	size_t body_length;

	// the times that the trailers came, how many they were, and the value of their checksum
	unsigned int trailers;
	unsigned int n_trailers;
	char checksum[READER_TEST_VALUE_SIZE];

	// the calls that stop the response
	bool stop_head;
	bool stop_data;
	bool stop_trailers;
	bool stop_end;

} ReaderTestResponse;

static const char reader_test_content_type[] = { "content-type" };

static int reader_test_on_head (
	void *data, const unsigned int status, const HttpHeaders *headers, const bool interim
) {

	ReaderTestResponse *response = (ReaderTestResponse *) data;

	response->heads += 1;
	if (interim) response->interims += 1;

	response->status = status;

	response->n_headers = 0;
	while (http_headers_get (headers, response->n_headers)) response->n_headers += 1;

	response->content_type[0] = '\0';

	const HttpHeaderField *field = http_headers_find_with_name (
		headers, reader_test_content_type, sizeof (reader_test_content_type) - 1, 0
	);

	if (field) {
		size_t length = 0;
		const char *value = http_headers_field_value (headers, field, &length);

		test_check_true (length < READER_TEST_VALUE_SIZE);
		(void) memcpy (response->content_type, value, length);
		response->content_type[length] = '\0';
	}

	return response->stop_head ? 1 : 0;

}

static int reader_test_on_data (void *data, const u8 *bytes, const size_t length) {

	ReaderTestResponse *response = (ReaderTestResponse *) data;

	test_check_true ((response->body_length + length) < READER_TEST_BODY_SIZE);

	(void) memcpy (response->body + response->body_length, bytes, length);
	response->body_length += length;
	response->body[response->body_length] = '\0';

	return response->stop_data ? 1 : 0;

}

static const char reader_test_checksum[] = { "x-checksum" };

// the trailers come once, after the data and before the end
static int reader_test_on_trailers (void *data, const HttpHeaders *trailers) {

	ReaderTestResponse *response = (ReaderTestResponse *) data;

	test_check_unsigned_eq (response->ends, 0, NULL);

	response->trailers += 1;

	response->n_trailers = 0;
	while (http_headers_get (trailers, response->n_trailers)) response->n_trailers += 1;

	const HttpHeaderField *field = http_headers_find_with_name (
		trailers, reader_test_checksum, sizeof (reader_test_checksum) - 1, 0
	);

	if (field) {
		size_t length = 0;
		const char *value = http_headers_field_value (trailers, field, &length);

		test_check_true (length < READER_TEST_VALUE_SIZE);
		(void) memcpy (response->checksum, value, length);
		response->checksum[length] = '\0';
	}

	return response->stop_trailers ? 1 : 0;

}

static int reader_test_on_end (void *data) {

	ReaderTestResponse *response = (ReaderTestResponse *) data;

	response->ends += 1;

	return response->stop_end ? 1 : 0;

}

static HttpRequestClientReader *reader_test_create (ReaderTestResponse *response, const bool head) {

	const HttpRequestClientSink sink = {
		response, reader_test_on_head, reader_test_on_data, reader_test_on_trailers, reader_test_on_end
	};

	HttpRequestClientReader *reader = http_request_client_reader_create (&sink, head);
	test_check_ptr (reader);

	return reader;

}

// feeds the bytes of a response in pieces of a size, all at once for READER_TEST_WHOLE; returns the first error
static HttpRequestClientReaderError reader_test_feed (
	HttpRequestClientReader *reader, const char *bytes, const size_t piece
) {

	const size_t length = strlen (bytes);
	const size_t step = piece ? piece : length;

	HttpRequestClientReaderError error = HTTP_REQUEST_CLIENT_READER_ERROR_NONE;
	for (size_t offset = 0; (error == HTTP_REQUEST_CLIENT_READER_ERROR_NONE) && (offset < length); offset += step) {
		const size_t left = length - offset;

		error = http_request_client_reader_feed (reader, bytes + offset, (left < step) ? left : step);
	}

	return error;

}

#pragma endregion

#pragma region response

static const char reader_test_response_length[] = {
	"HTTP/1.1 200 OK\r\n"
	"Content-Type: application/json\r\n"
	"Content-Length: 13\r\n"
	"Server: cerver\r\n"
	"\r\n"
	"{\"oki\":\"doki\"}"
};

static const char reader_test_response_length_body[] = { "{\"oki\":\"doki\"" };

// a response with a length, whole and in pieces: one head, its body, one end
static void reader_test_response_length_with_piece (const size_t piece) {

	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	HttpRequestClientReader *reader = reader_test_create (&response, false);

	test_check_false (http_request_client_reader_has_head (reader));
	test_check_false (http_request_client_reader_is_complete (reader));

	// the last byte is past the length of the response: it is fed without it
	char bytes[sizeof (reader_test_response_length)];
	(void) memcpy (bytes, reader_test_response_length, sizeof (reader_test_response_length));
	bytes[sizeof (reader_test_response_length) - 2] = '\0';

	test_check_unsigned_eq (reader_test_feed (reader, bytes, piece), HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL);

	test_check_true (http_request_client_reader_has_head (reader));
	test_check_true (http_request_client_reader_is_complete (reader));

	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_unsigned_eq (response.interims, 0, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_unsigned_eq (response.n_headers, 3, NULL);
	test_check_str_eq (response.content_type, "application/json", NULL);
	test_check_str_eq (response.body, reader_test_response_length_body, NULL);

	test_check_unsigned_eq (http_request_client_reader_finish (reader), HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);

	http_request_client_reader_delete (reader);

}

static void test_reader_response_length (void) {

	reader_test_response_length_with_piece (READER_TEST_WHOLE);
	reader_test_response_length_with_piece (READER_TEST_BYTE);
	reader_test_response_length_with_piece (READER_TEST_PIECE);

}

// the bytes after the end of a response are not of it, in the same piece or in another one
static void test_reader_response_rest (void) {

	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	// the whole text has one byte more than its length
	HttpRequestClientReader *reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_length, READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.ends, 1, NULL);
	http_request_client_reader_delete (reader);

	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_length, READER_TEST_BYTE),
		HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.ends, 1, NULL);

	// the error stays
	test_check_unsigned_eq (
		http_request_client_reader_feed (reader, "0", 1), HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (http_request_client_reader_finish (reader), HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL);
	http_request_client_reader_delete (reader);

}

static const char reader_test_response_chunked[] = {
	"HTTP/1.1 200 OK\r\n"
	"Content-Type: text/plain\r\n"
	"Transfer-Encoding: chunked\r\n"
	"\r\n"
	"5\r\nhello\r\n"
	"1\r\n \r\n"
	"6\r\ncerver\r\n"
	"0\r\n\r\n"
};

// a response in chunks: its data without them
static void reader_test_response_chunked_with_piece (const size_t piece) {

	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	HttpRequestClientReader *reader = reader_test_create (&response, false);

	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_chunked, piece), HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);

	test_check_true (http_request_client_reader_is_complete (reader));
	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);
	test_check_str_eq (response.content_type, "text/plain", NULL);
	test_check_str_eq (response.body, "hello cerver", NULL);

	http_request_client_reader_delete (reader);

}

static void test_reader_response_chunked (void) {

	reader_test_response_chunked_with_piece (READER_TEST_WHOLE);
	reader_test_response_chunked_with_piece (READER_TEST_BYTE);
	reader_test_response_chunked_with_piece (READER_TEST_PIECE);

}

// a header without an end fails before it takes more memory than the headers of a response, in its name, in its value
// and in the trailers
static void reader_test_response_endless_with_start (const char *start) {

	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	HttpRequestClientReader *reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, start, READER_TEST_WHOLE), HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);

	char letters[READER_TEST_ENDLESS_PIECE];
	(void) memset (letters, 'a', sizeof (letters));

	HttpRequestClientReaderError error = HTTP_REQUEST_CLIENT_READER_ERROR_NONE;
	size_t fed = 0;
	while ((error == HTTP_REQUEST_CLIENT_READER_ERROR_NONE) && (fed < (HTTP_HEADERS_LENGTH_DEFAULT * 2))) {
		error = http_request_client_reader_feed (reader, letters, sizeof (letters));
		fed += sizeof (letters);
	}

	test_check_unsigned_eq (error, HTTP_REQUEST_CLIENT_READER_ERROR_MEMORY, start);
	test_check (fed <= (HTTP_HEADERS_LENGTH_DEFAULT + sizeof (letters)), "the header took more bytes than the limit");
	test_check_unsigned_eq (response.ends, 0, NULL);

	http_request_client_reader_delete (reader);

}

static void test_reader_response_endless (void) {

	reader_test_response_endless_with_start ("HTTP/1.1 200 OK\r\nX-");
	reader_test_response_endless_with_start ("HTTP/1.1 200 OK\r\nX-Endless: ");
	reader_test_response_endless_with_start (
		"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nX-Endless: "
	);

}

static const char reader_test_response_interim[] = {
	"HTTP/1.1 100 Continue\r\n"
	"\r\n"
	"HTTP/1.1 201 Created\r\n"
	"Content-Length: 2\r\n"
	"\r\n"
	"ok"
};

static const char reader_test_response_trailers[] = {
	"HTTP/1.1 200 OK\r\n"
	"Trailer: X-Checksum\r\n"
	"Transfer-Encoding: chunked\r\n"
	"\r\n"
	"5\r\nhello\r\n"
	"0\r\n"
	"X-Checksum: 5d41402a\r\n"
	"X-Count: 1\r\n"
	"\r\n"
};

// the headers after the last chunk are the trailers of the response: they are not the ones of its head
static void reader_test_response_trailers_with_piece (const size_t piece) {

	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	HttpRequestClientReader *reader = reader_test_create (&response, false);

	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_trailers, piece), HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);

	test_check_true (http_request_client_reader_is_complete (reader));
	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_unsigned_eq (response.n_headers, 2, NULL);
	test_check_str_eq (response.body, "hello", NULL);
	test_check_unsigned_eq (response.trailers, 1, NULL);
	test_check_unsigned_eq (response.n_trailers, 2, NULL);
	test_check_str_eq (response.checksum, "5d41402a", NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);

	http_request_client_reader_delete (reader);

}

static void test_reader_response_trailers (void) {

	reader_test_response_trailers_with_piece (READER_TEST_WHOLE);
	reader_test_response_trailers_with_piece (READER_TEST_BYTE);
	reader_test_response_trailers_with_piece (READER_TEST_PIECE);

	// a response without trailers has none
	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	HttpRequestClientReader *reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_chunked, READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);
	test_check_unsigned_eq (response.trailers, 0, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);
	http_request_client_reader_delete (reader);

	// a sink that stops at the trailers: the response does not end
	(void) memset (&response, 0, sizeof (ReaderTestResponse));
	response.stop_trailers = true;

	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_trailers, READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_SINK, NULL
	);
	test_check_unsigned_eq (response.trailers, 1, NULL);
	test_check_unsigned_eq (response.ends, 0, NULL);
	test_check_false (http_request_client_reader_is_complete (reader));
	http_request_client_reader_delete (reader);

}

// an interim response is a head that another one follows
static void reader_test_response_interim_with_piece (const size_t piece) {

	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	HttpRequestClientReader *reader = reader_test_create (&response, false);

	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_interim, piece), HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);

	test_check_true (http_request_client_reader_is_complete (reader));
	test_check_unsigned_eq (response.heads, 2, NULL);
	test_check_unsigned_eq (response.interims, 1, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);
	test_check_unsigned_eq (response.status, 201, NULL);
	test_check_unsigned_eq (response.n_headers, 1, NULL);
	test_check_str_eq (response.body, "ok", NULL);

	http_request_client_reader_delete (reader);

}

static void test_reader_response_interim (void) {

	reader_test_response_interim_with_piece (READER_TEST_WHOLE);
	reader_test_response_interim_with_piece (READER_TEST_BYTE);

	// only the interim one: the response has no head yet
	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	HttpRequestClientReader *reader = reader_test_create (&response, false);

	test_check_unsigned_eq (
		reader_test_feed (reader, "HTTP/1.1 100 Continue\r\n\r\n", READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_false (http_request_client_reader_has_head (reader));
	test_check_false (http_request_client_reader_is_complete (reader));

	test_check_unsigned_eq (http_request_client_reader_finish (reader), HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL);

	http_request_client_reader_delete (reader);

	// an interim one with a length or chunks has no body: the bytes after its head are the next response
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	reader = reader_test_create (&response, false);

	test_check_unsigned_eq (
		reader_test_feed (
			reader,
			"HTTP/1.1 150 Interim\r\nContent-Length: 5\r\n\r\n"
			"HTTP/1.1 199 Interim\r\nTransfer-Encoding: chunked\r\n\r\n"
			"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok",
			READER_TEST_WHOLE
		),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (response.interims, 2, NULL);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_str_eq (response.body, "ok", NULL);
	test_check_true (http_request_client_reader_is_complete (reader));

	http_request_client_reader_delete (reader);

}

// the responses without a body: the one of a HEAD request, a 204 and a 304
static void test_reader_response_no_body (void) {

	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	// the headers of the response of a HEAD describe a body that does not come
	HttpRequestClientReader *reader = reader_test_create (&response, true);
	test_check_unsigned_eq (
		reader_test_feed (reader, "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\n\r\n", READER_TEST_BYTE),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);
	test_check_true (http_request_client_reader_is_complete (reader));
	test_check_unsigned_eq (response.ends, 1, NULL);
	test_check_unsigned_eq (response.body_length, 0, NULL);
	http_request_client_reader_delete (reader);

	// the same response of a GET waits for its body
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\n\r\n", READER_TEST_BYTE),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);
	test_check_true (http_request_client_reader_has_head (reader));
	test_check_false (http_request_client_reader_is_complete (reader));
	test_check_unsigned_eq (http_request_client_reader_finish (reader), HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL);
	http_request_client_reader_delete (reader);

	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, "HTTP/1.1 204 No Content\r\n\r\n", READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);
	test_check_true (http_request_client_reader_is_complete (reader));
	test_check_unsigned_eq (response.status, 204, NULL);
	http_request_client_reader_delete (reader);

	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, "HTTP/1.1 304 Not Modified\r\nETag: \"1\"\r\n\r\n", READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);
	test_check_true (http_request_client_reader_is_complete (reader));
	test_check_unsigned_eq (response.status, 304, NULL);
	test_check_unsigned_eq (response.n_headers, 1, NULL);
	http_request_client_reader_delete (reader);

}

// a body without a length ends when the response has no more bytes
static void test_reader_response_until_end (void) {

	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	HttpRequestClientReader *reader = reader_test_create (&response, false);

	test_check_unsigned_eq (
		reader_test_feed (reader, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nsome bytes", READER_TEST_PIECE),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);

	test_check_false (http_request_client_reader_is_complete (reader));
	test_check_str_eq (response.body, "some bytes", NULL);

	test_check_unsigned_eq (http_request_client_reader_finish (reader), HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL);
	test_check_true (http_request_client_reader_is_complete (reader));
	test_check_unsigned_eq (response.ends, 1, NULL);

	http_request_client_reader_delete (reader);

}

// what is not a response of a request
static void test_reader_response_errors (void) {

	ReaderTestResponse response;
	(void) memset (&response, 0, sizeof (ReaderTestResponse));

	HttpRequestClientReader *reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, "GET / HTTP/1.1\r\n\r\n", READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.heads, 0, NULL);
	http_request_client_reader_delete (reader);

	// the client never asks for a protocol switch
	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (
			reader, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n", READER_TEST_WHOLE
		),
		HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.heads, 0, NULL);
	http_request_client_reader_delete (reader);

	// a status below 100 is not an interim one, its body never goes to the sink without a head
	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, "HTTP/1.1 002 OK\r\nContent-Length: 4\r\n\r\nbody", READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.heads, 0, NULL);
	http_request_client_reader_delete (reader);

	// cut inside its head
	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, "HTTP/1.1 200 OK\r\nContent-Le", READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);
	test_check_unsigned_eq (http_request_client_reader_finish (reader), HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL);
	http_request_client_reader_delete (reader);

	// nothing at all
	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		http_request_client_reader_feed (reader, NULL, 0), HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);
	test_check_unsigned_eq (http_request_client_reader_finish (reader), HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE, NULL);
	http_request_client_reader_delete (reader);

	test_check_null_ptr (http_request_client_reader_create (NULL, false));
	test_check_unsigned_eq (
		http_request_client_reader_feed (NULL, "0", 1), HTTP_REQUEST_CLIENT_READER_ERROR_STATE, NULL
	);
	test_check_unsigned_eq (http_request_client_reader_finish (NULL), HTTP_REQUEST_CLIENT_READER_ERROR_STATE, NULL);
	test_check_false (http_request_client_reader_is_complete (NULL));
	test_check_false (http_request_client_reader_has_head (NULL));
	http_request_client_reader_delete (NULL);

}

// a sink that stops the response in each of its calls
static void test_reader_response_sink (void) {

	ReaderTestResponse response;

	(void) memset (&response, 0, sizeof (ReaderTestResponse));
	response.stop_head = true;

	HttpRequestClientReader *reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_chunked, READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_SINK, NULL
	);
	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_unsigned_eq (response.body_length, 0, NULL);
	test_check_false (http_request_client_reader_has_head (reader));
	test_check_unsigned_eq (http_request_client_reader_finish (reader), HTTP_REQUEST_CLIENT_READER_ERROR_SINK, NULL);
	http_request_client_reader_delete (reader);

	(void) memset (&response, 0, sizeof (ReaderTestResponse));
	response.stop_data = true;

	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_chunked, READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_SINK, NULL
	);
	test_check_str_eq (response.body, "hello", NULL);
	test_check_unsigned_eq (response.ends, 0, NULL);
	http_request_client_reader_delete (reader);

	(void) memset (&response, 0, sizeof (ReaderTestResponse));
	response.stop_end = true;

	reader = reader_test_create (&response, false);
	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_chunked, READER_TEST_WHOLE),
		HTTP_REQUEST_CLIENT_READER_ERROR_SINK, NULL
	);
	test_check_unsigned_eq (response.ends, 1, NULL);
	http_request_client_reader_delete (reader);

	// a sink without calls takes everything
	const HttpRequestClientSink empty = { NULL, NULL, NULL, NULL, NULL };

	reader = http_request_client_reader_create (&empty, false);
	test_check_ptr (reader);
	test_check_unsigned_eq (
		reader_test_feed (reader, reader_test_response_chunked, READER_TEST_PIECE),
		HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);
	test_check_true (http_request_client_reader_is_complete (reader));
	http_request_client_reader_delete (reader);

}

#pragma endregion

void clients_tests_reader (void) {

	(void) printf ("Testing the reader of the clients...\n");

	test_run (test_reader_response_length);
	test_run (test_reader_response_rest);
	test_run (test_reader_response_chunked);
	test_run (test_reader_response_trailers);
	test_run (test_reader_response_endless);
	test_run (test_reader_response_interim);
	test_run (test_reader_response_no_body);
	test_run (test_reader_response_until_end);
	test_run (test_reader_response_errors);
	test_run (test_reader_response_sink);

	(void) printf ("Done!\n");

}
