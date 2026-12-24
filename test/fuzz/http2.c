#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/frame.h>

// the bytes that a connection of HTTP/2 receives, to the parser of its frames: the first byte selects the
// largest payload (its low bits) and after how many frames the handler stops the parser (its high bits),
// the next ones are the sizes of the pieces, used in turns; the frames that the handler gets must be the same
// when the bytes come in those pieces, whole, and one by one

#define FUZZ_HTTP2_HEADER_SIZE				5
#define FUZZ_HTTP2_PIECES					(FUZZ_HTTP2_HEADER_SIZE - 1)

#define FUZZ_HTTP2_MAX_SIZE_MASK			0x07
#define FUZZ_HTTP2_STOP_SHIFT				3

#define FUZZ_HTTP2_ONE_BYTE					1

#define FUZZ_HTTP2_MAX_SIZES				8

static const u32 fuzz_http2_max_sizes[FUZZ_HTTP2_MAX_SIZES] = {
	0, 1, HTTP2_FRAME_PRIORITY_SIZE, HTTP2_FRAME_PING_SIZE, 64, 1024,
	HTTP2_FRAME_DEFAULT_MAX_SIZE, HTTP2_FRAME_MAX_SIZE
};

// FNV-1a, over everything that the handler gets
#define FUZZ_HTTP2_HASH_START				0xcbf29ce484222325ULL
#define FUZZ_HTTP2_HASH_PRIME				0x100000001b3ULL

// what the handler got: the frames, and what each one has
typedef struct FuzzHttp2Log {

	u64 hash;
	size_t frames;

	// the handler stops the parser at each multiple of this, 0 never
	size_t stop_every;

	// the bytes that the parser took, until an error of the connection stopped it
	size_t parsed;

	// the error that stopped it
	Http2Error error;

} FuzzHttp2Log;

static void fuzz_http2_hash (FuzzHttp2Log *log, const u8 *bytes, const size_t size) {

	for (size_t index = 0; index < size; index++) {
		log->hash = (log->hash ^ bytes[index]) * FUZZ_HTTP2_HASH_PRIME;
	}

}

static void fuzz_http2_hash_value (FuzzHttp2Log *log, const u64 value) {

	fuzz_http2_hash (log, (const u8 *) &value, sizeof (u64));

}

// the data of a DATA or a HEADERS frame, without its padding and its priority
static void fuzz_http2_data (FuzzHttp2Log *log, const Http2Frame *frame, const u8 *payload) {

	size_t length = 0;
	const u8 *data = NULL;
	const bool found = http2_frame_data (frame, payload, &data, &length);

	fuzz_http2_hash_value (log, found ? 1 : 0);
	fuzz_http2_hash_value (log, (found && data) ? (u64) (data - payload) : 0);
	fuzz_http2_hash_value (log, length);

	if (found && data) fuzz_http2_hash (log, data, length);

}

static void fuzz_http2_settings (FuzzHttp2Log *log, const Http2Frame *frame, const u8 *payload) {

	const unsigned int count = frame->length / HTTP2_FRAME_SETTING_SIZE;
	for (unsigned int index = 0; index < count; index++) {
		u16 setting = 0;
		u32 value = 0;
		http2_frame_setting_read (payload, index, &setting, &value);

		fuzz_http2_hash_value (log, setting);
		fuzz_http2_hash_value (log, value);
	}

}

static void fuzz_http2_payload (FuzzHttp2Log *log, const Http2Frame *frame, const u8 *payload) {

	// every byte of the payload is read, so the sanitizers catch a payload shorter than its length
	fuzz_http2_hash (log, payload, frame->length);

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_DATA:
		case HTTP2_FRAME_TYPE_HEADERS:
			fuzz_http2_data (log, frame, payload);
			break;

		case HTTP2_FRAME_TYPE_SETTINGS: fuzz_http2_settings (log, frame, payload); break;

		default: break;
	}

}

static int fuzz_http2_on_frame (Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload) {

	FuzzHttp2Log *log = (FuzzHttp2Log *) parser->data;

	// the parser checked the frame: only the error of a stream reaches the handler
	if (parser->error && !parser->error_of_stream) abort ();
	if (http2_frame_check (frame, parser->max_size) != parser->error) abort ();

	// a payload is NULL when it is empty, or for the error of a stream
	if ((payload == NULL) != (!frame->length || parser->error_of_stream)) abort ();

	log->frames += 1;

	fuzz_http2_hash_value (log, frame->length);
	fuzz_http2_hash_value (log, frame->type);
	fuzz_http2_hash_value (log, frame->flags);
	fuzz_http2_hash_value (log, frame->stream_id);
	fuzz_http2_hash_value (log, (u64) parser->error);

	if (payload) fuzz_http2_payload (log, frame, payload);

	return (log->stop_every && !(log->frames % log->stop_every)) ? 1 : 0;

}

