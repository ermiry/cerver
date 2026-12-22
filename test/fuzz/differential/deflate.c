#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <zlib.h>

#include <cerver/types/types.h>

#include <cerver/compression/deflate.h>
#include <cerver/compression/gzip.h>
#include <cerver/compression/inflate.h>

// the compression of cerver against the zlib of the system, only where it is installed (Dockerfile.fuzz),
// in both directions. The first byte of the input chooses what its other bytes are:
// - a deflate stream, that goes to the two decompressors: a stream that ends in zlib ends in cerver with the
//   same bytes and after the same byte of the input; one that zlib refuses is not valid in cerver; and one that
//   is cut is cut in cerver with the same bytes, or it is not valid there already (cerver refuses the lengths
//   of a code without symbols when it reads them, zlib when it uses them);
// - a content, that zlib compresses with the level, the strategy and the window that the next bytes choose,
//   and cerver reads; and that cerver compresses, and zlib reads;
// - a content, as a gzip member, written by each one and read by the other

#define DIFFERENTIAL_HEADER_SIZE			4

#define DIFFERENTIAL_OUTPUT_SIZE			(1 << 18)

#define DIFFERENTIAL_LEVELS					10
#define DIFFERENTIAL_STRATEGIES				5

// zlib does not compress a stream without its header with a window of 2^8
#define DIFFERENTIAL_ZLIB_MIN_BITS			9
#define DIFFERENTIAL_ZLIB_WINDOWS			(CERVER_DEFLATE_MAX_WINDOW_BITS - DIFFERENTIAL_ZLIB_MIN_BITS + 1)
#define DIFFERENTIAL_WINDOWS				(CERVER_DEFLATE_MAX_WINDOW_BITS - CERVER_DEFLATE_MIN_WINDOW_BITS + 1)
#define DIFFERENTIAL_MEMORY_LEVELS			(CERVER_DEFLATE_MAX_MEMORY_LEVEL - CERVER_DEFLATE_MIN_MEMORY_LEVEL + 1)

// the window bits that make zlib write and read a gzip member
#define DIFFERENTIAL_ZLIB_GZIP				16

#define DIFFERENTIAL_ZLIB_MEMORY_LEVEL		8

// the room that zlib gets over what it says that a content takes
#define DIFFERENTIAL_ZLIB_MARGIN			(1 << 8)

typedef enum DifferentialMode {

	DIFFERENTIAL_MODE_STREAM	= 0,
	DIFFERENTIAL_MODE_CONTENT	= 1,
	DIFFERENTIAL_MODE_GZIP		= 2,

	DIFFERENTIAL_MODES			= 3

} DifferentialMode;

// what zlib made of a stream
typedef enum DifferentialVerdict {

	DIFFERENTIAL_VERDICT_END		= 0,
	DIFFERENTIAL_VERDICT_INVALID	= 1,
	DIFFERENTIAL_VERDICT_CUT		= 2,
	// the output of the test is full, nothing is compared
	DIFFERENTIAL_VERDICT_FULL		= 3

} DifferentialVerdict;

static const int differential_strategies[DIFFERENTIAL_STRATEGIES] = {
	Z_DEFAULT_STRATEGY, Z_FILTERED, Z_HUFFMAN_ONLY, Z_RLE, Z_FIXED
};

static u8 *differential_theirs = NULL;
static u8 *differential_ours = NULL;

#pragma region zlib

// zlib reads a stream, with the window bits of a deflate stream (below zero) or of a gzip member
static DifferentialVerdict differential_zlib_read (
	const u8 *data, const size_t size, const int window_bits, size_t *produced, size_t *consumed
) {

	DifferentialVerdict verdict = DIFFERENTIAL_VERDICT_CUT;

	z_stream stream;
	(void) memset (&stream, 0, sizeof (z_stream));
	if (inflateInit2 (&stream, window_bits) != Z_OK) abort ();

	stream.next_in = (Bytef *) data;
	stream.avail_in = (uInt) size;
	stream.next_out = differential_theirs;
	stream.avail_out = DIFFERENTIAL_OUTPUT_SIZE;

	const int result = inflate (&stream, Z_SYNC_FLUSH);

	*produced = DIFFERENTIAL_OUTPUT_SIZE - stream.avail_out;
	*consumed = size - stream.avail_in;

	if (result == Z_STREAM_END) verdict = DIFFERENTIAL_VERDICT_END;
	else if (result == Z_DATA_ERROR) verdict = DIFFERENTIAL_VERDICT_INVALID;
	else if (!stream.avail_out) verdict = DIFFERENTIAL_VERDICT_FULL;

	(void) inflateEnd (&stream);

	return verdict;

}

