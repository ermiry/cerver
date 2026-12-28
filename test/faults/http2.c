#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/connection/connection.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include "cerver/http/clients/reader.h"
#include "cerver/http/core/internal.h"
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/headers/fields.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/http2/http2.h>
#include "cerver/http/http2/request.h"
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>

#include "cerver/events/internal.h"
#include "cerver/http/http2/queue.h"

#include "../address.h"
#include "../test.h"
#include "../websockets/raw.h"
#include "faults.h"
#include "http2.h"
#include "sweep.h"

// the allocations of the parts of HTTP/2 that fail, with a fault injected in one of their calls

// the payload of a frame that arrives in two pieces: no other allocation of the parser has its size
#define FAULTS_HTTP2_PAYLOAD_SIZE			117
#define FAULTS_HTTP2_STREAM					1
#define FAULTS_HTTP2_FILL					'p'

// the dynamic table of the default size (hpack.c): its bytes are twice its size, and it has an entry of three
// size_t for each overhead that fits in it and one more
#define FAULTS_HTTP2_TABLE_BYTES			(HTTP2_HPACK_DEFAULT_TABLE_SIZE * 2)
#define FAULTS_HTTP2_ENTRY_SIZE				(3 * sizeof (size_t))
#define FAULTS_HTTP2_TABLE_ENTRIES			(((HTTP2_HPACK_DEFAULT_TABLE_SIZE / HTTP2_HPACK_ENTRY_OVERHEAD) + 1) * FAULTS_HTTP2_ENTRY_SIZE)

// the buffers of HPACK start with 2^10 bytes and double (hpack.c), the ones of the reader of the client with 2^9
// (reader.c): a value of 2^10 + 2^9 bytes grows each one to 2^11 in one realloc ()
#define FAULTS_HTTP2_HPACK_INITIAL			(1 << 10)
#define FAULTS_HTTP2_READER_INITIAL			(1 << 9)
#define FAULTS_HTTP2_GROWN					(1 << 11)
#define FAULTS_HTTP2_VALUE_SIZE				((1 << 10) + (1 << 9))

// the buffers of a request start with 2^6 bytes and double (request.c): a first cookie of 2^6 - 2 bytes fits in one
// with its '\0', and the separator of the next one grows it
#define FAULTS_HTTP2_REQUEST_INITIAL		(1 << 6)
#define FAULTS_HTTP2_REQUEST_GROWN			(1 << 7)
#define FAULTS_HTTP2_COOKIE_SIZE			(FAULTS_HTTP2_REQUEST_INITIAL - 2)

// the path of the requests without a connection (faults_http2_pseudo)
#define FAULTS_HTTP2_REQUEST_PATH			"/faults"

// its query: a request that lost it would be another one
#define FAULTS_HTTP2_REQUEST_QUERY			"first=1"
#define FAULTS_HTTP2_REQUEST_TARGET			FAULTS_HTTP2_REQUEST_PATH "?" FAULTS_HTTP2_REQUEST_QUERY

// the cerver of the requests without a connection, that never starts
#define FAULTS_HTTP2_REQUEST_CERVER			"faults-http2-request"

// the bytes of a block or of a response with the large value
#define FAULTS_HTTP2_BLOCK_SIZE				(1 << 12)

// a literal without indexing with a new name (RFC 7541 section 6.2.2), and the prefix of the length of a string
// without its Huffman bit
#define FAULTS_HTTP2_LITERAL				0x00
#define FAULTS_HTTP2_STRING_PREFIX			7

// a character that is longer in the Huffman code than as it is (12 bits), so the encoder writes the value raw
#define FAULTS_HTTP2_RAW_CHARACTER			'#'
#define FAULTS_HTTP2_VALUE_CHARACTER		'v'

// the cerver of a real connection, after the ports of the WebSockets of the faults
#define FAULTS_HTTP2_PORT					((1 << 14) + (1 << 10))
// the time that a loop has to take a connection before its first bytes
#define FAULTS_HTTP2_REGISTER_NANOSECONDS		200000000

#define FAULTS_HTTP2_LOOP_CLIENTS				2

#define FAULTS_HTTP2_THREADS				4

// the requests of a connection that the threads of the cerver run at once
#define FAULTS_HTTP2_RUNNING				(FAULTS_HTTP2_THREADS / 2)

#define FAULTS_HTTP2_TASKS_DIRECTORY		"/proc/self/task"

// the value of the header of the response of the real connection, raw (FAULTS_HTTP2_RAW_CHARACTER): the lists of
// headers of the response keep it in buffers of malloc (), and the block of the encoder, that has the status and the
// name before it, grows to 2^13 in one realloc () that nothing else of the path makes
#define FAULTS_HTTP2_RESPONSE_VALUE_SIZE	((1 << 12) - (1 << 3))
#define FAULTS_HTTP2_ENCODER_GROWN			(1 << 13)

// the bytes of a read of the client, and the milliseconds that it waits for the cerver
#define FAULTS_HTTP2_RECEIVE_SIZE			(1 << 14)
#define FAULTS_HTTP2_CLIENT_TIMEOUT			(test_milliseconds (1 << 13))
#define FAULTS_HTTP2_MILLISECONDS			1000.0

#define FAULTS_HTTP2_CLIENT_STREAM			1
#define FAULTS_HTTP2_STATUS_BASE			10

static const char *faults_http2_route = { "faults" };
static const char *faults_http2_status_name = { ":status" };

static char faults_http2_response_value[FAULTS_HTTP2_RESPONSE_VALUE_SIZE + 1];

static const char *faults_http2_name = { "x-large" };
static const char *faults_http2_small_name = { "x-small" };
static const char *faults_http2_small_value = { "1" };

static const char *faults_http2_status_line = { "HTTP/1.1 200 OK\r\nX-Large: " };
static const char *faults_http2_response_end = { "\r\nContent-Length: 0\r\n\r\n" };

typedef struct FaultsHttp2Pseudo {

	const char *name;
	const char *value;

} FaultsHttp2Pseudo;

static const FaultsHttp2Pseudo faults_http2_pseudo[] = {
	{ ":method", "GET" }, { ":scheme", "http" }, { ":path", FAULTS_HTTP2_REQUEST_TARGET }, { ":authority", "localhost" }
};

#define FAULTS_HTTP2_N_PSEUDO				(sizeof (faults_http2_pseudo) / sizeof (faults_http2_pseudo[0]))

static Http2HpackField faults_http2_field (const char *name, const char *value, const size_t value_length) {

	Http2HpackField field;
	field.name = name;
	field.name_length = strlen (name);
	field.value = value;
	field.value_length = value_length;
	field.sensitive = false;

	return field;

}

static char *faults_http2_value (const char character) {

	char *value = (char *) malloc (FAULTS_HTTP2_VALUE_SIZE);
	test_check_ptr (value);
	(void) memset (value, character, FAULTS_HTTP2_VALUE_SIZE);

	return value;

}

// the call that was armed was the one that failed
static void faults_http2_check_triggered (const FaultsFunction function, const unsigned int before) {

	test_check_unsigned_eq (faults_triggered (function), before + 1, "the allocation did not fail");

}

#pragma region frame

static int faults_http2_on_frame (Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload) {

	(void) frame;
	(void) payload;

	unsigned int *frames = (unsigned int *) parser->data;
	*frames += 1;

	return 0;

}

