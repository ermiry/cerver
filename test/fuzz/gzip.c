#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/compression/deflate.h>
#include <cerver/compression/gzip.h>
#include <cerver/compression/inflate.h>

// the gzip of cerver with any bytes:
// - as a member: it gives the same result and the same content whole and in pieces, never more than its limit,
//   and the bytes that it took are the ones of the member;
// - as a content: it is compressed with the level that its first byte chooses, the member is never bigger
//   than its bound, and it reads back as the content, with nothing left

#define GZIP_FUZZ_HEADER_SIZE				2

#define GZIP_FUZZ_OUTPUT_SIZE				(1 << 16)

#define GZIP_FUZZ_LEVELS					(CERVER_DEFLATE_MAX_LEVEL - CERVER_DEFLATE_MIN_LEVEL + 1)

// the calls that do not move a member before it is taken as one that needs more input
#define GZIP_FUZZ_IDLE_MAX					2

static u8 *gzip_fuzz_whole = NULL;
static u8 *gzip_fuzz_pieces = NULL;

// a member in pieces of its input and of its output
static CerverInflateResult gzip_fuzz_read_pieces (
	const u8 *data, const size_t size, const size_t piece, size_t *produced, size_t *consumed
) {

	CerverInflateResult result = CERVER_INFLATE_RESULT_OK;

	CerverGzipInflate *gzip = cerver_gzip_inflate_create ();
	if (!gzip) abort ();

	cerver_gzip_inflate_set_limit (gzip, GZIP_FUZZ_OUTPUT_SIZE);

	unsigned int idle = 0;
	while ((result == CERVER_INFLATE_RESULT_OK) && (idle < GZIP_FUZZ_IDLE_MAX)) {
		const u8 *input = data + *consumed;
		size_t input_size = ((size - *consumed) < piece) ? (size - *consumed) : piece;
		const size_t given = input_size;

		size_t room = GZIP_FUZZ_OUTPUT_SIZE - *produced;
		if (room > piece) room = piece;

		size_t written = 0;
		result = cerver_gzip_inflate_run (gzip, &input, &input_size, gzip_fuzz_pieces + *produced, room, &written);

		if (input_size > given) abort ();
		if (written > room) abort ();

		idle = ((given == input_size) && !written) ? (idle + 1) : 0;
		*consumed += given - input_size;
		*produced += written;
	}

	cerver_gzip_inflate_delete (gzip);

	return result;

}

// a member that is whole in memory needs more bytes when it is cut: it is not valid there,
// and in pieces it only waits for them
static void gzip_fuzz_member (const u8 *data, const size_t size, const size_t piece) {

	size_t whole_size = 0;
	size_t whole_consumed = 0;
	const CerverInflateResult whole = cerver_gzip_decompress (
		data, size, gzip_fuzz_whole, GZIP_FUZZ_OUTPUT_SIZE, &whole_size, &whole_consumed
	);

	if (whole_size > GZIP_FUZZ_OUTPUT_SIZE) abort ();
	if (whole_consumed > size) abort ();
	if (whole == CERVER_INFLATE_RESULT_OK) abort ();

	size_t pieces_size = 0;
	size_t pieces_consumed = 0;
	const CerverInflateResult pieces = gzip_fuzz_read_pieces (data, size, piece, &pieces_size, &pieces_consumed);

	if (pieces == CERVER_INFLATE_RESULT_OK) {
		if (whole != CERVER_INFLATE_RESULT_INVALID) abort ();
	}

	else if (pieces != whole) {
		abort ();
	}

	if (whole == CERVER_INFLATE_RESULT_END) {
		if ((pieces_size != whole_size) || (pieces_consumed != whole_consumed)) abort ();
		if (memcmp (gzip_fuzz_whole, gzip_fuzz_pieces, whole_size)) abort ();
	}

}

static void gzip_fuzz_content (const u8 *data, const size_t size, const int level) {

	const size_t bound = cerver_gzip_bound (size);

	u8 *member = (u8 *) malloc (bound);
	u8 *content = (u8 *) malloc (size + 1);
	if (!member || !content) abort ();

	size_t member_size = 0;
	if (!cerver_gzip_compress (data, size, level, member, bound, &member_size)) abort ();
	if (member_size > bound) abort ();

	size_t content_size = 0;
	size_t consumed = 0;
	if (cerver_gzip_decompress (
		member, member_size, content, size, &content_size, &consumed
	) != CERVER_INFLATE_RESULT_END) {
		abort ();
	}

	if ((content_size != size) || (consumed != member_size)) abort ();
	if (size && memcmp (content, data, size)) abort ();

	free (member);
	free (content);

}

int LLVMFuzzerInitialize (int *argc, char ***argv) {

	(void) argc;
	(void) argv;

	gzip_fuzz_whole = (u8 *) malloc (GZIP_FUZZ_OUTPUT_SIZE);
	gzip_fuzz_pieces = (u8 *) malloc (GZIP_FUZZ_OUTPUT_SIZE);
	if (!gzip_fuzz_whole || !gzip_fuzz_pieces) abort ();

	return 0;

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size >= GZIP_FUZZ_HEADER_SIZE) {
		const int level = CERVER_DEFLATE_MIN_LEVEL + (data[0] % GZIP_FUZZ_LEVELS);
		const size_t piece = (size_t) data[1] + 1;

		data += GZIP_FUZZ_HEADER_SIZE;
		size -= GZIP_FUZZ_HEADER_SIZE;

		gzip_fuzz_member (data, size, piece);

		gzip_fuzz_content (data, size, level);
	}

	return 0;

}
