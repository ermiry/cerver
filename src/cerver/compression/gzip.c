#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/compression/deflate.h"
#include "cerver/compression/gzip.h"
#include "cerver/compression/inflate.h"
#include "cerver/compression/internal.h"

#define GZIP_MAGIC_FIRST				0x1F
#define GZIP_MAGIC_SECOND				0x8B
#define GZIP_METHOD_DEFLATE				8

// the header has a CRC of its bytes, extra bytes, a name and a comment
#define GZIP_FLAG_HEADER_CRC			0x02
#define GZIP_FLAG_EXTRA					0x04
#define GZIP_FLAG_NAME					0x08
#define GZIP_FLAG_COMMENT				0x10
#define GZIP_FLAG_RESERVED				0xE0

// the compressor used its slowest level, or its fastest one
#define GZIP_EXTRA_FLAGS_BEST			2
#define GZIP_EXTRA_FLAGS_FAST			4
#define GZIP_FAST_LEVEL					1

#define GZIP_SYSTEM_UNIX				3

// where each field of the fixed header is
#define GZIP_HEADER_METHOD				2
#define GZIP_HEADER_FLAGS				3
#define GZIP_HEADER_EXTRA_FLAGS			8
#define GZIP_HEADER_SYSTEM				9

#define GZIP_EXTRA_LENGTH_SIZE			2
#define GZIP_HEADER_CRC_SIZE			2
#define GZIP_HEADER_CRC_MASK			0xFFFF
#define GZIP_WORD_SIZE					4

// the smallest window of the compressor of a member
#define GZIP_MIN_WINDOW_BITS			9
#define GZIP_MEMORY_LEVEL_BASE			7

// what a decompressor of gzip reads next
typedef enum GzipState {

	GZIP_STATE_HEADER			= 0,
	GZIP_STATE_EXTRA_LENGTH		= 1,
	GZIP_STATE_EXTRA			= 2,
	GZIP_STATE_NAME				= 3,
	GZIP_STATE_COMMENT			= 4,
	GZIP_STATE_HEADER_CRC		= 5,
	GZIP_STATE_BODY				= 6,
	GZIP_STATE_TRAILER			= 7,
	GZIP_STATE_END				= 8,
	GZIP_STATE_FAILED			= 9

} GzipState;

struct CerverGzipInflate {

	GzipState state;
	CerverInflateResult failure;
	// the flags of the header
	u8 flags;
	// the bytes of the field that is being read, the ones that it has, and their value
	u32 field_size;
	u32 field_count;
	u32 field_value;
	// the CRC-32 of the header, and the one and the size of the content
	u32 header_crc;
	u32 crc;
	u32 size;
	u8 trailer[CERVER_GZIP_TRAILER_SIZE];
	CerverInflate inflate;

};

#pragma region compress

size_t cerver_gzip_bound (const size_t length) {

	return cerver_deflate_bound (length) + CERVER_GZIP_HEADER_SIZE + CERVER_GZIP_TRAILER_SIZE;

}

static void gzip_write_word (u8 *output, u32 value) {

	for (unsigned int index = 0; index < GZIP_WORD_SIZE; index++) {
		output[index] = (u8) (value & DEFLATE_BYTE_MASK);
		value >>= DEFLATE_BYTE_BITS;
	}

}

static u32 gzip_read_word (const u8 *input) {

	u32 value = 0;

	for (unsigned int index = GZIP_WORD_SIZE; index > 0; index--) {
		value = (value << DEFLATE_BYTE_BITS) | input[index - 1];
	}

	return value;

}

static u8 gzip_extra_flags (const int level) {

	u8 flags = 0;

	if (level == CERVER_DEFLATE_MAX_LEVEL) flags = GZIP_EXTRA_FLAGS_BEST;
	else if (level <= GZIP_FAST_LEVEL) flags = GZIP_EXTRA_FLAGS_FAST;

	return flags;

}

// no time, no name and no comment: the same content always gives the same member
static void gzip_write_header (u8 *output, const int level) {

	(void) memset (output, 0, CERVER_GZIP_HEADER_SIZE);

	output[0] = GZIP_MAGIC_FIRST;
	output[1] = GZIP_MAGIC_SECOND;
	output[GZIP_HEADER_METHOD] = GZIP_METHOD_DEFLATE;
	output[GZIP_HEADER_EXTRA_FLAGS] = gzip_extra_flags (level);
	output[GZIP_HEADER_SYSTEM] = GZIP_SYSTEM_UNIX;

}