// a frame whose payload arrives in two pieces must be copied: without memory for it, the parser stops with
// INTERNAL_ERROR and the bytes of the payload are not counted as parsed
static void faults_http2_frame_parser (void) {

	u8 bytes[HTTP2_FRAME_HEADER_SIZE + FAULTS_HTTP2_PAYLOAD_SIZE];
	const Http2Frame frame = { FAULTS_HTTP2_PAYLOAD_SIZE, HTTP2_FRAME_TYPE_DATA, 0, FAULTS_HTTP2_STREAM };
	http2_frame_header_write (bytes, &frame);
	(void) memset (bytes + HTTP2_FRAME_HEADER_SIZE, FAULTS_HTTP2_FILL, FAULTS_HTTP2_PAYLOAD_SIZE);

	const size_t first = HTTP2_FRAME_HEADER_SIZE + (FAULTS_HTTP2_PAYLOAD_SIZE / 2);
	const size_t rest = sizeof (bytes) - first;

	unsigned int frames = 0;
	Http2FrameParser parser;
	http2_frame_parser_init (&parser, faults_http2_on_frame, &frames, HTTP2_FRAME_DEFAULT_MAX_SIZE);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_HTTP2_PAYLOAD_SIZE);
	const size_t parsed = http2_frame_parser_execute (&parser, bytes, first);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (parsed, HTTP2_FRAME_HEADER_SIZE, "the bytes of the payload that were not kept were parsed");
	test_check_unsigned_eq (parser.error, HTTP2_ERROR_INTERNAL_ERROR, NULL);
	test_check_false (parser.error_of_stream);
	test_check_unsigned_eq (frames, 0, NULL);
	test_check_null_ptr (parser.payload);
	test_check_unsigned_eq (parser.payload_size, 0, NULL);

	// a parser that stopped takes nothing else
	test_check_unsigned_eq (http2_frame_parser_execute (&parser, bytes + first, rest), 0, NULL);
	http2_frame_parser_end (&parser);

	// with memory, the same pieces are one frame
	http2_frame_parser_init (&parser, faults_http2_on_frame, &frames, HTTP2_FRAME_DEFAULT_MAX_SIZE);
	test_check_unsigned_eq (http2_frame_parser_execute (&parser, bytes, first), first, NULL);
	test_check_unsigned_eq (http2_frame_parser_execute (&parser, bytes + first, rest), rest, NULL);
	test_check_unsigned_eq (frames, 1, NULL);
	test_check_unsigned_eq (parser.error, HTTP2_ERROR_NO_ERROR, NULL);
	http2_frame_parser_end (&parser);

}

#pragma endregion

#pragma region hpack

// creates a coder and deletes it
// returns true when it was created
typedef bool (*FaultsHttp2Creator) (void);

static bool faults_http2_decoder_created (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	const bool created = (decoder != NULL);

	http2_hpack_decoder_delete (decoder);

	return created;

}

static bool faults_http2_encoder_created (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	const bool created = (encoder != NULL);

	http2_hpack_encoder_delete (encoder);

	return created;

}

// a creation with a fault in the allocation of its size fails, and frees the allocation of the watched size
// that its path made before
static void faults_http2_create_failed (
	const FaultsHttp2Creator creator, const FaultsFunction function, const size_t size, const size_t watched
) {

	const unsigned int before = faults_triggered (function);

	faults_watch_start (watched);
	faults_arm (function, true, size);
	const bool created = creator ();
	faults_disarm (function);
	faults_watch_stop ();

	faults_http2_check_triggered (function, before);
	test_check_false (created);

	if (watched != FAULTS_ANY_SIZE) {
		test_check_unsigned_eq (faults_watch_allocated (), 1, NULL);
		test_check_unsigned_eq (faults_watch_alive (), 0, "the creation that failed leaked");
	}

}

// the coder itself, the bytes of its table and its entries
static void faults_http2_hpack_create (const FaultsHttp2Creator creator) {

	faults_http2_create_failed (creator, FAULTS_FUNCTION_CALLOC, FAULTS_ANY_SIZE, FAULTS_ANY_SIZE);
	faults_http2_create_failed (creator, FAULTS_FUNCTION_MALLOC, FAULTS_HTTP2_TABLE_BYTES, FAULTS_HTTP2_TABLE_ENTRIES);
	faults_http2_create_failed (creator, FAULTS_FUNCTION_CALLOC, FAULTS_HTTP2_TABLE_ENTRIES, FAULTS_HTTP2_TABLE_BYTES);

	test_check_true (creator ());

}

// a literal without indexing whose name and value are not in the Huffman code
static size_t faults_http2_literal (u8 *block, const char *value) {

	const size_t name_length = strlen (faults_http2_name);

	size_t size = 0;
	block[size] = FAULTS_HTTP2_LITERAL;
	size += 1;

	size += http2_hpack_integer_encode ((u32) name_length, FAULTS_HTTP2_STRING_PREFIX, 0, block + size);
	(void) memcpy (block + size, faults_http2_name, name_length);
	size += name_length;

	size += http2_hpack_integer_encode (FAULTS_HTTP2_VALUE_SIZE, FAULTS_HTTP2_STRING_PREFIX, 0, block + size);
	(void) memcpy (block + size, value, FAULTS_HTTP2_VALUE_SIZE);
	size += FAULTS_HTTP2_VALUE_SIZE;

	return size;

}

static int faults_http2_on_field (void *data, const Http2HpackField *field) {

	(void) field;

	unsigned int *fields = (unsigned int *) data;
	*fields += 1;

	return 0;

}

static void faults_http2_decode_failed (
	Http2HpackDecoder *decoder, const u8 *block, const size_t size, const size_t failed
) {

	unsigned int fields = 0;

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, failed);
	const Http2HpackError error = http2_hpack_decode (decoder, block, size, 0, faults_http2_on_field, &fields);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (error, HTTP2_HPACK_ERROR_MEMORY, NULL);
	test_check_unsigned_eq (fields, 0, NULL);

}

// the buffer where the decoder writes its literals is made and grown while a block is decoded:
// without memory the block fails with MEMORY, that does not keep the table of the connection
static void faults_http2_hpack_decode (void) {

	char *value = faults_http2_value (FAULTS_HTTP2_VALUE_CHARACTER);

	u8 block[FAULTS_HTTP2_BLOCK_SIZE];
	const size_t size = faults_http2_literal (block, value);

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	faults_watch_start (FAULTS_HTTP2_HPACK_INITIAL);
	faults_http2_decode_failed (decoder, block, size, FAULTS_HTTP2_HPACK_INITIAL);
	faults_http2_decode_failed (decoder, block, size, FAULTS_HTTP2_GROWN);
	faults_watch_stop ();

	http2_hpack_decoder_delete (decoder);
	test_check_unsigned_eq (faults_watch_allocated (), 1, NULL);
	test_check_unsigned_eq (faults_watch_alive (), 0, "the buffer of the decoder leaked");

	test_check_false (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_MEMORY));

	// with memory the same block is one field
	decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	unsigned int fields = 0;
	test_check_unsigned_eq (http2_hpack_decode (decoder, block, size, 0, faults_http2_on_field, &fields), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (fields, 1, NULL);

	http2_hpack_decoder_delete (decoder);
	free (value);

}