// a piece in a buffer of its exact size, that the handler resumes after it stops the parser;
// returns false when the parser stopped with an error of the connection
static bool fuzz_http2_piece (Http2FrameParser *parser, const uint8_t *data, const size_t length) {

	u8 *piece = (u8 *) malloc (length);
	if (!piece) abort ();
	(void) memcpy (piece, data, length);

	size_t parsed = 0;
	bool works = true;
	while (works && (parsed < length)) {
		parsed += http2_frame_parser_execute (parser, piece + parsed, length - parsed);

		if (parser->stopped) parser->stopped = false;

		else works = (parsed == length);
	}

	free (piece);

	((FuzzHttp2Log *) parser->data)->parsed += parsed;

	return works;

}

// the bytes after the header, in pieces whose sizes come in turns; 0 is the whole bytes
static void fuzz_http2_parse (
	const uint8_t *data, const size_t size, const size_t *pieces, const size_t stop_every,
	FuzzHttp2Log *log
) {

	(void) memset (log, 0, sizeof (FuzzHttp2Log));
	log->hash = FUZZ_HTTP2_HASH_START;
	log->stop_every = stop_every;

	Http2FrameParser parser;
	http2_frame_parser_init (&parser, fuzz_http2_on_frame, log, fuzz_http2_max_sizes[data[0] & FUZZ_HTTP2_MAX_SIZE_MASK]);

	size_t position = FUZZ_HTTP2_HEADER_SIZE;
	bool works = true;
	for (size_t turn = 0; works && (position < size); turn++) {
		const size_t piece = pieces ? pieces[turn % FUZZ_HTTP2_PIECES] : (size - position);
		const size_t length = ((size - position) < piece) ? (size - position) : piece;

		works = fuzz_http2_piece (&parser, data + position, length);

		position += length;
	}

	log->error = parser.error;

	http2_frame_parser_end (&parser);

}

// the frames and the bytes that the parser must take, walked here without it: every frame that is complete,
// until one whose header has an error of the connection, whose header it takes
static void fuzz_http2_expected (
	const uint8_t *data, const size_t size, const u32 max_size, size_t *frames, size_t *parsed
) {

	*frames = 0;
	*parsed = size;

	size_t position = 0;
	bool works = true;
	while (works && ((size - position) >= HTTP2_FRAME_HEADER_SIZE)) {
		Http2Frame frame;
		http2_frame_header_read (data + position, &frame);

		const bool connection_error = (http2_frame_check (&frame, max_size) != HTTP2_ERROR_NO_ERROR)
			&& !((frame.length <= max_size) && http2_frame_error_is_of_stream (&frame));

		if (connection_error) {
			*parsed = position + HTTP2_FRAME_HEADER_SIZE;
			works = false;
		}

		else if ((size - position - HTTP2_FRAME_HEADER_SIZE) >= frame.length) {
			*frames += 1;
			position += HTTP2_FRAME_HEADER_SIZE + frame.length;
		}

		else works = false;
	}

}

static bool fuzz_http2_logs_equal (const FuzzHttp2Log *first, const FuzzHttp2Log *second) {

	return (first->frames == second->frames) && (first->hash == second->hash)
		&& (first->parsed == second->parsed) && (first->error == second->error);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < FUZZ_HTTP2_HEADER_SIZE) return 0;

	size_t pieces[FUZZ_HTTP2_PIECES];
	for (size_t index = 0; index < FUZZ_HTTP2_PIECES; index++) {
		pieces[index] = (size_t) data[index + 1] + FUZZ_HTTP2_ONE_BYTE;
	}

	const size_t one_by_one[FUZZ_HTTP2_PIECES] = {
		FUZZ_HTTP2_ONE_BYTE, FUZZ_HTTP2_ONE_BYTE, FUZZ_HTTP2_ONE_BYTE, FUZZ_HTTP2_ONE_BYTE
	};

	const size_t stop_every = data[0] >> FUZZ_HTTP2_STOP_SHIFT;

	FuzzHttp2Log in_pieces;
	FuzzHttp2Log whole;
	FuzzHttp2Log bytes;

	fuzz_http2_parse (data, size, pieces, stop_every, &in_pieces);
	fuzz_http2_parse (data, size, NULL, stop_every, &whole);
	fuzz_http2_parse (data, size, one_by_one, stop_every, &bytes);

	if (!fuzz_http2_logs_equal (&whole, &in_pieces) || !fuzz_http2_logs_equal (&whole, &bytes)) abort ();

	size_t expected_frames = 0;
	size_t expected_parsed = 0;
	fuzz_http2_expected (
		data + FUZZ_HTTP2_HEADER_SIZE, size - FUZZ_HTTP2_HEADER_SIZE,
		fuzz_http2_max_sizes[data[0] & FUZZ_HTTP2_MAX_SIZE_MASK], &expected_frames, &expected_parsed
	);

	if ((whole.frames != expected_frames) || (whole.parsed != expected_parsed)) abort ();

	return 0;

}