// the bits of the smallest window that is as big as the content: a match reaches a little less than it,
// so the bytes at the two ends of a content of that size are not copies of each other
static u8 gzip_window_bits (const size_t length) {

	u8 bits = GZIP_MIN_WINDOW_BITS;

	while ((bits < CERVER_DEFLATE_MAX_WINDOW_BITS) && (((size_t) 1 << bits) < length)) bits += 1;

	return bits;

}

static CerverDeflate *gzip_compressor (const size_t length, const int level) {

	const u8 window_bits = gzip_window_bits (length);

	return cerver_deflate_create (level, window_bits, (u8) (window_bits - GZIP_MEMORY_LEVEL_BASE));

}

static bool gzip_compress_actual (
	CerverDeflate *deflate,
	const void *data, const size_t length,
	u8 *output, const size_t output_size, size_t *compressed_length
) {

	bool compressed = false;

	const u8 *input = (const u8 *) data;
	size_t input_size = length;
	size_t produced = 0;
	if (cerver_deflate_run (
		deflate, &input, &input_size,
		output + CERVER_GZIP_HEADER_SIZE,
		output_size - CERVER_GZIP_HEADER_SIZE - CERVER_GZIP_TRAILER_SIZE, &produced,
		CERVER_DEFLATE_FLUSH_FINISH
	) == CERVER_DEFLATE_RESULT_DONE) {
		u8 *trailer = output + CERVER_GZIP_HEADER_SIZE + produced;

		gzip_write_word (trailer, cerver_crc32 (0, data, length));
		gzip_write_word (trailer + GZIP_WORD_SIZE, (u32) length);

		*compressed_length = CERVER_GZIP_HEADER_SIZE + produced + CERVER_GZIP_TRAILER_SIZE;

		compressed = true;
	}

	return compressed;

}

bool cerver_gzip_compress (
	const void *data, const size_t length, const int level,
	void *output, const size_t output_size, size_t *compressed_length
) {

	bool compressed = false;

	if (
		(data || !length) && output && compressed_length
		&& (output_size >= (CERVER_GZIP_HEADER_SIZE + CERVER_GZIP_TRAILER_SIZE))
	) {
		CerverDeflate *deflate = gzip_compressor (length, level);
		if (deflate) {
			gzip_write_header ((u8 *) output, level);

			compressed = gzip_compress_actual (
				deflate, data, length, (u8 *) output, output_size, compressed_length
			);

			cerver_deflate_delete (deflate);
		}
	}

	return compressed;

}

#pragma endregion

#pragma region header

static void gzip_start (CerverGzipInflate *gzip) {

	gzip->state = GZIP_STATE_HEADER;
	gzip->failure = CERVER_INFLATE_RESULT_OK;
	gzip->flags = 0;

	gzip->field_size = CERVER_GZIP_HEADER_SIZE;
	gzip->field_count = 0;
	gzip->field_value = 0;

	gzip->header_crc = 0;
	gzip->crc = 0;
	gzip->size = 0;

}

static CerverInflateResult gzip_fail (CerverGzipInflate *gzip, const CerverInflateResult result) {

	gzip->state = GZIP_STATE_FAILED;
	gzip->failure = result;

	return result;

}

// starts a field of some bytes
static void gzip_field (CerverGzipInflate *gzip, const GzipState state, const u32 size) {

	gzip->state = state;
	gzip->field_size = size;
	gzip->field_count = 0;
	gzip->field_value = 0;

}

// the fields that the flags say follow the fixed header, in their order
static void gzip_header_next (CerverGzipInflate *gzip) {

	if (gzip->flags & GZIP_FLAG_EXTRA) {
		gzip->flags &= (u8) ~GZIP_FLAG_EXTRA;
		gzip_field (gzip, GZIP_STATE_EXTRA_LENGTH, GZIP_EXTRA_LENGTH_SIZE);
	}

	else if (gzip->flags & GZIP_FLAG_NAME) {
		gzip->flags &= (u8) ~GZIP_FLAG_NAME;
		gzip_field (gzip, GZIP_STATE_NAME, 0);
	}

	else if (gzip->flags & GZIP_FLAG_COMMENT) {
		gzip->flags &= (u8) ~GZIP_FLAG_COMMENT;
		gzip_field (gzip, GZIP_STATE_COMMENT, 0);
	}

	else if (gzip->flags & GZIP_FLAG_HEADER_CRC) {
		gzip->flags &= (u8) ~GZIP_FLAG_HEADER_CRC;
		gzip_field (gzip, GZIP_STATE_HEADER_CRC, GZIP_HEADER_CRC_SIZE);
	}

	else {
		gzip_field (gzip, GZIP_STATE_BODY, 0);
	}

}