// an encoder whose block can not grow fails its field, and every later one: its table may not be the one of
// its peer anymore
static void faults_http2_encode_failed (const size_t failed, const Http2HpackField *field) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);

	faults_watch_start (FAULTS_HTTP2_HPACK_INITIAL);

	http2_hpack_encoder_begin (encoder);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, failed);
	const u8 result = http2_hpack_encoder_add (encoder, field);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (result, 1, NULL);

	size_t size = 0;
	test_check_null_ptr (http2_hpack_encoder_block (encoder, &size));
	test_check_unsigned_eq (size, 0, NULL);

	const Http2HpackField small = faults_http2_field (faults_http2_small_name, faults_http2_small_value, strlen (faults_http2_small_value));
	http2_hpack_encoder_begin (encoder);
	test_check_unsigned_eq (http2_hpack_encoder_add (encoder, &small), 1, "an encoder that failed encoded another block");

	faults_watch_stop ();

	http2_hpack_encoder_delete (encoder);
	test_check_unsigned_eq (faults_watch_alive (), 0, "the block of the encoder leaked");

}

static void faults_http2_hpack_encode (void) {

	char *value = faults_http2_value (FAULTS_HTTP2_RAW_CHARACTER);
	const Http2HpackField field = faults_http2_field (faults_http2_name, value, FAULTS_HTTP2_VALUE_SIZE);

	// the first bytes of the block, and the ones that the value needs
	faults_http2_encode_failed (FAULTS_HTTP2_HPACK_INITIAL, &field);
	faults_http2_encode_failed (FAULTS_HTTP2_GROWN, &field);

	// with memory the block has the value
	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);

	http2_hpack_encoder_begin (encoder);
	test_check_unsigned_eq (http2_hpack_encoder_add (encoder, &field), 0, NULL);

	size_t size = 0;
	test_check_ptr (http2_hpack_encoder_block (encoder, &size));
	test_check (size > FAULTS_HTTP2_VALUE_SIZE, "the block does not have the value");

	http2_hpack_encoder_delete (encoder);
	free (value);

}

#pragma endregion

#pragma region request

// the pseudo-headers of a request with all of them
static const FaultsHttp2Pseudo faults_http2_request_pseudo[] = {
	{ ":method", "CONNECT" }, { ":protocol", "websocket" }, { ":scheme", "https" }, { ":path", "/faults?first=1" },
	{ ":authority", "localhost" }
};

#define FAULTS_HTTP2_N_REQUEST_PSEUDO		(sizeof (faults_http2_request_pseudo) / sizeof (faults_http2_request_pseudo[0]))

// a request that makes every allocation: a header that is repeated grows, and a custom one creates its arena
static const FaultsHttp2Pseudo faults_http2_request_fields[] = {
	{ ":method", "POST" }, { ":scheme", "https" }, { ":path", "/faults?first=1" }, { ":authority", "localhost" },
	{ "accept", "text/html" }, { "accept", "text/plain" }, { "x-small", "1" },
	{ "cookie", "first=0123456789012345678901234567890123456789" }, { "cookie", "second=0123456789" }
};

#define FAULTS_HTTP2_N_REQUEST_FIELDS		(sizeof (faults_http2_request_fields) / sizeof (faults_http2_request_fields[0]))

static const char *faults_http2_cookie = { "cookie" };
static const char *faults_http2_accept = { "accept" };
static const char *faults_http2_accept_values = { "text/html, text/plain" };

// the functions that allocate
static const FaultsFunction faults_http2_allocators[] = {
	FAULTS_FUNCTION_MALLOC, FAULTS_FUNCTION_CALLOC, FAULTS_FUNCTION_REALLOC
};

#define FAULTS_HTTP2_N_ALLOCATORS			(sizeof (faults_http2_allocators) / sizeof (faults_http2_allocators[0]))

// a stream without a connection of HTTP/2: its receive and its request
typedef struct FaultsHttp2Stream {

	HttpReceive *receive;
	Http2Request request;

} FaultsHttp2Stream;

// what the receives of the streams take from their connection, that has no socket
static CerverReceive faults_http2_receive;

static void faults_http2_request_cerver_create (void) {

	Cerver *cerver = cerver_create_web (
		FAULTS_HTTP2_REQUEST_CERVER, FAULTS_HTTP2_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);
	test_check_unsigned_eq (http_cerver_init ((HttpCerver *) cerver->cerver_data), 0, NULL);

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);

	(void) memset (&faults_http2_receive, 0, sizeof (CerverReceive));
	faults_http2_receive.cerver = cerver;
	faults_http2_receive.socket = connection->socket;
	faults_http2_receive.connection = connection;

}

static void faults_http2_request_cerver_delete (void) {

	connection_delete (faults_http2_receive.connection);

	test_check_unsigned_eq (cerver_teardown (faults_http2_receive.cerver), 0, NULL);

}

// returns false without memory for the receive
static bool faults_http2_stream_start (FaultsHttp2Stream *stream) {

	stream->receive = http_receive_create (&faults_http2_receive);
	if (stream->receive) http2_request_init (&stream->request, stream->receive, 0);

	return (stream->receive != NULL);

}

static void faults_http2_stream_end (FaultsHttp2Stream *stream) {

	http_receive_delete (stream->receive);

	http2_request_release (&stream->request);

}

static Http2RequestError faults_http2_stream_field (FaultsHttp2Stream *stream, const char *name, const char *value) {

	const Http2HpackField field = faults_http2_field (name, value, strlen (value));

	return http2_request_field (&stream->request, &field);

}

// gives the fields until the first error, taken has how many were taken
static Http2RequestError faults_http2_stream_fields (
	FaultsHttp2Stream *stream, const FaultsHttp2Pseudo *fields, const size_t count, unsigned int *taken
) {

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;

	*taken = 0;
	for (size_t index = 0; (error == HTTP2_REQUEST_ERROR_NONE) && (index < count); index++) {
		error = faults_http2_stream_field (stream, fields[index].name, fields[index].value);
		if (error == HTTP2_REQUEST_ERROR_NONE) *taken += 1;
	}

	return error;

}

// starts a stream with the pseudo-headers of a GET
static void faults_http2_stream_open (FaultsHttp2Stream *stream) {

	test_check_true (faults_http2_stream_start (stream));

	unsigned int taken = 0;
	test_check_unsigned_eq (
		faults_http2_stream_fields (stream, faults_http2_pseudo, FAULTS_HTTP2_N_PSEUDO, &taken),
		HTTP2_REQUEST_ERROR_NONE, NULL
	);

}