// zlib compresses a content into memory that the caller releases
static u8 *differential_zlib_write (
	const u8 *data, const size_t size,
	const int level, const int window_bits, const int strategy, size_t *written
) {

	z_stream stream;
	(void) memset (&stream, 0, sizeof (z_stream));
	if (deflateInit2 (
		&stream, level, Z_DEFLATED, window_bits, DIFFERENTIAL_ZLIB_MEMORY_LEVEL, strategy
	) != Z_OK) {
		abort ();
	}

	// the bound of zlib is short for a few small contents with its smallest window: it gets room over it
	const uLong bound = deflateBound (&stream, (uLong) size) + DIFFERENTIAL_ZLIB_MARGIN;
	u8 *output = (u8 *) malloc (bound);
	if (!output) abort ();

	stream.next_in = (Bytef *) data;
	stream.avail_in = (uInt) size;
	stream.next_out = output;
	stream.avail_out = (uInt) bound;

	if (deflate (&stream, Z_FINISH) != Z_STREAM_END) abort ();

	*written = (size_t) stream.total_out;

	(void) deflateEnd (&stream);

	return output;

}

#pragma endregion

#pragma region stream

// cerver reads a stream, whole
static CerverInflateResult differential_read (
	const u8 *data, const size_t size, const u8 window_bits, size_t *produced, size_t *consumed
) {

	CerverInflate *inflate = cerver_inflate_create (window_bits);
	if (!inflate) abort ();

	const u8 *input = data;
	size_t input_size = size;
	const CerverInflateResult result = cerver_inflate_run (
		inflate, &input, &input_size, differential_ours, DIFFERENTIAL_OUTPUT_SIZE, produced
	);

	*consumed = size - input_size;

	cerver_inflate_delete (inflate);

	return result;

}

static void differential_same_bytes (const size_t theirs, const size_t ours) {

	if (theirs != ours) abort ();
	if (memcmp (differential_theirs, differential_ours, theirs)) abort ();

}

// any bytes as a deflate stream, to the two decompressors
static void differential_stream (const u8 *data, const size_t size) {

	size_t theirs = 0;
	size_t theirs_consumed = 0;
	const DifferentialVerdict verdict = differential_zlib_read (
		data, size, -CERVER_INFLATE_MAX_WINDOW_BITS, &theirs, &theirs_consumed
	);

	size_t ours = 0;
	size_t ours_consumed = 0;
	const CerverInflateResult result = differential_read (
		data, size, CERVER_INFLATE_MAX_WINDOW_BITS, &ours, &ours_consumed
	);

	switch (verdict) {
		case DIFFERENTIAL_VERDICT_END:
			if (result != CERVER_INFLATE_RESULT_END) abort ();
			if (ours_consumed != theirs_consumed) abort ();
			differential_same_bytes (theirs, ours);
			break;

		case DIFFERENTIAL_VERDICT_INVALID:
			if (result != CERVER_INFLATE_RESULT_INVALID) abort ();
			break;

		case DIFFERENTIAL_VERDICT_CUT:
			if (result == CERVER_INFLATE_RESULT_OK) differential_same_bytes (theirs, ours);
			else if (result != CERVER_INFLATE_RESULT_INVALID) abort ();
			break;

		default: break;
	}

}

#pragma endregion

#pragma region content

// zlib writes a content and cerver reads it
static void differential_content_theirs (
	const u8 *data, const size_t size, const int level, const int window_bits, const int strategy
) {

	size_t written = 0;
	u8 *stream = differential_zlib_write (data, size, level, -window_bits, strategy, &written);

	size_t produced = 0;
	size_t consumed = 0;
	if (differential_read (stream, written, (u8) window_bits, &produced, &consumed) != CERVER_INFLATE_RESULT_END) {
		abort ();
	}

	if ((produced != size) || (consumed != written)) abort ();
	if (size && memcmp (differential_ours, data, size)) abort ();

	free (stream);

}

