#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/compression/deflate.h>
#include <cerver/compression/inflate.h>

// the compressor of cerver with any bytes as its input:
// - the first bytes of the input choose the level, the window, the memory level, the pieces of the input,
//   the room of each call and which pieces end with a flush;
// - after each flush the decompressor of cerver, with the same window, already gave every byte that was taken;
// - the stream ends, it reads back as the input, and it is never bigger than its bound

#define DEFLATE_FUZZ_HEADER_SIZE			6

#define DEFLATE_FUZZ_LEVELS					(CERVER_DEFLATE_MAX_LEVEL - CERVER_DEFLATE_MIN_LEVEL + 1)
#define DEFLATE_FUZZ_WINDOWS				(CERVER_DEFLATE_MAX_WINDOW_BITS - CERVER_DEFLATE_MIN_WINDOW_BITS + 1)
#define DEFLATE_FUZZ_MEMORY_LEVELS			(CERVER_DEFLATE_MAX_MEMORY_LEVEL - CERVER_DEFLATE_MIN_MEMORY_LEVEL + 1)

// what each flush in the middle of a stream can add over its bound
#define DEFLATE_FUZZ_FLUSH_SIZE				16

// the end of a flush
#define DEFLATE_FUZZ_TAIL_SIZE				4

static const u8 deflate_fuzz_tail[DEFLATE_FUZZ_TAIL_SIZE] = { 0x00, 0x00, 0xFF, 0xFF };

// how a stream is written
typedef struct DeflateFuzzPlan {

	int level;
	u8 window_bits;
	u8 memory_level;
	size_t piece;
	size_t room;
	// a piece whose number has one of these bits ends with a flush
	u8 flushes;

} DeflateFuzzPlan;

// a stream that is being written and read
typedef struct DeflateFuzzStream {

	CerverDeflate *deflate;
	CerverInflate *inflate;
	u8 *compressed;
	size_t compressed_size;
	size_t compressed_capacity;
	// the bytes of the stream that the decompressor took, and the ones that it gave
	size_t read;
	u8 *output;
	size_t output_size;
	size_t n_flushes;

} DeflateFuzzStream;

// the decompressor takes what was written since it last read
static CerverInflateResult deflate_fuzz_read (DeflateFuzzStream *stream, const size_t capacity) {

	const u8 *input = stream->compressed + stream->read;
	size_t input_size = stream->compressed_size - stream->read;
	size_t produced = 0;

	const CerverInflateResult result = cerver_inflate_run (
		stream->inflate, &input, &input_size,
		stream->output + stream->output_size, capacity - stream->output_size, &produced
	);

	stream->read = stream->compressed_size - input_size;
	stream->output_size += produced;

	return result;

}

// writes a piece of the input, with the room of the plan in each call
static void deflate_fuzz_write (
	DeflateFuzzStream *stream, const DeflateFuzzPlan *plan,
	const u8 *data, size_t size, const CerverDeflateFlush flush
) {

	bool running = true;
	while (running) {
		size_t room = stream->compressed_capacity - stream->compressed_size;
		if (!room) abort ();
		if (room > plan->room) room = plan->room;

		size_t produced = 0;
		const CerverDeflateResult result = cerver_deflate_run (
			stream->deflate, &data, &size,
			stream->compressed + stream->compressed_size, room, &produced, flush
		);

		stream->compressed_size += produced;

		if (result == CERVER_DEFLATE_RESULT_ERROR) abort ();

		running = (flush == CERVER_DEFLATE_FLUSH_NONE) ? (size || (produced == room)) :
			(result != CERVER_DEFLATE_RESULT_DONE);
	}

}