// a buffer that can not be made or grow keeps the bytes that it had
static void faults_http2_request_buffer (void) {

	char *value = faults_http2_value (FAULTS_HTTP2_VALUE_CHARACTER);

	Http2RequestBuffer buffer = { NULL, 0, 0 };

	unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_HTTP2_REQUEST_INITIAL);
	bool appended = http2_request_buffer_append (&buffer, value, 1);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_false (appended);
	test_check_null_ptr (buffer.bytes);
	test_check_unsigned_eq (buffer.used, 0, NULL);
	test_check_unsigned_eq (buffer.size, 0, NULL);

	test_check_true (http2_request_buffer_append (&buffer, value, 1));

	before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_HTTP2_GROWN);
	appended = http2_request_buffer_append (&buffer, value, FAULTS_HTTP2_VALUE_SIZE);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_false (appended);
	test_check_unsigned_eq (buffer.used, 1, NULL);
	test_check_unsigned_eq (buffer.size, FAULTS_HTTP2_REQUEST_INITIAL, NULL);
	test_check_unsigned_eq (strlen (buffer.bytes), 1, NULL);

	test_check_true (http2_request_buffer_append (&buffer, value, FAULTS_HTTP2_VALUE_SIZE));
	test_check_unsigned_eq (buffer.used, FAULTS_HTTP2_VALUE_SIZE + 1, NULL);

	free (buffer.bytes);
	free (value);

}

// the buffer of each pseudo-header, that is made with it
static void faults_http2_request_pseudo_failed (const unsigned int failed) {

	FaultsHttp2Stream stream;
	test_check_true (faults_http2_stream_start (&stream));

	faults_watch_start (FAULTS_HTTP2_REQUEST_INITIAL);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm_after (FAULTS_FUNCTION_REALLOC, true, FAULTS_HTTP2_REQUEST_INITIAL, failed);

	unsigned int taken = 0;
	const Http2RequestError error = faults_http2_stream_fields (
		&stream, faults_http2_request_pseudo, FAULTS_HTTP2_N_REQUEST_PSEUDO, &taken
	);

	faults_disarm (FAULTS_FUNCTION_REALLOC);
	faults_watch_stop ();

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (error, HTTP2_REQUEST_ERROR_MEMORY, NULL);
	test_check_unsigned_eq (taken, failed, NULL);

	faults_http2_stream_end (&stream);
	test_check_unsigned_eq (faults_watch_allocated (), failed, NULL);
	test_check_unsigned_eq (faults_watch_alive (), 0, "the buffers of the request leaked");

}

// a cookie after the ones that the request has, with its buffer failing to be made or to grow to a size
static void faults_http2_request_cookie_failed (
	const char *first, const size_t first_length, const char *second, const size_t second_length, const size_t failed
) {

	FaultsHttp2Stream stream;
	faults_http2_stream_open (&stream);

	if (first) {
		const Http2HpackField field = faults_http2_field (faults_http2_cookie, first, first_length);
		test_check_unsigned_eq (http2_request_field (&stream.request, &field), HTTP2_REQUEST_ERROR_NONE, NULL);
	}

	const Http2HpackField field = faults_http2_field (faults_http2_cookie, second, second_length);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, failed);
	const Http2RequestError error = http2_request_field (&stream.request, &field);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (error, HTTP2_REQUEST_ERROR_MEMORY, NULL);

	faults_http2_stream_end (&stream);

}

// the first cookie, the separator of the second one and its value
static void faults_http2_request_cookies (void) {

	char *value = faults_http2_value (FAULTS_HTTP2_VALUE_CHARACTER);

	faults_http2_request_cookie_failed (NULL, 0, value, 1, FAULTS_HTTP2_REQUEST_INITIAL);
	faults_http2_request_cookie_failed (value, FAULTS_HTTP2_COOKIE_SIZE, value, 1, FAULTS_HTTP2_REQUEST_GROWN);
	faults_http2_request_cookie_failed (value, 1, value, FAULTS_HTTP2_VALUE_SIZE, FAULTS_HTTP2_GROWN);

	free (value);

}

// a header that can not be saved is not an error of its field, it rejects the request
static void faults_http2_request_header_failed (
	FaultsHttp2Stream *stream, const FaultsFunction function, const char *name, const char *value
) {

	const unsigned int before = faults_triggered (function);
	faults_arm (function, true, FAULTS_ANY_SIZE);
	const Http2RequestError error = faults_http2_stream_field (stream, name, value);
	faults_disarm (function);

	faults_http2_check_triggered (function, before);
	test_check_unsigned_eq (error, HTTP2_REQUEST_ERROR_NONE, NULL);

}

// the header that is repeated can not grow, and the arena of the custom ones can not be created
// the first value of a header that cerver knows can not be saved: a request without it would be another one
static void faults_http2_request_headers (void) {

	FaultsHttp2Stream stream;
	faults_http2_stream_open (&stream);
	faults_http2_request_header_failed (&stream, FAULTS_FUNCTION_MALLOC, faults_http2_accept, faults_http2_small_value);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_FAILED, NULL);
	faults_http2_stream_end (&stream);

	faults_http2_stream_open (&stream);
	test_check_unsigned_eq (
		faults_http2_stream_field (&stream, faults_http2_accept, faults_http2_small_value), HTTP2_REQUEST_ERROR_NONE, NULL
	);
	faults_http2_request_header_failed (&stream, FAULTS_FUNCTION_REALLOC, faults_http2_accept, faults_http2_small_value);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_FAILED, NULL);
	faults_http2_stream_end (&stream);

	faults_http2_stream_open (&stream);
	faults_http2_request_header_failed (&stream, FAULTS_FUNCTION_MALLOC, faults_http2_small_name, faults_http2_small_value);
	test_check_unsigned_ne (stream.request.verdict, HTTP_RECEIVE_VERDICT_NONE);
	test_check_null_ptr (http_request_get_custom_header (stream.receive->request, faults_http2_small_name));
	faults_http2_stream_end (&stream);

}

// a request without its url or without its query is rejected and saves nothing more; any other has its whole target
// the value of Host is saved after the url, and it is not checked here
static void faults_http2_request_head_check (const FaultsHttp2Stream *stream, unsigned int *rejected) {

	const HttpRequest *request = stream->receive->request;

	// a request that is not rejected has the path and the query of its target
	if (stream->request.verdict == HTTP_RECEIVE_VERDICT_NONE) {
		test_check_ptr (request->url);
		test_check_str_eq (request->url->str, FAULTS_HTTP2_REQUEST_PATH, NULL);

		test_check_ptr (request->query);
		test_check_str_eq (request->query->str, FAULTS_HTTP2_REQUEST_QUERY, NULL);
	}

	else {
		test_check_unsigned_eq (stream->request.verdict, HTTP_RECEIVE_VERDICT_FAILED, NULL);
		test_check_null_ptr (http_request_get_header (request, HTTP_HEADER_HOST));

		*rejected += 1;
	}

}

// returns true if the allocation after the passed ones was reached, and failed
static bool faults_http2_request_head_failed (
	const FaultsFunction function, const unsigned int passed, unsigned int *rejected
) {

	FaultsHttp2Stream stream;
	faults_http2_stream_open (&stream);

	const unsigned int before = faults_triggered (function);
	faults_arm_after (function, true, FAULTS_ANY_SIZE, passed);
	const Http2RequestError error = http2_request_head_end (&stream.request, true);
	faults_disarm (function);

	const bool failed = (faults_triggered (function) != before);

	test_check_unsigned_eq (error, HTTP2_REQUEST_ERROR_NONE, NULL);
	faults_http2_request_head_check (&stream, rejected);

	faults_http2_stream_end (&stream);

	return failed;

}

// every allocation of the end of the head fails once, until the request ends without a failure:
// how many there are, and which function makes each one, depends on the compiler
static void faults_http2_request_head (void) {

	unsigned int rejected = 0;

	for (size_t index = 0; index < FAULTS_HTTP2_N_ALLOCATORS; index++) {
		unsigned int passed = 0;
		while (faults_http2_request_head_failed (faults_http2_allocators[index], passed, &rejected)) passed++;
	}

	test_check_unsigned_gt (rejected, 0);

}