// cerver writes a content and zlib reads it
static void differential_content_ours (
	const u8 *data, const size_t size, const int level, const u8 window_bits, const u8 memory_level
) {

	const size_t bound = cerver_deflate_bound (size);

	CerverDeflate *deflate = cerver_deflate_create (level, window_bits, memory_level);
	u8 *stream = (u8 *) malloc (bound);
	if (!deflate || !stream) abort ();

	const u8 *input = data;
	size_t input_size = size;
	size_t written = 0;
	if (cerver_deflate_run (
		deflate, &input, &input_size, stream, bound, &written, CERVER_DEFLATE_FLUSH_FINISH
	) != CERVER_DEFLATE_RESULT_DONE) {
		abort ();
	}

	size_t produced = 0;
	size_t consumed = 0;
	if (differential_zlib_read (
		stream, written, -CERVER_INFLATE_MAX_WINDOW_BITS, &produced, &consumed
	) != DIFFERENTIAL_VERDICT_END) {
		abort ();
	}

	if ((produced != size) || (consumed != written)) abort ();
	if (size && memcmp (differential_theirs, data, size)) abort ();

	cerver_deflate_delete (deflate);
	free (stream);

}

#pragma endregion

#pragma region gzip

// a gzip member of each one, read by the other
static void differential_gzip (const u8 *data, const size_t size, const int level, const int strategy) {

	size_t written = 0;
	u8 *theirs = differential_zlib_write (
		data, size, level, CERVER_DEFLATE_MAX_WINDOW_BITS + DIFFERENTIAL_ZLIB_GZIP, strategy, &written
	);

	size_t produced = 0;
	size_t consumed = 0;
	if (cerver_gzip_decompress (
		theirs, written, differential_ours, DIFFERENTIAL_OUTPUT_SIZE, &produced, &consumed
	) != CERVER_INFLATE_RESULT_END) {
		abort ();
	}

	if ((produced != size) || (consumed != written)) abort ();
	if (size && memcmp (differential_ours, data, size)) abort ();

	free (theirs);

	const size_t bound = cerver_gzip_bound (size);
	u8 *ours = (u8 *) malloc (bound);
	if (!ours) abort ();

	if (!cerver_gzip_compress (data, size, level, ours, bound, &written)) abort ();

	if (differential_zlib_read (
		ours, written, CERVER_INFLATE_MAX_WINDOW_BITS + DIFFERENTIAL_ZLIB_GZIP, &produced, &consumed
	) != DIFFERENTIAL_VERDICT_END) {
		abort ();
	}

	if ((produced != size) || (consumed != written)) abort ();
	if (size && memcmp (differential_theirs, data, size)) abort ();

	free (ours);

}

#pragma endregion

int LLVMFuzzerInitialize (int *argc, char ***argv) {

	(void) argc;
	(void) argv;

	differential_theirs = (u8 *) malloc (DIFFERENTIAL_OUTPUT_SIZE);
	differential_ours = (u8 *) malloc (DIFFERENTIAL_OUTPUT_SIZE);
	if (!differential_theirs || !differential_ours) abort ();

	return 0;

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if ((size >= DIFFERENTIAL_HEADER_SIZE) && (size <= DIFFERENTIAL_OUTPUT_SIZE)) {
		const int level = data[1] % DIFFERENTIAL_LEVELS;
		const int strategy = differential_strategies[data[2] % DIFFERENTIAL_STRATEGIES];
		const u8 selector = data[3];

		const u8 *content = data + DIFFERENTIAL_HEADER_SIZE;
		const size_t content_size = size - DIFFERENTIAL_HEADER_SIZE;

		switch (data[0] % DIFFERENTIAL_MODES) {
			case DIFFERENTIAL_MODE_STREAM: differential_stream (content, content_size); break;

			case DIFFERENTIAL_MODE_CONTENT:
				differential_content_theirs (
					content, content_size, level,
					DIFFERENTIAL_ZLIB_MIN_BITS + (selector % DIFFERENTIAL_ZLIB_WINDOWS), strategy
				);

				differential_content_ours (
					content, content_size, level,
					(u8) (CERVER_DEFLATE_MIN_WINDOW_BITS + (selector % DIFFERENTIAL_WINDOWS)),
					(u8) (CERVER_DEFLATE_MIN_MEMORY_LEVEL + ((selector / DIFFERENTIAL_WINDOWS) % DIFFERENTIAL_MEMORY_LEVELS))
				);
				break;

			default: differential_gzip (content, content_size, level, strategy); break;
		}
	}

	return 0;

}
