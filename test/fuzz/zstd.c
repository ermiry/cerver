#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/compression/zstd.h>

// the zstd of cerver with any bytes:
// - as a frame: it gives the same result and the same content whole and in pieces, never more than its limit,
//   and the bytes that it took are the ones of the frame;
// - as a content: the frame is never bigger than its bound, and it reads back as the content, with nothing left

#define ZSTD_FUZZ_HEADER_SIZE				1

#define ZSTD_FUZZ_OUTPUT_SIZE				(1 << 16)

// the calls that do not move a frame before it is taken as one that needs more input
#define ZSTD_FUZZ_IDLE_MAX					2

static u8 *zstd_fuzz_whole = NULL;
static u8 *zstd_fuzz_pieces = NULL;

// a frame in pieces of its input and of its output
static CerverZstdResult zstd_fuzz_read_pieces (
	const u8 *data, const size_t size, const size_t piece, size_t *produced, size_t *consumed
) {

	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;

	CerverZstdInflate *zstd = cerver_zstd_inflate_create ();
	if (!zstd) abort ();

	cerver_zstd_inflate_set_limit (zstd, ZSTD_FUZZ_OUTPUT_SIZE);

	unsigned int idle = 0;
	while ((result == CERVER_ZSTD_RESULT_OK) && (idle < ZSTD_FUZZ_IDLE_MAX)) {
		const u8 *input = data + *consumed;
		size_t input_size = ((size - *consumed) < piece) ? (size - *consumed) : piece;
		const size_t given = input_size;

		size_t room = ZSTD_FUZZ_OUTPUT_SIZE - *produced;
		if (room > piece) room = piece;

		size_t written = 0;
		result = cerver_zstd_inflate_run (zstd, &input, &input_size, zstd_fuzz_pieces + *produced, room, &written);

		if (input_size > given) abort ();
		if (written > room) abort ();

		idle = ((given == input_size) && !written) ? (idle + 1) : 0;
		*consumed += given - input_size;
		*produced += written;
	}

	cerver_zstd_inflate_delete (zstd);

	return result;

}

// a frame that is whole in memory needs more bytes when it is cut: it is not valid there,
// and in pieces it only waits for them
static void zstd_fuzz_frame (const u8 *data, const size_t size, const size_t piece) {

	size_t whole_size = 0;
	size_t whole_consumed = 0;
	const CerverZstdResult whole = cerver_zstd_decompress (
		data, size, zstd_fuzz_whole, ZSTD_FUZZ_OUTPUT_SIZE, &whole_size, &whole_consumed
	);

	if (whole_size > ZSTD_FUZZ_OUTPUT_SIZE) abort ();
	if (whole_consumed > size) abort ();
	if (whole == CERVER_ZSTD_RESULT_OK) abort ();

	size_t pieces_size = 0;
	size_t pieces_consumed = 0;
	const CerverZstdResult pieces = zstd_fuzz_read_pieces (data, size, piece, &pieces_size, &pieces_consumed);

	if (pieces == CERVER_ZSTD_RESULT_OK) {
		if (whole != CERVER_ZSTD_RESULT_INVALID) abort ();
	}

	else if (pieces != whole) {
		abort ();
	}

	if (whole == CERVER_ZSTD_RESULT_END) {
		if ((pieces_size != whole_size) || (pieces_consumed != whole_consumed)) abort ();
		if (memcmp (zstd_fuzz_whole, zstd_fuzz_pieces, whole_size)) abort ();
	}

}

static void zstd_fuzz_content (const u8 *data, const size_t size) {

	const size_t bound = cerver_zstd_bound (size);

	u8 *frame = (u8 *) malloc (bound);
	u8 *content = (u8 *) malloc (size + 1);
	if (!frame || !content) abort ();

	size_t frame_size = 0;
	if (!cerver_zstd_compress (data, size, frame, bound, &frame_size)) abort ();
	if (frame_size > bound) abort ();

	size_t content_size = 0;
	size_t consumed = 0;
	if (cerver_zstd_decompress (
		frame, frame_size, content, size, &content_size, &consumed
	) != CERVER_ZSTD_RESULT_END) {
		abort ();
	}

	if ((content_size != size) || (consumed != frame_size)) abort ();
	if (size && memcmp (content, data, size)) abort ();

	free (frame);
	free (content);

}

int LLVMFuzzerInitialize (int *argc, char ***argv) {

	(void) argc;
	(void) argv;

	zstd_fuzz_whole = (u8 *) malloc (ZSTD_FUZZ_OUTPUT_SIZE);
	zstd_fuzz_pieces = (u8 *) malloc (ZSTD_FUZZ_OUTPUT_SIZE);
	if (!zstd_fuzz_whole || !zstd_fuzz_pieces) abort ();

	return 0;

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size >= ZSTD_FUZZ_HEADER_SIZE) {
		const size_t piece = (size_t) data[0] + 1;

		data += ZSTD_FUZZ_HEADER_SIZE;
		size -= ZSTD_FUZZ_HEADER_SIZE;

		zstd_fuzz_frame (data, size, piece);

		zstd_fuzz_content (data, size);
	}

	return 0;

}