static unsigned int faults_http2_allocators_triggered (void) {

	unsigned int triggered = 0;
	for (size_t index = 0; index < FAULTS_HTTP2_N_ALLOCATORS; index++) {
		triggered += faults_triggered (faults_http2_allocators[index]);
	}

	return triggered;

}

// the data is only counted, so its calls have no allocation that fails
static void faults_http2_request_data (void) {

	FaultsHttp2Stream stream;
	faults_http2_stream_open (&stream);
	test_check_unsigned_eq (http2_request_head_end (&stream.request, false), HTTP2_REQUEST_ERROR_NONE, NULL);

	const unsigned int before = faults_http2_allocators_triggered ();
	for (size_t index = 0; index < FAULTS_HTTP2_N_ALLOCATORS; index++) {
		faults_arm (faults_http2_allocators[index], true, FAULTS_ANY_SIZE);
	}

	const Http2RequestError data = http2_request_data (&stream.request, FAULTS_HTTP2_VALUE_SIZE);
	const Http2RequestError end = http2_request_end (&stream.request);

	for (size_t index = 0; index < FAULTS_HTTP2_N_ALLOCATORS; index++) faults_disarm (faults_http2_allocators[index]);

	test_check_unsigned_eq (faults_http2_allocators_triggered (), before, "the data of a request allocated");
	test_check_unsigned_eq (data, HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (end, HTTP2_REQUEST_ERROR_NONE, NULL);

	faults_http2_stream_end (&stream);

}

// both values of the header that is repeated: without memory for the first one, the second one is alone
static bool faults_http2_request_accepts_all (const HttpRequest *request) {

	const String *accept = http_request_get_header (request, HTTP_HEADER_ACCEPT);

	return accept && !strcmp (accept->str, faults_http2_accept_values);

}

// the request of faults_http2_request_fields has everything that its handler reads
static bool faults_http2_request_is_whole (const HttpRequest *request) {

	return request->url && request->query && request->scheme
		&& http_request_get_header (request, HTTP_HEADER_HOST)
		&& faults_http2_request_accepts_all (request)
		&& http_request_get_header (request, HTTP_HEADER_COOKIE)
		&& http_request_get_custom_header (request, faults_http2_small_name);

}

// a request from its first field to its end: without a failure it is whole, and one with a failure is rejected
// or lacks what could not be saved
static void faults_http2_request_work (void *data) {

	(void) data;

	FaultsHttp2Stream stream;
	if (!faults_http2_stream_start (&stream)) return;

	const unsigned int before = faults_http2_allocators_triggered ();

	unsigned int taken = 0;
	Http2RequestError error = faults_http2_stream_fields (
		&stream, faults_http2_request_fields, FAULTS_HTTP2_N_REQUEST_FIELDS, &taken
	);

	if (error == HTTP2_REQUEST_ERROR_NONE) error = http2_request_head_end (&stream.request, false);

	const bool failed = (faults_http2_allocators_triggered () != before);
	const bool accepted = (error == HTTP2_REQUEST_ERROR_NONE) && (stream.request.verdict == HTTP_RECEIVE_VERDICT_NONE);
	const bool served = accepted && faults_http2_request_is_whole (stream.receive->request);

	test_check ((error == HTTP2_REQUEST_ERROR_NONE) || (error == HTTP2_REQUEST_ERROR_MEMORY), "the error is not the one of the memory");
	test_check_bool_eq (served, !failed, NULL);

	// the route of a request is found with its url, so one without it is never accepted
	test_check (!accepted || stream.receive->request->url, "a request without its url was accepted");

	faults_http2_stream_end (&stream);

}

static void faults_http2_request (void) {

	faults_http2_request_cerver_create ();

	faults_http2_request_buffer ();

	for (unsigned int index = 0; index < FAULTS_HTTP2_N_REQUEST_PSEUDO; index++) {
		faults_http2_request_pseudo_failed (index);
	}

	faults_http2_request_cookies ();
	faults_http2_request_headers ();

	faults_http2_request_head ();

	faults_http2_request_data ();

	faults_sweep_path ("http2 request", faults_http2_request_work, NULL);

	faults_http2_request_cerver_delete ();

}

#pragma endregion

#pragma region reader

// the parts of the response that the sink got
static unsigned int faults_http2_heads = 0;

static int faults_http2_on_head (void *data, const unsigned int status, const HttpHeaders *headers, const bool interim) {

	(void) data;
	(void) status;
	(void) headers;
	(void) interim;

	faults_http2_heads += 1;

	return 0;

}

static int faults_http2_on_data (void *data, const u8 *bytes, const size_t length) {

	(void) data;
	(void) bytes;
	(void) length;

	return 0;

}

static int faults_http2_on_trailers (void *data, const HttpHeaders *trailers) {

	(void) data;
	(void) trailers;

	return 0;

}

static int faults_http2_on_end (void *data) {

	(void) data;

	return 0;

}

static const HttpRequestClientSink faults_http2_sink = {
	NULL, faults_http2_on_head, faults_http2_on_data, faults_http2_on_trailers, faults_http2_on_end
};

static bool faults_http2_reader_created (void) {

	HttpRequestClientReader *reader = http_request_client_reader_create (&faults_http2_sink, false);
	const bool created = (reader != NULL);

	http_request_client_reader_delete (reader);

	return created;

}

// a response of HTTP/1.1 with a header of the large value
static size_t faults_http2_response (char *response, const char *value) {

	size_t size = 0;

	(void) memcpy (response, faults_http2_status_line, strlen (faults_http2_status_line));
	size += strlen (faults_http2_status_line);

	(void) memcpy (response + size, value, FAULTS_HTTP2_VALUE_SIZE);
	size += FAULTS_HTTP2_VALUE_SIZE;

	(void) memcpy (response + size, faults_http2_response_end, strlen (faults_http2_response_end));
	size += strlen (faults_http2_response_end);

	return size;

}

// the name of a header, that is the first buffer of the reader, and its value, that grows its buffer
static void faults_http2_reader_feed_failed (const char *response, const size_t size, const size_t failed) {

	faults_http2_heads = 0;

	faults_watch_start (FAULTS_HTTP2_READER_INITIAL);

	HttpRequestClientReader *reader = http_request_client_reader_create (&faults_http2_sink, false);
	test_check_ptr (reader);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, failed);
	const HttpRequestClientReaderError error = http_request_client_reader_feed (reader, response, size);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_watch_stop ();

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (error, HTTP_REQUEST_CLIENT_READER_ERROR_MEMORY, NULL);
	test_check_unsigned_eq (faults_http2_heads, 0, NULL);

	// a reader that failed keeps its error
	test_check_unsigned_eq (http_request_client_reader_finish (reader), HTTP_REQUEST_CLIENT_READER_ERROR_MEMORY, NULL);

	http_request_client_reader_delete (reader);
	test_check_unsigned_eq (faults_watch_alive (), 0, "the buffers of the reader leaked");

}