// after a flush the stream ends with its tail, and what was taken can already be read
static void deflate_fuzz_flushed (
	DeflateFuzzStream *stream, const u8 *data, const size_t taken, const size_t size
) {

	stream->n_flushes += 1;

	if (
		(stream->compressed_size < DEFLATE_FUZZ_TAIL_SIZE)
		|| memcmp (
			stream->compressed + stream->compressed_size - DEFLATE_FUZZ_TAIL_SIZE,
			deflate_fuzz_tail, DEFLATE_FUZZ_TAIL_SIZE
		)
	) {
		abort ();
	}

	if (deflate_fuzz_read (stream, size) != CERVER_INFLATE_RESULT_OK) abort ();
	if (stream->output_size != taken) abort ();
	if (taken && memcmp (stream->output, data, taken)) abort ();
	if (!cerver_inflate_at_boundary (stream->inflate)) abort ();

}

static void deflate_fuzz_stream (DeflateFuzzStream *stream, const DeflateFuzzPlan *plan, const u8 *data, const size_t size) {

	size_t taken = 0;
	unsigned int number = 0;
	while (taken < size) {
		size_t piece = ((size - taken) < plan->piece) ? (size - taken) : plan->piece;
		const bool last = ((taken + piece) == size);
		const bool flush = !last && (number & plan->flushes);

		deflate_fuzz_write (
			stream, plan, data + taken, piece,
			flush ? CERVER_DEFLATE_FLUSH_SYNC : CERVER_DEFLATE_FLUSH_NONE
		);

		taken += piece;
		number += 1;

		if (flush) deflate_fuzz_flushed (stream, data, taken, size);
	}

	deflate_fuzz_write (stream, plan, data + size, 0, CERVER_DEFLATE_FLUSH_FINISH);

	if (deflate_fuzz_read (stream, size) != CERVER_INFLATE_RESULT_END) abort ();
	if (stream->read != stream->compressed_size) abort ();
	if (stream->output_size != size) abort ();
	if (size && memcmp (stream->output, data, size)) abort ();

	if (stream->compressed_size > (cerver_deflate_bound (size) + (stream->n_flushes * DEFLATE_FUZZ_FLUSH_SIZE))) {
		abort ();
	}

}

static void deflate_fuzz_plan (const DeflateFuzzPlan *plan, const u8 *data, const size_t size) {

	DeflateFuzzStream stream;
	(void) memset (&stream, 0, sizeof (DeflateFuzzStream));

	// room for every flush that the plan can have
	stream.compressed_capacity = cerver_deflate_bound (size) + ((size + 1) * DEFLATE_FUZZ_FLUSH_SIZE);

	stream.deflate = cerver_deflate_create (plan->level, plan->window_bits, plan->memory_level);
	stream.inflate = cerver_inflate_create (plan->window_bits);
	stream.compressed = (u8 *) malloc (stream.compressed_capacity);
	stream.output = (u8 *) malloc (size + 1);
	if (!stream.deflate || !stream.inflate || !stream.compressed || !stream.output) abort ();

	deflate_fuzz_stream (&stream, plan, data, size);

	cerver_deflate_delete (stream.deflate);
	cerver_inflate_delete (stream.inflate);
	free (stream.compressed);
	free (stream.output);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size >= DEFLATE_FUZZ_HEADER_SIZE) {
		DeflateFuzzPlan plan;
		plan.level = CERVER_DEFLATE_MIN_LEVEL + (data[0] % DEFLATE_FUZZ_LEVELS);
		plan.window_bits = (u8) (CERVER_DEFLATE_MIN_WINDOW_BITS + (data[1] % DEFLATE_FUZZ_WINDOWS));
		plan.memory_level = (u8) (CERVER_DEFLATE_MIN_MEMORY_LEVEL + (data[2] % DEFLATE_FUZZ_MEMORY_LEVELS));
		plan.piece = (size_t) data[3] + 1;
		plan.room = (size_t) data[4] + 1;
		plan.flushes = data[5];

		deflate_fuzz_plan (&plan, data + DEFLATE_FUZZ_HEADER_SIZE, size - DEFLATE_FUZZ_HEADER_SIZE);
	}

	return 0;

}
