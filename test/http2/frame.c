#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/frame.h>

#include "../test.h"
#include "http2.h"

// the frames that a parse keeps, and the bytes of their payloads
#define FRAME_TEST_MAX_FRAMES				(1 << 4)
#define FRAME_TEST_PAYLOADS_SIZE			(1 << 12)

#define FRAME_TEST_BUFFER_SIZE				(1 << 12)

// a stream of a client and a value that no table has
#define FRAME_TEST_STREAM					5
#define FRAME_TEST_UNKNOWN					0xEE

// a payload larger than the smallest limit, and the one of the largest frame of the tests
#define FRAME_TEST_LARGE_PAYLOAD			1000

// a value that an output must keep where nothing is written
#define FRAME_TEST_GUARD					0xA5

// what the parser reported
typedef struct FrameTestParse {

	unsigned int n_frames;
	Http2Frame frames[FRAME_TEST_MAX_FRAMES];
	Http2Error errors[FRAME_TEST_MAX_FRAMES];
	bool with_payload[FRAME_TEST_MAX_FRAMES];

	u8 payloads[FRAME_TEST_PAYLOADS_SIZE];
	size_t payloads_used;

	// stops the parser at the end of each frame
	bool stop_at_frame;

} FrameTestParse;

static int frame_test_on_frame (Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload) {

	FrameTestParse *parse = (FrameTestParse *) parser->data;

	test_check (parse->n_frames < FRAME_TEST_MAX_FRAMES, "too many frames");

	parse->frames[parse->n_frames] = *frame;
	parse->errors[parse->n_frames] = parser->error;
	parse->with_payload[parse->n_frames] = (payload != NULL);
	parse->n_frames += 1;

	if (payload) {
		test_check ((parse->payloads_used + frame->length) <= FRAME_TEST_PAYLOADS_SIZE, "too many bytes");
		(void) memcpy (parse->payloads + parse->payloads_used, payload, frame->length);
		parse->payloads_used += frame->length;
	}

	return parse->stop_at_frame ? 1 : 0;

}

// writes a frame with a payload of consecutive bytes from a first one; returns its bytes
static size_t frame_test_write (
	u8 *output, const u32 length, const u8 type, const u8 flags, const u32 stream_id, const u8 first
) {

	const Http2Frame frame = { length, type, flags, stream_id };
	http2_frame_header_write (output, &frame);

	for (u32 index = 0; index < length; index++) output[HTTP2_FRAME_HEADER_SIZE + index] = (u8) (first + index);

	return HTTP2_FRAME_HEADER_SIZE + length;

}

#pragma region strings