static void faults_http2_reader (void) {

	char *value = faults_http2_value (FAULTS_HTTP2_VALUE_CHARACTER);

	char response[FAULTS_HTTP2_BLOCK_SIZE];
	const size_t size = faults_http2_response (response, value);

	faults_http2_reader_feed_failed (response, size, FAULTS_HTTP2_READER_INITIAL);
	faults_http2_reader_feed_failed (response, size, FAULTS_HTTP2_GROWN);

	// with memory the response is complete
	faults_http2_heads = 0;
	HttpRequestClientReader *reader = http_request_client_reader_create (&faults_http2_sink, false);
	test_check_ptr (reader);
	test_check_unsigned_eq (
		http_request_client_reader_feed (reader, response, size), HTTP_REQUEST_CLIENT_READER_ERROR_NONE, NULL
	);
	test_check_true (http_request_client_reader_is_complete (reader));
	test_check_unsigned_eq (faults_http2_heads, 1, NULL);
	http_request_client_reader_delete (reader);

	free (value);

}

#pragma endregion

#pragma region connection

typedef struct FaultsHttp2Server {

	Cerver *cerver;
	HttpCerver *http_cerver;
	pthread_t thread;

} FaultsHttp2Server;

// what the cerver sent in the connection of a client
typedef struct FaultsHttp2Client {

	int fd;
	bool closed;

	Http2FrameParser parser;
	Http2HpackEncoder *encoder;
	Http2HpackDecoder *decoder;

	unsigned int status;
	bool ended;

	bool reset;
	u32 reset_error;

	bool goaway;
	u32 goaway_error;

} FaultsHttp2Client;

// the handlers of the requests wait here while it is closed, both read and written atomically
static bool faults_http2_gate_closed = false;
static unsigned int faults_http2_gate_waiting = 0;

static void faults_http2_gate_wait (void) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	(void) __atomic_add_fetch (&faults_http2_gate_waiting, 1, __ATOMIC_ACQ_REL);
	while (__atomic_load_n (&faults_http2_gate_closed, __ATOMIC_ACQUIRE)) (void) nanosleep (&interval, NULL);
	(void) __atomic_sub_fetch (&faults_http2_gate_waiting, 1, __ATOMIC_ACQ_REL);

}

// the size of the file, that no other allocation of a response has
#define FAULTS_HTTP2_FILE_SIZE				12345
#define FAULTS_HTTP2_FILE_TEMPLATE			"/tmp/cerver-faults-XXXXXX"

// the file that the next request gets, with the memory for its bytes failing once; NULL for the large response
static const char *faults_http2_file_name = NULL;

// GET /faults, a response with the large header, or the file
static void faults_http2_large_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	faults_http2_gate_wait ();

	if (faults_http2_file_name) {
		faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_HTTP2_FILE_SIZE);
		test_check_unsigned_eq (http_response_send_file (http_receive, HTTP_STATUS_OK, faults_http2_file_name), 0, NULL);
		faults_disarm (FAULTS_FUNCTION_MALLOC);

		return;
	}

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	if (response) {
		(void) http_response_header_add_with_name (response, faults_http2_name, faults_http2_response_value);
		(void) http_response_send (response, http_receive);
		http_response_delete (response);
	}

}

static void *faults_http2_server_thread (void *server_ptr) {

	FaultsHttp2Server *server = (FaultsHttp2Server *) server_ptr;

	(void) cerver_start (server->cerver);

	return NULL;

}

static void faults_http2_server_start (FaultsHttp2Server *server, const CerverHandlerType handler_type) {

	(void) memset (faults_http2_response_value, FAULTS_HTTP2_RAW_CHARACTER, FAULTS_HTTP2_RESPONSE_VALUE_SIZE);
	faults_http2_response_value[FAULTS_HTTP2_RESPONSE_VALUE_SIZE] = '\0';

	Cerver *cerver = cerver_create_web ("faults-http2", FAULTS_HTTP2_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, handler_type);
	cerver_set_io_threads (cerver, 1);
	cerver_set_reusable_address_flags (cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (cerver, FAULTS_HTTP2_THREADS);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, faults_http2_route, faults_http2_large_handler));

	server->cerver = cerver;
	server->http_cerver = http_cerver;

	test_check_int_eq (pthread_create (&server->thread, NULL, faults_http2_server_thread, server), 0, NULL);

	// the first connection waits until it listens, it ends without sending anything
	(void) close (raw_connect (FAULTS_HTTP2_PORT));

}

static void faults_http2_server_stop (FaultsHttp2Server *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

static Http2Stats faults_http2_server_stats (const FaultsHttp2Server *server) {

	Http2Stats stats;
	http_cerver_get_http2_stats (server->http_cerver, &stats);

	return stats;

}

// waits until no connection of HTTP/2 is open
static u64 faults_http2_server_wait_idle (const FaultsHttp2Server *server) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	u64 active = faults_http2_server_stats (server).n_active_connections;
	while (active && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		active = faults_http2_server_stats (server).n_active_connections;
	}

	return active;

}

// a connection stops being an active one before its blocks are released: waits until the watched ones are
static unsigned int faults_http2_wait_released (void) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	unsigned int alive = faults_watch_alive ();
	while (alive && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		alive = faults_watch_alive ();
	}

	return alive;

}

static void faults_http2_client_send_frame (
	const FaultsHttp2Client *client, const u8 type, const u8 flags, const u32 stream_id,
	const u8 *payload, const size_t length
) {

	u8 header[HTTP2_FRAME_HEADER_SIZE];
	const Http2Frame frame = { (u32) length, type, flags, stream_id };
	http2_frame_header_write (header, &frame);

	raw_send (client->fd, header, HTTP2_FRAME_HEADER_SIZE);
	if (length) raw_send (client->fd, payload, length);

}

static int faults_http2_client_on_field (void *data, const Http2HpackField *field) {

	FaultsHttp2Client *client = (FaultsHttp2Client *) data;

	const bool status = (field->name_length == strlen (faults_http2_status_name))
		&& !strncmp (field->name, faults_http2_status_name, field->name_length);

	if (status) client->status = (unsigned int) strtoul (field->value, NULL, FAULTS_HTTP2_STATUS_BASE);

	return 0;

}

// the head of the response is in one frame: the largest one of the cerver takes it whole
static void faults_http2_client_on_headers (FaultsHttp2Client *client, const Http2Frame *frame, const u8 *payload) {

	test_check (frame->flags & HTTP2_FRAME_FLAG_END_HEADERS, "the head of the response came in more frames");

	test_check_unsigned_eq (
		http2_hpack_decode (client->decoder, payload, frame->length, 0, faults_http2_client_on_field, client),
		HTTP2_HPACK_ERROR_NONE, NULL
	);

}

// the SETTINGS of the cerver are acknowledged, the frames of the stream and the GOAWAY are kept
static int faults_http2_client_on_frame (Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload) {

	FaultsHttp2Client *client = (FaultsHttp2Client *) parser->data;

	const bool stream = (frame->stream_id == FAULTS_HTTP2_CLIENT_STREAM);

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_SETTINGS:
			if (!(frame->flags & HTTP2_FRAME_FLAG_ACK)) {
				faults_http2_client_send_frame (client, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, NULL, 0);
			}
			break;

		case HTTP2_FRAME_TYPE_HEADERS:
			if (stream) faults_http2_client_on_headers (client, frame, payload);
			break;

		case HTTP2_FRAME_TYPE_RST_STREAM:
			client->reset = stream;
			client->reset_error = http2_frame_word_read (payload);
			break;

		case HTTP2_FRAME_TYPE_GOAWAY:
			client->goaway = true;
			client->goaway_error = http2_frame_word_read (payload + HTTP2_FRAME_WORD_SIZE);
			break;

		default: break;
	}

	if (stream && (frame->flags & HTTP2_FRAME_FLAG_END_STREAM)) client->ended = true;

	return 0;

}

