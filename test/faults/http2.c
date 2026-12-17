#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/headers/fields.h>
#include <cerver/http/http2/bridge.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>

#include "../address.h"
#include "../test.h"
#include "../websockets/raw.h"
#include "faults.h"
#include "http2.h"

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

// the buffers of HPACK start with 2^10 bytes and double (hpack.c), the ones of the bridge with 2^9 (bridge.c):
// a value of 2^10 + 2^9 bytes grows each one to 2^11 in one realloc ()
#define FAULTS_HTTP2_HPACK_INITIAL			(1 << 10)
#define FAULTS_HTTP2_BRIDGE_INITIAL			(1 << 9)
#define FAULTS_HTTP2_GROWN					(1 << 11)
#define FAULTS_HTTP2_VALUE_SIZE				((1 << 10) + (1 << 9))

// the bytes of a block or of a response with the large value
#define FAULTS_HTTP2_BLOCK_SIZE				(1 << 12)

// a literal without indexing with a new name (RFC 7541 section 6.2.2), and the prefix of the length of a string
// without its Huffman bit
#define FAULTS_HTTP2_LITERAL				0x00
#define FAULTS_HTTP2_STRING_PREFIX			7

// a character that is longer in the Huffman code than as it is (12 bits), so the encoder writes the value raw
#define FAULTS_HTTP2_RAW_CHARACTER			'#'
#define FAULTS_HTTP2_VALUE_CHARACTER		'v'

// a body that is not the size of any buffer of the request
#define FAULTS_HTTP2_DATA_CHARACTER			'd'

// the cerver of a real connection, after the ports of the WebSockets of the faults
#define FAULTS_HTTP2_PORT					((1 << 14) + (1 << 10))
#define FAULTS_HTTP2_THREADS				4

// the value of the header of the response of the real connection, raw (FAULTS_HTTP2_RAW_CHARACTER): the reader of
// the bridge keeps it in a buffer of 2^12 bytes, and the block of the encoder, that has the status and the name
// before it, grows to 2^13 in one realloc () that nothing else of the path makes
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
	{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/faults" }, { ":authority", "localhost" }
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

#pragma region bridge

static bool faults_http2_writer_created (void) {

	Http2RequestWriter *writer = http2_request_writer_create (0);
	const bool created = (writer != NULL);

	http2_request_writer_delete (writer);

	return created;

}

// the pseudo-headers of a GET
// returns the first error
static Http2BridgeError faults_http2_writer_pseudo (Http2RequestWriter *writer) {

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;

	for (unsigned int index = 0; (error == HTTP2_BRIDGE_ERROR_NONE) && (index < FAULTS_HTTP2_N_PSEUDO); index++) {
		const Http2HpackField field = faults_http2_field (
			faults_http2_pseudo[index].name, faults_http2_pseudo[index].value, strlen (faults_http2_pseudo[index].value)
		);

		error = http2_request_writer_field (writer, &field);
	}

	return error;

}

static Http2RequestWriter *faults_http2_writer (void) {

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_ptr (writer);

	return writer;

}

// the buffer of the method, the first one that a request makes
static void faults_http2_writer_method (void) {

	Http2RequestWriter *writer = faults_http2_writer ();

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_HTTP2_BRIDGE_INITIAL);
	const Http2BridgeError error = faults_http2_writer_pseudo (writer);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (error, HTTP2_BRIDGE_ERROR_MEMORY, NULL);

	http2_request_writer_delete (writer);

}

// a regular field that grows the buffer of the lines of the head
static void faults_http2_writer_field (void) {

	char *value = faults_http2_value (FAULTS_HTTP2_VALUE_CHARACTER);
	const Http2HpackField field = faults_http2_field (faults_http2_name, value, FAULTS_HTTP2_VALUE_SIZE);

	faults_watch_start (FAULTS_HTTP2_BRIDGE_INITIAL);

	Http2RequestWriter *writer = faults_http2_writer ();
	test_check_unsigned_eq (faults_http2_writer_pseudo (writer), HTTP2_BRIDGE_ERROR_NONE, NULL);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_HTTP2_GROWN);
	const Http2BridgeError error = http2_request_writer_field (writer, &field);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_watch_stop ();

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (error, HTTP2_BRIDGE_ERROR_MEMORY, NULL);

	http2_request_writer_delete (writer);
	test_check (faults_watch_allocated () > 0, "the buffers of the request were not watched");
	test_check_unsigned_eq (faults_watch_alive (), 0, "the buffers of the request leaked");

	free (value);

}

// the request of HTTP/1.1 is written when its head ends: its first buffer
static void faults_http2_writer_head (void) {

	Http2RequestWriter *writer = faults_http2_writer ();
	test_check_unsigned_eq (faults_http2_writer_pseudo (writer), HTTP2_BRIDGE_ERROR_NONE, NULL);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_HTTP2_BRIDGE_INITIAL);
	const Http2BridgeError error = http2_request_writer_head_end (writer, true);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (error, HTTP2_BRIDGE_ERROR_MEMORY, NULL);

	size_t length = 0;
	test_check_null_ptr (http2_request_writer_bytes (writer, &length));
	test_check_unsigned_eq (length, 0, NULL);

	http2_request_writer_delete (writer);

}