// a byte of the fixed header
// returns false when it is not the one of a gzip member that cerver reads
static bool gzip_header_fixed (CerverGzipInflate *gzip, const u8 byte) {

	bool valid = true;

	switch (gzip->field_count) {
		case 0: valid = (byte == GZIP_MAGIC_FIRST); break;
		case 1: valid = (byte == GZIP_MAGIC_SECOND); break;
		case GZIP_HEADER_METHOD: valid = (byte == GZIP_METHOD_DEFLATE); break;

		case GZIP_HEADER_FLAGS:
			valid = !(byte & GZIP_FLAG_RESERVED);
			gzip->flags = byte;
			break;

		default: break;
	}

	gzip->field_count += 1;
	if (valid && (gzip->field_count == gzip->field_size)) gzip_header_next (gzip);

	return valid;

}

// a byte of a number, that has its lowest byte first
// returns true with its last byte
static bool gzip_header_number (CerverGzipInflate *gzip, const u8 byte) {

	gzip->field_value |= ((u32) byte) << (gzip->field_count * DEFLATE_BYTE_BITS);
	gzip->field_count += 1;

	return (gzip->field_count == gzip->field_size);

}

// the extra bytes are skipped
static void gzip_header_extra_length (CerverGzipInflate *gzip, const u8 byte) {

	if (gzip_header_number (gzip, byte)) {
		if (gzip->field_value) gzip_field (gzip, GZIP_STATE_EXTRA, gzip->field_value);
		else gzip_header_next (gzip);
	}

}

static void gzip_header_extra (CerverGzipInflate *gzip) {

	gzip->field_count += 1;
	if (gzip->field_count == gzip->field_size) gzip_header_next (gzip);

}

// the CRC of the header is the lowest half of the CRC-32 of the bytes before it
static bool gzip_header_crc (CerverGzipInflate *gzip, const u8 byte) {

	bool valid = true;

	if (gzip_header_number (gzip, byte)) {
		valid = (gzip->field_value == (gzip->header_crc & GZIP_HEADER_CRC_MASK));

		if (valid) gzip_header_next (gzip);
	}

	return valid;

}

// a byte of the header
// returns false when the header is not valid
static bool gzip_header_byte (CerverGzipInflate *gzip, const u8 byte) {

	bool valid = true;

	const GzipState state = gzip->state;

	switch (state) {
		case GZIP_STATE_HEADER: valid = gzip_header_fixed (gzip, byte); break;
		case GZIP_STATE_EXTRA_LENGTH: gzip_header_extra_length (gzip, byte); break;
		case GZIP_STATE_EXTRA: gzip_header_extra (gzip); break;
		case GZIP_STATE_HEADER_CRC: valid = gzip_header_crc (gzip, byte); break;

		// a name and a comment end with a zero
		default:
			if (!byte) gzip_header_next (gzip);
			break;
	}

	if (state != GZIP_STATE_HEADER_CRC) gzip->header_crc = cerver_crc32 (gzip->header_crc, &byte, sizeof (u8));

	return valid;

}

#pragma endregion

#pragma region inflate

CerverGzipInflate *cerver_gzip_inflate_create (void) {

	CerverGzipInflate *gzip = (CerverGzipInflate *) calloc (1, sizeof (CerverGzipInflate));
	if (gzip) {
		inflate_init (&gzip->inflate, CERVER_INFLATE_MAX_WINDOW_BITS);

		gzip_start (gzip);
	}

	return gzip;

}

void cerver_gzip_inflate_delete (CerverGzipInflate *gzip) {

	if (gzip) {
		free (gzip->inflate.window);

		free (gzip);
	}

}

void cerver_gzip_inflate_reset (CerverGzipInflate *gzip) {

	if (gzip) {
		cerver_inflate_reset (&gzip->inflate);

		gzip_start (gzip);
	}

}

void cerver_gzip_inflate_set_limit (CerverGzipInflate *gzip, const u64 limit) {

	if (gzip) cerver_inflate_set_limit (&gzip->inflate, limit);

}