// a request of the large response
static void faults_http2_client_request (FaultsHttp2Client *client, const u32 stream_id) {

	http2_hpack_encoder_begin (client->encoder);
	for (unsigned int index = 0; index < FAULTS_HTTP2_N_PSEUDO; index++) {
		const Http2HpackField field = faults_http2_field (
			faults_http2_pseudo[index].name, faults_http2_pseudo[index].value, strlen (faults_http2_pseudo[index].value)
		);

		test_check_unsigned_eq (http2_hpack_encoder_add (client->encoder, &field), 0, NULL);
	}

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (client->encoder, &size);
	test_check_ptr (block);

	faults_http2_client_send_frame (
		client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS | HTTP2_FRAME_FLAG_END_STREAM,
		stream_id, block, size
	);

}

// connects, and sends the preface, empty settings and a request of the large response
static void faults_http2_client_open (FaultsHttp2Client *client) {

	(void) memset (client, 0, sizeof (FaultsHttp2Client));

	client->fd = raw_connect (FAULTS_HTTP2_PORT);
	http2_frame_parser_init (&client->parser, faults_http2_client_on_frame, client, HTTP2_FRAME_DEFAULT_MAX_SIZE);

	client->encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (client->encoder);
	client->decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (client->decoder);

	raw_send (client->fd, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	faults_http2_client_send_frame (client, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, NULL, 0);

	faults_http2_client_request (client, FAULTS_HTTP2_CLIENT_STREAM);

}

// reads the frames of the cerver until the response ends or the cerver ends the connection
static void faults_http2_client_run (FaultsHttp2Client *client) {

	u8 buffer[FAULTS_HTTP2_RECEIVE_SIZE];

	const double deadline = test_wait_now () + ((double) FAULTS_HTTP2_CLIENT_TIMEOUT / FAULTS_HTTP2_MILLISECONDS);

	while (!client->ended && !client->closed) {
		test_check (test_wait_now () < deadline, "the cerver neither answered nor ended the connection");

		struct pollfd pfd = { client->fd, POLLIN, 0 };
		if (poll (&pfd, 1, FAULTS_HTTP2_CLIENT_TIMEOUT) <= 0) continue;

		const ssize_t received = recv (client->fd, buffer, FAULTS_HTTP2_RECEIVE_SIZE, 0);
		if (received <= 0) client->closed = true;

		else {
			const size_t parsed = http2_frame_parser_execute (&client->parser, buffer, (size_t) received);
			test_check_unsigned_eq (parsed, (size_t) received, "the frames of the cerver are not valid");
		}
	}

}

static void faults_http2_client_close (FaultsHttp2Client *client) {

	http2_frame_parser_end (&client->parser);
	http2_hpack_encoder_delete (client->encoder);
	http2_hpack_decoder_delete (client->decoder);

	(void) close (client->fd);

}

// the encoder of a real connection can not grow its block for the head of a response: its stream is reset, and the
// connection ends with INTERNAL_ERROR, because its table may not be the one of its client anymore; the block that it
// had is released with the connection, and the cerver serves the next connection
static void faults_http2_encoder_connection (void) {

	FaultsHttp2Server server;
	faults_http2_server_start (&server, CERVER_HANDLER_TYPE_THREADS);

	// the connection that waited until it listened ended before the one of the test
	test_check_unsigned_eq (faults_http2_server_wait_idle (&server), 0, NULL);
	const u64 errors = faults_http2_server_stats (&server).n_connection_errors;

	// the first block of the encoder of the connection, and the one of the decoder, that live with it
	faults_watch_start_any_thread (FAULTS_HTTP2_HPACK_INITIAL);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, false, FAULTS_HTTP2_ENCODER_GROWN);

	FaultsHttp2Client client;
	faults_http2_client_open (&client);
	faults_http2_client_run (&client);

	faults_disarm (FAULTS_FUNCTION_REALLOC);
	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);

	test_check_false (client.ended);
	test_check_unsigned_eq (client.status, 0, "the head of the response was sent");
	test_check_true (client.closed);
	test_check (client.goaway, "the connection ended without a GOAWAY");
	test_check_unsigned_eq (client.goaway_error, HTTP2_ERROR_INTERNAL_ERROR, NULL);

	faults_http2_client_close (&client);

	test_check_unsigned_eq (faults_http2_server_wait_idle (&server), 0, NULL);
	const unsigned int alive = faults_http2_wait_released ();
	faults_watch_stop ();

	test_check (faults_watch_allocated () > 0, "the blocks of the connection were not watched");
	test_check_unsigned_eq (alive, 0, "the block of the encoder leaked");
	test_check_unsigned_eq (faults_http2_server_stats (&server).n_connection_errors, errors + 1, NULL);

	// the next connection is served whole
	faults_http2_client_open (&client);
	faults_http2_client_run (&client);

	test_check_true (client.ended);
	test_check_unsigned_eq (client.status, HTTP_STATUS_OK, NULL);
	test_check_false (client.reset);
	test_check_false (client.goaway);

	faults_http2_client_close (&client);

	faults_http2_server_stop (&server);

}

// a small file without memory to leave with its head is sent by pieces, like a large one
static void faults_http2_file (void) {

	char name[] = FAULTS_HTTP2_FILE_TEMPLATE;
	const int file = mkstemp (name);
	test_check (file > -1, "mkstemp () failed");
	test_check_int_eq (ftruncate (file, FAULTS_HTTP2_FILE_SIZE), 0, NULL);
	(void) close (file);

	FaultsHttp2Server server;
	faults_http2_server_start (&server, CERVER_HANDLER_TYPE_THREADS);

	faults_http2_file_name = name;
	const unsigned int before = faults_triggered (FAULTS_FUNCTION_MALLOC);

	FaultsHttp2Client client;
	faults_http2_client_open (&client);
	faults_http2_client_run (&client);

	faults_http2_check_triggered (FAULTS_FUNCTION_MALLOC, before);
	test_check_true (client.ended);
	test_check_unsigned_eq (client.status, HTTP_STATUS_OK, NULL);
	test_check_false (client.reset);

	faults_http2_client_close (&client);
	faults_http2_server_stop (&server);

	faults_http2_file_name = NULL;
	(void) unlink (name);

}

