#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/compression/inflate.h>

// the decompressor of cerver with any bytes as a deflate stream:
// - the first bytes of the input choose the window, where the input is cut and the room of each call;
// - the stream gives the same result and the same bytes whole and in pieces, with calls without room between them;
// - in every call the input stays inside its bytes, and what was taken and what is left add up;
// - with a limit, the stream never writes a byte more than it

#define INFLATE_FUZZ_HEADER_SIZE			3

#define INFLATE_FUZZ_OUTPUT_SIZE			(1 << 18)

#define INFLATE_FUZZ_WINDOWS				(CERVER_INFLATE_MAX_WINDOW_BITS - CERVER_INFLATE_MIN_WINDOW_BITS + 1)

// the calls that do not move a stream before it is taken as one that needs more input
#define INFLATE_FUZZ_IDLE_MAX				2

// what a stream gave
typedef struct InflateFuzzRun {

	CerverInflateResult result;
	size_t produced;
	size_t consumed;

} InflateFuzzRun;

static u8 *inflate_fuzz_whole = NULL;
static u8 *inflate_fuzz_pieces = NULL;

// one call, with the checks of what it does to its input
static CerverInflateResult inflate_fuzz_call (
	CerverInflate *inflate, const u8 **input, size_t *input_size,
	u8 *output, const size_t room, size_t *produced
) {

	const u8 *start = *input;
	const size_t size = *input_size;

	const CerverInflateResult result = cerver_inflate_run (inflate, input, input_size, output, room, produced);

	if ((*input < start) || (*input > (start + size))) abort ();
	if (((size_t) (*input - start) + *input_size) != size) abort ();
	if (*produced > room) abort ();

	return result;

}

// the whole stream in one call
static InflateFuzzRun inflate_fuzz_run_whole (
	const u8 window_bits, const u64 limit, const u8 *data, const size_t size
) {

	InflateFuzzRun run = { CERVER_INFLATE_RESULT_OK, 0, 0 };

	CerverInflate *inflate = cerver_inflate_create (window_bits);
	if (!inflate) abort ();

	cerver_inflate_set_limit (inflate, limit);

	const u8 *input = data;
	size_t input_size = size;
	run.result = inflate_fuzz_call (
		inflate, &input, &input_size, inflate_fuzz_whole, INFLATE_FUZZ_OUTPUT_SIZE, &run.produced
	);
	run.consumed = size - input_size;

	cerver_inflate_delete (inflate);

	return run;

}

// the stream in pieces of its input and of its output, with a call without room after each one
static InflateFuzzRun inflate_fuzz_run_pieces (
	const u8 window_bits, const u8 *data, const size_t size, const size_t piece, const size_t room
) {

	InflateFuzzRun run = { CERVER_INFLATE_RESULT_OK, 0, 0 };

	CerverInflate *inflate = cerver_inflate_create (window_bits);
	if (!inflate) abort ();

	unsigned int idle = 0;
	while ((run.result == CERVER_INFLATE_RESULT_OK) && (idle < INFLATE_FUZZ_IDLE_MAX)) {
		const u8 *input = data + run.consumed;
		size_t input_size = ((size - run.consumed) < piece) ? (size - run.consumed) : piece;
		const size_t given = input_size;

		size_t space = INFLATE_FUZZ_OUTPUT_SIZE - run.produced;
		if (space > room) space = room;

		size_t produced = 0;
		run.result = inflate_fuzz_call (
			inflate, &input, &input_size, inflate_fuzz_pieces + run.produced, space, &produced
		);

		idle = ((given == input_size) && !produced) ? (idle + 1) : 0;
		run.consumed += given - input_size;
		run.produced += produced;

		// a call without room takes nothing that it has to write
		if (run.result == CERVER_INFLATE_RESULT_OK) {
			size_t none = 0;
			input_size = 0;
			run.result = inflate_fuzz_call (inflate, &input, &input_size, NULL, 0, &none);
		}

		if (run.produced == INFLATE_FUZZ_OUTPUT_SIZE) break;
	}

	cerver_inflate_delete (inflate);

	return run;

}

// the pieces give what the whole stream gave, when the whole stream fit in its output
static void inflate_fuzz_compare (const InflateFuzzRun *whole, const InflateFuzzRun *pieces) {

	if (whole->produced < INFLATE_FUZZ_OUTPUT_SIZE) {
		if (pieces->result != whole->result) abort ();
		if (pieces->produced != whole->produced) abort ();
		if (memcmp (inflate_fuzz_whole, inflate_fuzz_pieces, whole->produced)) abort ();

		if ((whole->result == CERVER_INFLATE_RESULT_END) && (pieces->consumed != whole->consumed)) abort ();
	}

}

// a stream with a limit writes the same first bytes, and stops at the limit when it has more
static void inflate_fuzz_limit (
	const u8 window_bits, const u8 *data, const size_t size, const InflateFuzzRun *whole
) {

	if (whole->produced && (whole->produced < INFLATE_FUZZ_OUTPUT_SIZE)) {
		const u64 limit = (u64) (whole->produced - 1);

		(void) memcpy (inflate_fuzz_pieces, inflate_fuzz_whole, whole->produced);

		const InflateFuzzRun limited = inflate_fuzz_run_whole (window_bits, limit, data, size);

		if (limit) {
			if (limited.result != CERVER_INFLATE_RESULT_LIMIT) abort ();
			if (limited.produced != (size_t) limit) abort ();
			if (memcmp (inflate_fuzz_whole, inflate_fuzz_pieces, limited.produced)) abort ();
		}
	}

}

int LLVMFuzzerInitialize (int *argc, char ***argv) {

	(void) argc;
	(void) argv;

	inflate_fuzz_whole = (u8 *) malloc (INFLATE_FUZZ_OUTPUT_SIZE);
	inflate_fuzz_pieces = (u8 *) malloc (INFLATE_FUZZ_OUTPUT_SIZE);
	if (!inflate_fuzz_whole || !inflate_fuzz_pieces) abort ();

	return 0;

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size >= INFLATE_FUZZ_HEADER_SIZE) {
		const u8 window_bits = (u8) (CERVER_INFLATE_MIN_WINDOW_BITS + (data[0] % INFLATE_FUZZ_WINDOWS));
		const size_t piece = (size_t) data[1] + 1;
		const size_t room = (size_t) data[2] + 1;

		data += INFLATE_FUZZ_HEADER_SIZE;
		size -= INFLATE_FUZZ_HEADER_SIZE;

		const InflateFuzzRun pieces = inflate_fuzz_run_pieces (window_bits, data, size, piece, room);
		const InflateFuzzRun whole = inflate_fuzz_run_whole (window_bits, 0, data, size);

		inflate_fuzz_compare (&whole, &pieces);

		inflate_fuzz_limit (window_bits, data, size, &whole);
	}

	return 0;

}