static void test_frame_strings (void) {

	test_check_str_eq (http2_frame_type_to_string (HTTP2_FRAME_TYPE_DATA), "DATA", NULL);
	test_check_str_eq (http2_frame_type_to_string (HTTP2_FRAME_TYPE_CONTINUATION), "CONTINUATION", NULL);
	test_check_str_eq (http2_frame_type_to_string (HTTP2_FRAME_TYPE_PRIORITY_UPDATE), "PRIORITY_UPDATE", NULL);
	test_check_str_eq (http2_frame_type_to_string (FRAME_TEST_UNKNOWN), "Unknown", NULL);

	test_check_true (http2_frame_type_is_known (HTTP2_FRAME_TYPE_SETTINGS));
	test_check_true (http2_frame_type_is_known (HTTP2_FRAME_TYPE_PRIORITY_UPDATE));
	test_check_false (http2_frame_type_is_known (FRAME_TEST_UNKNOWN));
	test_check_false (http2_frame_type_is_known (HTTP2_FRAME_TYPE_CONTINUATION + 1));

	test_check_str_eq (http2_error_to_string (HTTP2_ERROR_NO_ERROR), "NO_ERROR", NULL);
	test_check_str_eq (http2_error_to_string (HTTP2_ERROR_ENHANCE_YOUR_CALM), "ENHANCE_YOUR_CALM", NULL);
	test_check_str_eq (http2_error_to_string (HTTP2_ERROR_HTTP_1_1_REQUIRED), "HTTP_1_1_REQUIRED", NULL);
	test_check_str_eq (http2_error_to_string (FRAME_TEST_UNKNOWN), "Unknown", NULL);
	test_check_str_eq (
		http2_error_description (HTTP2_ERROR_COMPRESSION_ERROR), "The compression context of the headers is lost", NULL
	);

	test_check_str_eq (http2_error_description (FRAME_TEST_UNKNOWN), "Unknown", NULL);

	test_check_str_eq (http2_setting_to_string (HTTP2_SETTING_HEADER_TABLE_SIZE), "SETTINGS_HEADER_TABLE_SIZE", NULL);
	test_check_str_eq (
		http2_setting_to_string (HTTP2_SETTING_ENABLE_CONNECT_PROTOCOL), "SETTINGS_ENABLE_CONNECT_PROTOCOL", NULL
	);

	test_check_str_eq (http2_setting_to_string (FRAME_TEST_UNKNOWN), "Unknown", NULL);

	// the numbers of the registries
	test_check_unsigned_eq (HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0x8, NULL);
	test_check_unsigned_eq (HTTP2_FRAME_TYPE_PRIORITY_UPDATE, 0x10, NULL);
	test_check_unsigned_eq (HTTP2_ERROR_REFUSED_STREAM, 0x7, NULL);
	test_check_unsigned_eq (HTTP2_ERROR_HTTP_1_1_REQUIRED, 0xd, NULL);
	test_check_unsigned_eq (HTTP2_SETTING_MAX_HEADER_LIST_SIZE, 0x6, NULL);
	test_check_unsigned_eq (HTTP2_SETTING_NO_RFC7540_PRIORITIES, 0x9, NULL);

	test_check_unsigned_eq (strlen (HTTP2_CLIENT_PREFACE), HTTP2_CLIENT_PREFACE_SIZE, NULL);

}

#pragma endregion

#pragma region header

static void test_frame_header (void) {

	u8 header[HTTP2_FRAME_HEADER_SIZE + 1];
	(void) memset (header, FRAME_TEST_GUARD, sizeof (header));

	const Http2Frame frame = { 0x010203, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS, 0x0a0b0c0d };
	http2_frame_header_write (header, &frame);

	const u8 expected[HTTP2_FRAME_HEADER_SIZE] = { 0x01, 0x02, 0x03, 0x01, 0x04, 0x0a, 0x0b, 0x0c, 0x0d };
	test_check_int_eq (memcmp (header, expected, HTTP2_FRAME_HEADER_SIZE), 0, NULL);
	test_check_unsigned_eq (header[HTTP2_FRAME_HEADER_SIZE], FRAME_TEST_GUARD, NULL);

	Http2Frame read;
	http2_frame_header_read (header, &read);
	test_check_unsigned_eq (read.length, frame.length, NULL);
	test_check_unsigned_eq (read.type, frame.type, NULL);
	test_check_unsigned_eq (read.flags, frame.flags, NULL);
	test_check_unsigned_eq (read.stream_id, frame.stream_id, NULL);

	// the reserved bit of the stream is not written and is ignored when it is read
	const Http2Frame reserved = { 0, HTTP2_FRAME_TYPE_DATA, 0, 0xFFFFFFFFU };
	http2_frame_header_write (header, &reserved);
	test_check_unsigned_eq (header[5], 0x7f, NULL);

	header[5] = 0xff;
	http2_frame_header_read (header, &read);
	test_check_unsigned_eq (read.stream_id, HTTP2_STREAM_ID_MAX, NULL);

	// the largest frame
	const Http2Frame largest = { HTTP2_FRAME_MAX_SIZE, FRAME_TEST_UNKNOWN, 0xff, 1 };
	http2_frame_header_write (header, &largest);
	http2_frame_header_read (header, &read);
	test_check_unsigned_eq (read.length, HTTP2_FRAME_MAX_SIZE, NULL);
	test_check_unsigned_eq (read.type, FRAME_TEST_UNKNOWN, NULL);
	test_check_unsigned_eq (read.flags, 0xff, NULL);

}