// the poller can not have a connection of an event loop: it ends, and nothing of it is left in its loop, whose next
// connections are served
static void faults_http2_loop_watch (void) {

	static const struct timespec registered = { 0, FAULTS_HTTP2_REGISTER_NANOSECONDS };

	FaultsHttp2Server server;
	faults_http2_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	// the loop already has the socket when its first bytes arrive: the next change of the poller is the one of HTTP/2
	const int fd = raw_connect (FAULTS_HTTP2_PORT);
	(void) nanosleep (&registered, NULL);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_EPOLL_CONTROL);
	faults_arm (FAULTS_FUNCTION_EPOLL_CONTROL, false, FAULTS_ANY_SIZE);

	raw_send (fd, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);

	char bytes[FAULTS_HTTP2_RECEIVE_SIZE];
	ssize_t received = 1;
	while (received > 0) received = recv (fd, bytes, sizeof (bytes), 0);
	(void) close (fd);

	faults_disarm (FAULTS_FUNCTION_EPOLL_CONTROL);
	faults_http2_check_triggered (FAULTS_FUNCTION_EPOLL_CONTROL, before);

	test_check_unsigned_eq (faults_http2_server_wait_idle (&server), 0, NULL);
	test_check_unsigned_eq (faults_http2_server_stats (&server).n_connections, 1, "the connection was not the one of HTTP/2");

	test_check (!server.cerver->event_loops->loops[0]->http2_idle_first, "the loop still has the connection as an idle one");

	// the next connections are idle ones of the same loop
	for (unsigned int index = 0; index < FAULTS_HTTP2_LOOP_CLIENTS; index++) {
		FaultsHttp2Client client;
		faults_http2_client_open (&client);
		faults_http2_client_run (&client);

		test_check_true (client.ended);
		test_check_unsigned_eq (client.status, HTTP_STATUS_OK, NULL);

		faults_http2_client_close (&client);
	}

	faults_http2_server_stop (&server);

}

// the threads of the process
static unsigned int faults_http2_threads (void) {

	unsigned int threads = 0;

	DIR *directory = opendir (FAULTS_HTTP2_TASKS_DIRECTORY);
	test_check_ptr (directory);
	for (struct dirent *entry = readdir (directory); entry; entry = readdir (directory)) {
		if (entry->d_name[0] != '.') threads += 1;
	}

	(void) closedir (directory);

	return threads;

}

// waits until the threads are the expected ones at most
static unsigned int faults_http2_wait_threads (const unsigned int expected) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	unsigned int threads = faults_http2_threads ();
	while ((threads > expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		threads = faults_http2_threads ();
	}

	return threads;

}

// the thpool refuses the request that a thread gives it while its connection ends: the connection already released the
// ones that waited, and the one that was refused is released too; neither the connection nor its thread are left
static void faults_http2_refused_connection (void) {

	static const struct timespec settled = { 0, FAULTS_HTTP2_REGISTER_NANOSECONDS };

	FaultsHttp2Server server;
	faults_http2_server_start (&server, CERVER_HANDLER_TYPE_THREADS);
	test_check_unsigned_eq (faults_http2_server_wait_idle (&server), 0, NULL);
	(void) nanosleep (&settled, NULL);
	const unsigned int threads = faults_http2_threads ();

	__atomic_store_n (&faults_http2_gate_closed, true, __ATOMIC_RELEASE);

	// the connection uses a part of the threads: its last request waits for one of them
	FaultsHttp2Client client;
	faults_http2_client_open (&client);
	for (unsigned int index = 1; index <= FAULTS_HTTP2_RUNNING; index++) {
		faults_http2_client_request (&client, FAULTS_HTTP2_CLIENT_STREAM + (2 * index));
	}

	test_check_unsigned_eq (
		test_wait_counter (&faults_http2_gate_waiting, FAULTS_HTTP2_RUNNING, TEST_WAIT_SECONDS), FAULTS_HTTP2_RUNNING, NULL
	);
	(void) nanosleep (&settled, NULL);
	test_check_unsigned_eq (faults_http2_server_stats (&server).n_active_connections, 1, NULL);

	// the thread that ends its request first gives the one that waits to the thpool
	const unsigned int before = faults_triggered (FAULTS_FUNCTION_THPOOL);
	faults_hold_thpool (true);
	faults_arm (FAULTS_FUNCTION_THPOOL, false, FAULTS_ANY_SIZE);
	__atomic_store_n (&faults_http2_gate_closed, false, __ATOMIC_RELEASE);

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while ((faults_triggered (FAULTS_FUNCTION_THPOOL) == before) && (test_wait_now () < deadline)) {
		(void) nanosleep (&settled, NULL);
	}

	faults_disarm (FAULTS_FUNCTION_THPOOL);
	faults_http2_check_triggered (FAULTS_FUNCTION_THPOOL, before);

	// the client leaves, and the connection waits for its requests before the refusal goes on
	faults_http2_client_close (&client);
	(void) nanosleep (&settled, NULL);
	faults_hold_thpool (false);

	// a thread of a cerver that ended before could still be there when they were counted
	test_check (faults_http2_wait_threads (threads) <= threads, "the thread of the connection never ended");
	test_check_unsigned_eq (faults_http2_server_wait_idle (&server), 0, "the connection never ended");

	faults_http2_server_stop (&server);

}

#pragma endregion

#pragma region queue

// a header block of two frames whose first one alone fits in the first memory of a queue, and both do not
#define FAULTS_HTTP2_QUEUE_FRAME			1000
#define FAULTS_HTTP2_QUEUE_BLOCK			1010

// the block of a response is in the queue complete or not at all, whichever allocation fails: a part of one
// would leave the frames of the other streams inside of it
static void faults_http2_queue_block (void) {

	static u8 block[FAULTS_HTTP2_QUEUE_BLOCK];

	const size_t complete = FAULTS_HTTP2_QUEUE_BLOCK + (2 * HTTP2_FRAME_HEADER_SIZE);

	unsigned int failed = 0;
	unsigned int triggered = 1;

	for (unsigned int passed = 0; triggered; passed++) {
		Http2Queue queue;
		(void) memset (&queue, 0, sizeof (Http2Queue));

		const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
		faults_arm_after (FAULTS_FUNCTION_REALLOC, true, FAULTS_ANY_SIZE, passed);

		const u8 result = http2_queue_block (
			&queue, FAULTS_HTTP2_STREAM, 0, block, sizeof (block), FAULTS_HTTP2_QUEUE_FRAME
		);

		faults_disarm (FAULTS_FUNCTION_REALLOC);
		triggered = faults_triggered (FAULTS_FUNCTION_REALLOC) - before;
		failed += triggered;

		test_check_unsigned_eq (result, triggered, "a failed allocation was not reported");
		test_check_unsigned_eq (http2_bytes_count (&queue.control), triggered ? 0 : complete, "a part of the block was added");

		http2_queue_clear (&queue);
	}

	test_check (failed > 0, "no allocation of the block failed");

}

#pragma endregion

void faults_tests_http2 (void) {

	(void) printf ("Testing FAULTS http2...\n");

	faults_http2_frame_parser ();

	faults_http2_hpack_create (faults_http2_decoder_created);
	faults_http2_hpack_create (faults_http2_encoder_created);
	faults_http2_hpack_decode ();
	faults_http2_hpack_encode ();

	faults_http2_request ();

	faults_http2_create_failed (faults_http2_reader_created, FAULTS_FUNCTION_CALLOC, FAULTS_ANY_SIZE, FAULTS_ANY_SIZE);
	test_check_true (faults_http2_reader_created ());

	faults_http2_reader ();

	faults_http2_queue_block ();

	faults_http2_encoder_connection ();
	faults_http2_file ();

	faults_http2_refused_connection ();

	faults_http2_loop_watch ();

	(void) printf ("Done!\n");

}