// the content: the deflate stream, with the CRC-32 and the size of what it writes
// returns true when the stream ended and the trailer follows
static bool gzip_body (
	CerverGzipInflate *gzip,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced,
	CerverInflateResult *result
) {

	size_t written = 0;

	*result = cerver_inflate_run (
		&gzip->inflate, input, input_size, output + *produced, output_size - *produced, &written
	);

	gzip->crc = cerver_crc32 (gzip->crc, output + *produced, written);
	gzip->size += (u32) written;
	*produced += written;

	const bool ended = (*result == CERVER_INFLATE_RESULT_END);
	if (ended) {
		gzip_field (gzip, GZIP_STATE_TRAILER, CERVER_GZIP_TRAILER_SIZE);
		*result = CERVER_INFLATE_RESULT_OK;
	}

	else if (*result != CERVER_INFLATE_RESULT_OK) {
		(void) gzip_fail (gzip, *result);
	}

	return ended;

}

// the trailer: the CRC-32 of the content and its size, that wraps at 32 bits
static CerverInflateResult gzip_trailer (CerverGzipInflate *gzip) {

	CerverInflateResult result = CERVER_INFLATE_RESULT_END;

	if (
		(gzip_read_word (gzip->trailer) != gzip->crc)
		|| (gzip_read_word (gzip->trailer + GZIP_WORD_SIZE) != gzip->size)
	) {
		result = gzip_fail (gzip, CERVER_INFLATE_RESULT_INVALID);
	}

	else {
		gzip->state = GZIP_STATE_END;
	}

	return result;

}

// takes a byte of the header or of the trailer
// returns false when the call ends, with its result
static bool gzip_byte (CerverGzipInflate *gzip, const u8 byte, CerverInflateResult *result) {

	bool running = true;

	if (gzip->state == GZIP_STATE_TRAILER) {
		gzip->trailer[gzip->field_count] = byte;
		gzip->field_count += 1;

		if (gzip->field_count == gzip->field_size) {
			*result = gzip_trailer (gzip);
			running = false;
		}
	}

	else if (!gzip_header_byte (gzip, byte)) {
		*result = gzip_fail (gzip, CERVER_INFLATE_RESULT_INVALID);
		running = false;
	}

	return running;

}

static CerverInflateResult gzip_run (
	CerverGzipInflate *gzip,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
) {

	CerverInflateResult result = CERVER_INFLATE_RESULT_OK;

	bool running = true;
	while (running) {
		if (gzip->state == GZIP_STATE_BODY) {
			running = gzip_body (gzip, input, input_size, output, output_size, produced, &result);
		}

		else if (!*input_size) {
			running = false;
		}

		else {
			const u8 byte = **input;
			*input += 1;
			*input_size -= 1;

			running = gzip_byte (gzip, byte, &result);
		}
	}

	return result;

}

// a decompressor that ended or that failed gives the same result and takes nothing
static bool gzip_run_done (const CerverGzipInflate *gzip, CerverInflateResult *result) {

	bool done = true;

	switch (gzip->state) {
		case GZIP_STATE_END: *result = CERVER_INFLATE_RESULT_END; break;
		case GZIP_STATE_FAILED: *result = gzip->failure; break;
		default: done = false; break;
	}

	return done;

}

CerverInflateResult cerver_gzip_inflate_run (
	CerverGzipInflate *gzip,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
) {

	CerverInflateResult result = CERVER_INFLATE_RESULT_INVALID;

	if (produced) *produced = 0;

	if (gzip && input && input_size && (*input || !*input_size) && (output || !output_size) && produced) {
		if (!gzip_run_done (gzip, &result)) {
			// an empty output can be NULL
			u8 none = 0;

			result = gzip_run (gzip, input, input_size, output ? output : &none, output_size, produced);
		}
	}

	return result;

}

CerverInflateResult cerver_gzip_decompress (
	const void *data, const size_t length,
	void *output, const size_t limit,
	size_t *decompressed_length, size_t *consumed
) {

	CerverInflateResult result = CERVER_INFLATE_RESULT_INVALID;

	if (decompressed_length) *decompressed_length = 0;
	if (consumed) *consumed = 0;

	if (data && (output || !limit) && decompressed_length) {
		CerverGzipInflate gzip;
		const u8 *input = (const u8 *) data;
		size_t input_size = length;

		// the whole content is written by one call, so it is its own window
		inflate_init_windowless (&gzip.inflate);
		gzip.inflate.limited = true;
		gzip.inflate.limit = limit;

		gzip_start (&gzip);

		result = cerver_gzip_inflate_run (
			&gzip, &input, &input_size, (u8 *) output, limit, decompressed_length
		);

		// a member that needs more bytes is cut
		if (result == CERVER_INFLATE_RESULT_OK) result = CERVER_INFLATE_RESULT_INVALID;

		if (consumed) *consumed = length - input_size;
	}

	return result;

}

#pragma endregion