static void test_frame_words (void) {

	u8 word[HTTP2_FRAME_WORD_SIZE + 1];
	(void) memset (word, FRAME_TEST_GUARD, sizeof (word));

	http2_frame_word_write (word, 0x01020304);
	const u8 expected[HTTP2_FRAME_WORD_SIZE] = { 0x01, 0x02, 0x03, 0x04 };
	test_check_int_eq (memcmp (word, expected, HTTP2_FRAME_WORD_SIZE), 0, NULL);
	test_check_unsigned_eq (word[HTTP2_FRAME_WORD_SIZE], FRAME_TEST_GUARD, NULL);
	test_check_unsigned_eq (http2_frame_word_read (word), 0x01020304, NULL);

	// two settings, one after the other
	u8 settings[(HTTP2_FRAME_SETTING_SIZE * 2) + 1];
	(void) memset (settings, FRAME_TEST_GUARD, sizeof (settings));

	http2_frame_setting_write (settings, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, 128);
	http2_frame_setting_write (settings + HTTP2_FRAME_SETTING_SIZE, HTTP2_SETTING_INITIAL_WINDOW_SIZE, 0x7FFFFFFF);

	const u8 expected_settings[HTTP2_FRAME_SETTING_SIZE * 2] = {
		0x00, 0x03, 0x00, 0x00, 0x00, 0x80, 0x00, 0x04, 0x7f, 0xff, 0xff, 0xff
	};

	test_check_int_eq (memcmp (settings, expected_settings, sizeof (expected_settings)), 0, NULL);
	test_check_unsigned_eq (settings[HTTP2_FRAME_SETTING_SIZE * 2], FRAME_TEST_GUARD, NULL);

	u16 setting = 0;
	u32 value = 0;
	http2_frame_setting_read (settings, 0, &setting, &value);
	test_check_unsigned_eq (setting, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, NULL);
	test_check_unsigned_eq (value, 128, NULL);

	http2_frame_setting_read (settings, 1, &setting, &value);
	test_check_unsigned_eq (setting, HTTP2_SETTING_INITIAL_WINDOW_SIZE, NULL);
	test_check_unsigned_eq (value, 0x7FFFFFFF, NULL);

}

static Http2Error frame_test_check (const u32 length, const u8 type, const u8 flags, const u32 stream_id) {

	const Http2Frame frame = { length, type, flags, stream_id };

	return http2_frame_check (&frame, HTTP2_FRAME_DEFAULT_MAX_SIZE);

}