// data that grows the request after its head
static void faults_http2_writer_data (void) {

	char *data = faults_http2_value (FAULTS_HTTP2_DATA_CHARACTER);

	Http2RequestWriter *writer = faults_http2_writer ();
	test_check_unsigned_eq (faults_http2_writer_pseudo (writer), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, false), HTTP2_BRIDGE_ERROR_NONE, NULL);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_HTTP2_GROWN);
	const Http2BridgeError error = http2_request_writer_data (writer, (const u8 *) data, FAULTS_HTTP2_VALUE_SIZE);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (error, HTTP2_BRIDGE_ERROR_MEMORY, NULL);

	// the connection resets a stream whose writer failed: the writer is only deleted
	http2_request_writer_delete (writer);
	free (data);

}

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

static const Http2ResponseSink faults_http2_sink = {
	NULL, faults_http2_on_head, faults_http2_on_data, faults_http2_on_trailers, faults_http2_on_end
};

static bool faults_http2_reader_created (void) {

	Http2ResponseReader *reader = http2_response_reader_create (&faults_http2_sink, false);
	const bool created = (reader != NULL);

	http2_response_reader_delete (reader);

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

	faults_watch_start (FAULTS_HTTP2_BRIDGE_INITIAL);

	Http2ResponseReader *reader = http2_response_reader_create (&faults_http2_sink, false);
	test_check_ptr (reader);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, failed);
	const Http2BridgeError error = http2_response_reader_feed (reader, response, size);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	faults_watch_stop ();

	faults_http2_check_triggered (FAULTS_FUNCTION_REALLOC, before);
	test_check_unsigned_eq (error, HTTP2_BRIDGE_ERROR_MEMORY, NULL);
	test_check_unsigned_eq (faults_http2_heads, 0, NULL);

	// a reader that failed keeps its error
	test_check_unsigned_eq (http2_response_reader_finish (reader), HTTP2_BRIDGE_ERROR_MEMORY, NULL);

	http2_response_reader_delete (reader);
	test_check_unsigned_eq (faults_watch_alive (), 0, "the buffers of the reader leaked");

}

static void faults_http2_reader (void) {

	char *value = faults_http2_value (FAULTS_HTTP2_VALUE_CHARACTER);

	char response[FAULTS_HTTP2_BLOCK_SIZE];
	const size_t size = faults_http2_response (response, value);

	faults_http2_reader_feed_failed (response, size, FAULTS_HTTP2_BRIDGE_INITIAL);
	faults_http2_reader_feed_failed (response, size, FAULTS_HTTP2_GROWN);

	// with memory the response is complete
	faults_http2_heads = 0;
	Http2ResponseReader *reader = http2_response_reader_create (&faults_http2_sink, false);
	test_check_ptr (reader);
	test_check_unsigned_eq (http2_response_reader_feed (reader, response, size), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_true (http2_response_reader_is_complete (reader));
	test_check_unsigned_eq (faults_http2_heads, 1, NULL);
	http2_response_reader_delete (reader);

	free (value);

}

static void faults_http2_bridge (void) {

	faults_http2_create_failed (faults_http2_writer_created, FAULTS_FUNCTION_CALLOC, FAULTS_ANY_SIZE, FAULTS_ANY_SIZE);
	test_check_true (faults_http2_writer_created ());

	faults_http2_writer_method ();
	faults_http2_writer_field ();
	faults_http2_writer_head ();
	faults_http2_writer_data ();

	faults_http2_create_failed (faults_http2_reader_created, FAULTS_FUNCTION_CALLOC, FAULTS_ANY_SIZE, FAULTS_ANY_SIZE);
	test_check_true (faults_http2_reader_created ());

	faults_http2_reader ();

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

// GET /faults, a response with the large header
static void faults_http2_large_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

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

static void faults_http2_server_start (FaultsHttp2Server *server) {

	(void) memset (faults_http2_response_value, FAULTS_HTTP2_RAW_CHARACTER, FAULTS_HTTP2_RESPONSE_VALUE_SIZE);
	faults_http2_response_value[FAULTS_HTTP2_RESPONSE_VALUE_SIZE] = '\0';

	Cerver *cerver = cerver_create_web ("faults-http2", FAULTS_HTTP2_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_THREADS);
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
		FAULTS_HTTP2_CLIENT_STREAM, block, size
	);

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
	faults_http2_server_start (&server);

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

#pragma endregion

void faults_tests_http2 (void) {

	(void) printf ("Testing FAULTS http2...\n");

	faults_http2_frame_parser ();

	faults_http2_hpack_create (faults_http2_decoder_created);
	faults_http2_hpack_create (faults_http2_encoder_created);
	faults_http2_hpack_decode ();
	faults_http2_hpack_encode ();

	faults_http2_bridge ();

	faults_http2_encoder_connection ();

	(void) printf ("Done!\n");

}