// the sizes of each type of frame (RFC 9113 section 6)
static void test_frame_check_sizes (void) {

	// the limit of the payload, for any type
	test_check_unsigned_eq (
		frame_test_check (HTTP2_FRAME_DEFAULT_MAX_SIZE, HTTP2_FRAME_TYPE_DATA, 0, FRAME_TEST_STREAM), HTTP2_ERROR_NO_ERROR, NULL
	);

	test_check_unsigned_eq (
		frame_test_check (HTTP2_FRAME_DEFAULT_MAX_SIZE + 1, HTTP2_FRAME_TYPE_DATA, 0, FRAME_TEST_STREAM),
		HTTP2_ERROR_FRAME_SIZE_ERROR, NULL
	);

	test_check_unsigned_eq (
		frame_test_check (HTTP2_FRAME_DEFAULT_MAX_SIZE + 1, FRAME_TEST_UNKNOWN, 0, 0), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL
	);

	test_check_unsigned_eq (frame_test_check (0, HTTP2_FRAME_TYPE_DATA, 0, FRAME_TEST_STREAM), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (0, HTTP2_FRAME_TYPE_HEADERS, 0, FRAME_TEST_STREAM), HTTP2_ERROR_NO_ERROR, NULL);

	test_check_unsigned_eq (frame_test_check (5, HTTP2_FRAME_TYPE_PRIORITY, 0, FRAME_TEST_STREAM), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (4, HTTP2_FRAME_TYPE_PRIORITY, 0, FRAME_TEST_STREAM), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (6, HTTP2_FRAME_TYPE_PRIORITY, 0, FRAME_TEST_STREAM), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);

	test_check_unsigned_eq (frame_test_check (4, HTTP2_FRAME_TYPE_RST_STREAM, 0, FRAME_TEST_STREAM), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (3, HTTP2_FRAME_TYPE_RST_STREAM, 0, FRAME_TEST_STREAM), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (5, HTTP2_FRAME_TYPE_RST_STREAM, 0, FRAME_TEST_STREAM), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);

	test_check_unsigned_eq (frame_test_check (0, HTTP2_FRAME_TYPE_SETTINGS, 0, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (12, HTTP2_FRAME_TYPE_SETTINGS, 0, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (7, HTTP2_FRAME_TYPE_SETTINGS, 0, 0), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (0, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (
		frame_test_check (6, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL
	);

	test_check_unsigned_eq (frame_test_check (8, HTTP2_FRAME_TYPE_PING, 0, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (7, HTTP2_FRAME_TYPE_PING, 0, 0), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (9, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);

	test_check_unsigned_eq (frame_test_check (8, HTTP2_FRAME_TYPE_GOAWAY, 0, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (100, HTTP2_FRAME_TYPE_GOAWAY, 0, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (7, HTTP2_FRAME_TYPE_GOAWAY, 0, 0), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);

	test_check_unsigned_eq (frame_test_check (4, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (4, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, FRAME_TEST_STREAM), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (3, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 0), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (5, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 0), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);

	test_check_unsigned_eq (frame_test_check (4, HTTP2_FRAME_TYPE_PRIORITY_UPDATE, 0, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (3, HTTP2_FRAME_TYPE_PRIORITY_UPDATE, 0, 0), HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);

	// a type that is not known has any size
	test_check_unsigned_eq (frame_test_check (3, FRAME_TEST_UNKNOWN, 0xff, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (frame_test_check (3, FRAME_TEST_UNKNOWN, 0xff, FRAME_TEST_STREAM), HTTP2_ERROR_NO_ERROR, NULL);

}

// the frames of a stream and the ones of the connection
static void test_frame_check_streams (void) {

	static const u8 of_stream[] = {
		HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_TYPE_PRIORITY, HTTP2_FRAME_TYPE_RST_STREAM,
		HTTP2_FRAME_TYPE_PUSH_PROMISE, HTTP2_FRAME_TYPE_CONTINUATION
	};

	static const u32 of_stream_sizes[] = { 0, 0, HTTP2_FRAME_PRIORITY_SIZE, HTTP2_FRAME_WORD_SIZE, HTTP2_FRAME_WORD_SIZE, 0 };

	for (size_t index = 0; index < sizeof (of_stream); index++) {
		test_check_unsigned_eq (
			frame_test_check (of_stream_sizes[index], of_stream[index], 0, 0), HTTP2_ERROR_PROTOCOL_ERROR, NULL
		);

		test_check_unsigned_eq (
			frame_test_check (of_stream_sizes[index], of_stream[index], 0, FRAME_TEST_STREAM), HTTP2_ERROR_NO_ERROR, NULL
		);
	}

	static const u8 of_connection[] = {
		HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_TYPE_GOAWAY, HTTP2_FRAME_TYPE_PRIORITY_UPDATE
	};

	static const u32 of_connection_sizes[] = { 0, HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_GOAWAY_MIN_SIZE, HTTP2_FRAME_WORD_SIZE };

	for (size_t index = 0; index < sizeof (of_connection); index++) {
		test_check_unsigned_eq (
			frame_test_check (of_connection_sizes[index], of_connection[index], 0, FRAME_TEST_STREAM),
			HTTP2_ERROR_PROTOCOL_ERROR, NULL
		);

		test_check_unsigned_eq (
			frame_test_check (of_connection_sizes[index], of_connection[index], 0, 0), HTTP2_ERROR_NO_ERROR, NULL
		);
	}

	// only the size of a PRIORITY frame of a stream is an error of its stream
	const Http2Frame priority = { 4, HTTP2_FRAME_TYPE_PRIORITY, 0, FRAME_TEST_STREAM };
	test_check_true (http2_frame_error_is_of_stream (&priority));

	const Http2Frame priority_connection = { 4, HTTP2_FRAME_TYPE_PRIORITY, 0, 0 };
	test_check_false (http2_frame_error_is_of_stream (&priority_connection));

	const Http2Frame reset = { 3, HTTP2_FRAME_TYPE_RST_STREAM, 0, FRAME_TEST_STREAM };
	test_check_false (http2_frame_error_is_of_stream (&reset));

}

#pragma endregion

#pragma region payload

// the data of a frame, without its padding and its priority
static void test_frame_data (void) {

	const u8 payload[] = { 0x03, 0x61, 0x62, 0x63, 0x64, 0x65, 0x00, 0x00, 0x00 };
	const u8 *data = NULL;
	size_t length = FRAME_TEST_GUARD;

	// without flags the whole payload is the data
	const Http2Frame plain = { sizeof (payload), HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_END_STREAM, FRAME_TEST_STREAM };
	test_check_true (http2_frame_data (&plain, payload, &data, &length));
	test_check (data == payload, NULL);
	test_check_unsigned_eq (length, sizeof (payload), NULL);

	// padded: the first byte is the length of the padding at the end
	const Http2Frame padded = { sizeof (payload), HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_PADDED, FRAME_TEST_STREAM };
	test_check_true (http2_frame_data (&padded, payload, &data, &length));
	test_check (data == (payload + 1), NULL);
	test_check_unsigned_eq (length, 5, NULL);

	// a padding as long as what is left of the payload leaves no data
	const u8 all_padding[] = { 0x02, 0x00, 0x00 };
	const Http2Frame all = { sizeof (all_padding), HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_PADDED, FRAME_TEST_STREAM };
	test_check_true (http2_frame_data (&all, all_padding, &data, &length));
	test_check_unsigned_eq (length, 0, NULL);

	// only the byte of the length of a padding of 0
	const u8 only_length[] = { 0x00 };
	const Http2Frame alone = { sizeof (only_length), HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_PADDED, FRAME_TEST_STREAM };
	test_check_true (http2_frame_data (&alone, only_length, &data, &length));
	test_check (data == (only_length + 1), NULL);
	test_check_unsigned_eq (length, 0, NULL);

	// a frame without a payload, as the parser gives the last DATA frame of a stream: its data is empty, and it
	// is not an error (it was one: the frame and a padding that is not valid both returned NULL)
	const Http2Frame last = { 0, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_END_STREAM, FRAME_TEST_STREAM };
	data = payload;
	length = FRAME_TEST_GUARD;
	test_check_true (http2_frame_data (&last, NULL, &data, &length));
	test_check_null_ptr (data);
	test_check_unsigned_eq (length, 0, NULL);

	const Http2Frame last_headers = { 0, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS, FRAME_TEST_STREAM };
	length = FRAME_TEST_GUARD;
	test_check_true (http2_frame_data (&last_headers, NULL, &data, &length));
	test_check_unsigned_eq (length, 0, NULL);

	// a padding longer than what is left is a protocol error, and the outputs are not written
	const u8 too_long[] = { 0x03, 0x00, 0x00 };
	const Http2Frame longer = { sizeof (too_long), HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_PADDED, FRAME_TEST_STREAM };
	data = payload;
	length = FRAME_TEST_GUARD;
	test_check_false (http2_frame_data (&longer, too_long, &data, &length));
	test_check (data == payload, NULL);
	test_check_unsigned_eq (length, FRAME_TEST_GUARD, NULL);

	// a padded frame without the byte of its length
	const Http2Frame empty = { 0, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_PADDED, FRAME_TEST_STREAM };
	test_check_false (http2_frame_data (&empty, NULL, &data, &length));

	// the priority of a HEADERS frame: 5 bytes before its fragment, after the length of the padding
	const u8 headers[] = { 0x01, 0x80, 0x00, 0x00, 0x03, 0x10, 0x82, 0x86, 0x00 };
	const Http2Frame prioritized = {
		sizeof (headers), HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_PADDED | HTTP2_FRAME_FLAG_PRIORITY, FRAME_TEST_STREAM
	};

	test_check_true (http2_frame_data (&prioritized, headers, &data, &length));
	test_check (data == (headers + 6), NULL);
	test_check_unsigned_eq (length, 2, NULL);

	// a HEADERS frame shorter than its priority
	const Http2Frame shorter = { 4, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_PRIORITY, FRAME_TEST_STREAM };
	test_check_false (http2_frame_data (&shorter, headers, &data, &length));

	// the flag of the priority means nothing in a DATA frame
	const Http2Frame data_priority = { sizeof (payload), HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_PRIORITY, FRAME_TEST_STREAM };
	test_check_true (http2_frame_data (&data_priority, payload, &data, &length));
	test_check (data == payload, NULL);
	test_check_unsigned_eq (length, sizeof (payload), NULL);

}

#pragma endregion

#pragma region parser

// some frames of a connection, one after the other: SETTINGS, its ACK, HEADERS, DATA, PING, an unknown one and
// an empty DATA; returns their bytes
static size_t frame_test_frames (u8 *output) {

	size_t size = 0;

	size += frame_test_write (output + size, HTTP2_FRAME_SETTING_SIZE * 2, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, 0x10);
	size += frame_test_write (output + size, 0, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, 0);
	size += frame_test_write (output + size, 20, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS, 1, 0x20);
	size += frame_test_write (output + size, FRAME_TEST_LARGE_PAYLOAD, HTTP2_FRAME_TYPE_DATA, 0, 1, 0x30);
	size += frame_test_write (output + size, HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, 0, 0, 0x40);
	size += frame_test_write (output + size, 3, FRAME_TEST_UNKNOWN, 0xff, FRAME_TEST_STREAM, 0x50);
	size += frame_test_write (output + size, 0, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_END_STREAM, 1, 0);

	return size;

}

#define FRAME_TEST_FRAMES					7

static void frame_test_check_frames (const FrameTestParse *parse, const u8 *frames, const size_t size) {

	test_check_unsigned_eq (parse->n_frames, FRAME_TEST_FRAMES, NULL);

	// the frames and their payloads are the ones that were written, in their order
	size_t position = 0;
	size_t payload_position = 0;
	for (unsigned int index = 0; index < parse->n_frames; index++) {
		Http2Frame expected;
		http2_frame_header_read (frames + position, &expected);

		test_check_unsigned_eq (parse->frames[index].length, expected.length, NULL);
		test_check_unsigned_eq (parse->frames[index].type, expected.type, NULL);
		test_check_unsigned_eq (parse->frames[index].flags, expected.flags, NULL);
		test_check_unsigned_eq (parse->frames[index].stream_id, expected.stream_id, NULL);
		test_check_unsigned_eq (parse->errors[index], HTTP2_ERROR_NO_ERROR, NULL);
		test_check_bool_eq (parse->with_payload[index], expected.length != 0, NULL);

		test_check_int_eq (
			memcmp (parse->payloads + payload_position, frames + position + HTTP2_FRAME_HEADER_SIZE, expected.length), 0, NULL
		);

		position += HTTP2_FRAME_HEADER_SIZE + expected.length;
		payload_position += expected.length;
	}

	test_check_unsigned_eq (position, size, NULL);

}

// the frames in pieces of every size, from one byte each to all at once
static void test_frame_parser_pieces (void) {

	u8 frames[FRAME_TEST_BUFFER_SIZE];
	const size_t size = frame_test_frames (frames);

	for (size_t piece = 1; piece <= size; piece++) {
		FrameTestParse parse;
		(void) memset (&parse, 0, sizeof (FrameTestParse));

		Http2FrameParser parser;
		http2_frame_parser_init (&parser, frame_test_on_frame, &parse, HTTP2_FRAME_DEFAULT_MAX_SIZE);

		for (size_t position = 0; position < size; position += piece) {
			const size_t length = ((size - position) < piece) ? (size - position) : piece;
			test_check_unsigned_eq (http2_frame_parser_execute (&parser, frames + position, length), length, NULL);
		}

		test_check_unsigned_eq (parser.error, HTTP2_ERROR_NO_ERROR, NULL);
		frame_test_check_frames (&parse, frames, size);

		http2_frame_parser_end (&parser);
	}

}

// a handler that stops the parser gets the next frame when the parser goes on
static void test_frame_parser_stop (void) {

	u8 frames[FRAME_TEST_BUFFER_SIZE];
	const size_t size = frame_test_frames (frames);

	FrameTestParse parse;
	(void) memset (&parse, 0, sizeof (FrameTestParse));
	parse.stop_at_frame = true;

	Http2FrameParser parser;
	http2_frame_parser_init (&parser, frame_test_on_frame, &parse, HTTP2_FRAME_DEFAULT_MAX_SIZE);

	size_t position = 0;
	unsigned int stops = 0;
	while (position < size) {
		position += http2_frame_parser_execute (&parser, frames + position, size - position);

		test_check_true (parser.stopped);
		stops += 1;
		test_check_unsigned_eq (parse.n_frames, stops, NULL);

		parser.stopped = false;
	}

	frame_test_check_frames (&parse, frames, size);

	http2_frame_parser_end (&parser);

}

// a frame that is not valid stops the parser at its header, with the error of the connection
static void test_frame_parser_errors (void) {

	u8 frames[FRAME_TEST_BUFFER_SIZE];
	size_t size = frame_test_write (frames, HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, 0, 0, 0);
	const size_t first = size;
	size += frame_test_write (frames + size, 7, HTTP2_FRAME_TYPE_PING, 0, 0, 0);
	size += frame_test_write (frames + size, HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, 0, 0, 0);

	FrameTestParse parse;
	(void) memset (&parse, 0, sizeof (FrameTestParse));

	Http2FrameParser parser;
	http2_frame_parser_init (&parser, frame_test_on_frame, &parse, HTTP2_FRAME_DEFAULT_MAX_SIZE);

	test_check_unsigned_eq (http2_frame_parser_execute (&parser, frames, size), first + HTTP2_FRAME_HEADER_SIZE, NULL);
	test_check_unsigned_eq (parser.error, HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);
	test_check_false (parser.error_of_stream);
	test_check_unsigned_eq (parse.n_frames, 1, NULL);
	test_check_unsigned_eq (parser.frame.length, 7, NULL);

	// it does not take more bytes
	test_check_unsigned_eq (http2_frame_parser_execute (&parser, frames, size), 0, NULL);

	http2_frame_parser_end (&parser);

	// a frame larger than the limit, and a frame of a stream in the connection
	(void) memset (&parse, 0, sizeof (FrameTestParse));
	http2_frame_parser_init (&parser, frame_test_on_frame, &parse, FRAME_TEST_LARGE_PAYLOAD - 1);
	size = frame_test_write (frames, FRAME_TEST_LARGE_PAYLOAD, HTTP2_FRAME_TYPE_DATA, 0, 1, 0);
	test_check_unsigned_eq (http2_frame_parser_execute (&parser, frames, size), HTTP2_FRAME_HEADER_SIZE, NULL);
	test_check_unsigned_eq (parser.error, HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);
	test_check_unsigned_eq (parse.n_frames, 0, NULL);
	http2_frame_parser_end (&parser);

	// a PRIORITY frame larger than the limit is an error of the connection, never one of its stream
	http2_frame_parser_init (&parser, frame_test_on_frame, &parse, FRAME_TEST_LARGE_PAYLOAD - 1);
	size = frame_test_write (frames, FRAME_TEST_LARGE_PAYLOAD, HTTP2_FRAME_TYPE_PRIORITY, 0, FRAME_TEST_STREAM, 0);
	test_check_unsigned_eq (http2_frame_parser_execute (&parser, frames, size), HTTP2_FRAME_HEADER_SIZE, NULL);
	test_check_unsigned_eq (parser.error, HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);
	test_check_false (parser.error_of_stream);
	test_check_unsigned_eq (parse.n_frames, 0, NULL);
	http2_frame_parser_end (&parser);

	http2_frame_parser_init (&parser, frame_test_on_frame, &parse, HTTP2_FRAME_DEFAULT_MAX_SIZE);
	size = frame_test_write (frames, 0, HTTP2_FRAME_TYPE_HEADERS, 0, 0, 0);
	test_check_unsigned_eq (http2_frame_parser_execute (&parser, frames, size), HTTP2_FRAME_HEADER_SIZE, NULL);
	test_check_unsigned_eq (parser.error, HTTP2_ERROR_PROTOCOL_ERROR, NULL);
	test_check_unsigned_eq (parse.n_frames, 0, NULL);
	http2_frame_parser_end (&parser);

	// nothing to do without a parser or without bytes
	test_check_unsigned_eq (http2_frame_parser_execute (NULL, frames, size), 0, NULL);
	http2_frame_parser_init (&parser, frame_test_on_frame, &parse, HTTP2_FRAME_DEFAULT_MAX_SIZE);
	test_check_unsigned_eq (http2_frame_parser_execute (&parser, NULL, size), 0, NULL);
	test_check_unsigned_eq (http2_frame_parser_execute (&parser, frames, 0), 0, NULL);
	http2_frame_parser_end (&parser);
	http2_frame_parser_end (NULL);

}

// a PRIORITY frame of a size that is not valid only fails its stream: the handler gets it with its error and
// without its payload, and the frames after it are parsed, in pieces of every size
static void test_frame_parser_stream_error (void) {

	u8 frames[FRAME_TEST_BUFFER_SIZE];
	size_t size = frame_test_write (frames, HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, 0, 0, 0x10);
	size += frame_test_write (frames + size, HTTP2_FRAME_PRIORITY_SIZE + 2, HTTP2_FRAME_TYPE_PRIORITY, 0, FRAME_TEST_STREAM, 0x20);
	size += frame_test_write (frames + size, HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0, 0x30);

	for (size_t piece = 1; piece <= size; piece++) {
		FrameTestParse parse;
		(void) memset (&parse, 0, sizeof (FrameTestParse));

		Http2FrameParser parser;
		http2_frame_parser_init (&parser, frame_test_on_frame, &parse, HTTP2_FRAME_DEFAULT_MAX_SIZE);

		for (size_t position = 0; position < size; position += piece) {
			const size_t length = ((size - position) < piece) ? (size - position) : piece;
			test_check_unsigned_eq (http2_frame_parser_execute (&parser, frames + position, length), length, NULL);
		}

		test_check_unsigned_eq (parser.error, HTTP2_ERROR_NO_ERROR, NULL);
		test_check_false (parser.error_of_stream);
		test_check_unsigned_eq (parse.n_frames, 3, NULL);

		test_check_unsigned_eq (parse.frames[1].type, HTTP2_FRAME_TYPE_PRIORITY, NULL);
		test_check_unsigned_eq (parse.frames[1].stream_id, FRAME_TEST_STREAM, NULL);
		test_check_unsigned_eq (parse.errors[1], HTTP2_ERROR_FRAME_SIZE_ERROR, NULL);
		test_check_false (parse.with_payload[1]);

		test_check_unsigned_eq (parse.frames[2].flags, HTTP2_FRAME_FLAG_ACK, NULL);
		test_check_unsigned_eq (parse.errors[2], HTTP2_ERROR_NO_ERROR, NULL);

		// only the payloads of the two PING frames
		test_check_unsigned_eq (parse.payloads_used, HTTP2_FRAME_PING_SIZE * 2, NULL);
		test_check_unsigned_eq (parse.payloads[0], 0x10, NULL);
		test_check_unsigned_eq (parse.payloads[HTTP2_FRAME_PING_SIZE], 0x30, NULL);

		http2_frame_parser_end (&parser);
	}

}

#pragma endregion

void http2_tests_frame (void) {

	(void) printf ("\nTesting HTTP/2 frame...\n");

	test_run (test_frame_strings);

	test_run (test_frame_header);
	test_run (test_frame_words);
	test_run (test_frame_check_sizes);
	test_run (test_frame_check_streams);

	test_run (test_frame_data);

	test_run (test_frame_parser_pieces);
	test_run (test_frame_parser_stop);
	test_run (test_frame_parser_errors);
	test_run (test_frame_parser_stream_error);

	(void) printf ("Done!\n");

}
