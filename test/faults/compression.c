#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/compression/deflate.h>
#include <cerver/compression/gzip.h>
#include <cerver/compression/inflate.h>
#include <cerver/compression/zstd.h>

#include <cerver/http/websockets/deflate.h>
#include <cerver/http/websockets/frame.h>

#include "../test.h"
#include "compression.h"
#include "faults.h"

// the allocations of the compression of cerver that fail, with a fault injected in one of its calls:
// a decompressor without its window says that it has no memory and stays with that, a compressor that did not
// get one of its buffers is not created, and nothing that was taken before is left

// the window of a decompressor of the largest size, an allocation that no other one has
#define FAULTS_COMPRESSION_WINDOW_SIZE		((size_t) 1 << CERVER_INFLATE_MAX_WINDOW_BITS)

#define FAULTS_COMPRESSION_OUTPUT_SIZE		(1 << 6)

// the most content of a block of Zstandard
#define FAULTS_COMPRESSION_ZSTD_BLOCK_SIZE	((size_t) 1 << 17)
#define FAULTS_COMPRESSION_HELLO_SIZE		5

// the most allocations of a compressor, with room to see that the runs end
#define FAULTS_COMPRESSION_ALLOCATIONS		16

// a stream with the word hello, that ends
static const u8 faults_compression_hello[] = { 0xCB, 0x48, 0xCD, 0xC9, 0xC9, 0x07, 0x00 };

// the window is allocated with the first bytes that are written: without it the decompressor fails,
// and it is not the stream that is not valid
static void test_faults_compression_window (void) {

	CerverInflate *inflate = cerver_inflate_create (CERVER_INFLATE_MAX_WINDOW_BITS);
	test_check_ptr (inflate);

	u8 output[FAULTS_COMPRESSION_OUTPUT_SIZE];
	const u8 *input = faults_compression_hello;
	size_t input_size = sizeof (faults_compression_hello);
	size_t produced = 0;

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_COMPRESSION_WINDOW_SIZE);
	test_check_int_eq (
		cerver_inflate_run (inflate, &input, &input_size, output, sizeof (output), &produced),
		CERVER_INFLATE_RESULT_MEMORY, NULL
	);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), before + 1, NULL);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	// it stays with its result, with memory again too
	input = faults_compression_hello;
	input_size = sizeof (faults_compression_hello);
	test_check_int_eq (
		cerver_inflate_run (inflate, &input, &input_size, output, sizeof (output), &produced),
		CERVER_INFLATE_RESULT_MEMORY, NULL
	);
	test_check_unsigned_eq (input_size, sizeof (faults_compression_hello), NULL);
	test_check_false (cerver_inflate_at_boundary (inflate));

	// until it starts again
	cerver_inflate_reset (inflate);
	test_check_int_eq (
		cerver_inflate_run (inflate, &input, &input_size, output, sizeof (output), &produced),
		CERVER_INFLATE_RESULT_END, NULL
	);
	test_check_unsigned_eq (produced, FAULTS_COMPRESSION_HELLO_SIZE, NULL);
	test_check (!memcmp (output, "hello", FAULTS_COMPRESSION_HELLO_SIZE), "the stream after the reset is wrong");

	cerver_inflate_delete (inflate);

}

// the decompressors that are not created
static void test_faults_compression_inflate_create (void) {

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_CALLOC);

	faults_arm (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE);
	test_check_null_ptr (cerver_inflate_create (CERVER_INFLATE_MAX_WINDOW_BITS));

	faults_arm (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE);
	test_check_null_ptr (cerver_gzip_inflate_create ());

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), before + 2, NULL);
	faults_disarm (FAULTS_FUNCTION_CALLOC);

}

// a compressor takes its state and its buffers when it is created: each one of them that fails
// leaves no compressor
static void test_faults_compression_deflate_create (void) {

	unsigned int failed = 0;

	for (unsigned int passed = 0; passed < FAULTS_COMPRESSION_ALLOCATIONS; passed++) {
		const unsigned int before = faults_triggered (FAULTS_FUNCTION_CALLOC);

		faults_arm_after (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE, passed);
		CerverDeflate *deflate = cerver_deflate_create (
			CERVER_DEFLATE_DEFAULT_LEVEL, CERVER_DEFLATE_MAX_WINDOW_BITS, CERVER_DEFLATE_DEFAULT_MEMORY_LEVEL
		);
		faults_disarm (FAULTS_FUNCTION_CALLOC);

		if (faults_triggered (FAULTS_FUNCTION_CALLOC) != before) {
			test_check_null_ptr (deflate);
			failed += 1;
		}

		else {
			test_check_ptr (deflate);
			cerver_deflate_delete (deflate);
		}
	}

	// its state, its pending bytes, its window, its two tables of positions and its two buffers of symbols
	test_check (failed > 1, "the buffers of a compressor were not made to fail");
	test_check (failed < FAULTS_COMPRESSION_ALLOCATIONS, "a compressor never stops allocating");

}

// a gzip member that is not written because its compressor was not created
static void test_faults_compression_gzip (void) {

	u8 member[FAULTS_COMPRESSION_OUTPUT_SIZE];
	size_t member_size = 0;

	faults_arm (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE);
	test_check_false (cerver_gzip_compress (
		"hello", FAULTS_COMPRESSION_HELLO_SIZE, CERVER_DEFLATE_DEFAULT_LEVEL, member, sizeof (member), &member_size
	));
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_true (cerver_gzip_compress (
		"hello", FAULTS_COMPRESSION_HELLO_SIZE, CERVER_DEFLATE_DEFAULT_LEVEL, member, sizeof (member), &member_size
	));

}

// Zstandard without its state, whole and by pieces, and without the memory of its content
static void test_faults_compression_zstd (void) {

	u8 frame[FAULTS_COMPRESSION_OUTPUT_SIZE];
	u8 output[FAULTS_COMPRESSION_OUTPUT_SIZE];
	size_t frame_size = 0;

	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_ANY_SIZE);
	test_check_false (cerver_zstd_compress ("hello", FAULTS_COMPRESSION_HELLO_SIZE, frame, sizeof (frame), &frame_size));
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_true (cerver_zstd_compress ("hello", FAULTS_COMPRESSION_HELLO_SIZE, frame, sizeof (frame), &frame_size));

	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_ANY_SIZE);
	test_check_int_eq (
		(int) cerver_zstd_decompress (frame, frame_size, output, sizeof (output), NULL, NULL),
		(int) CERVER_ZSTD_RESULT_MEMORY, NULL
	);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_ANY_SIZE);
	test_check_null_ptr (cerver_zstd_inflate_create ());
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	CerverZstdInflate *zstd = cerver_zstd_inflate_create ();
	test_check_ptr (zstd);

	const u8 *input = frame;
	size_t input_size = frame_size;
	size_t produced = 0;

	// it stays with its result until it starts again
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_ANY_SIZE);
	for (unsigned int idx = 0; idx < 2; idx++) {
		test_check_int_eq (
			(int) cerver_zstd_inflate_run (zstd, &input, &input_size, output, sizeof (output), &produced),
			(int) CERVER_ZSTD_RESULT_MEMORY, NULL
		);
		faults_disarm (FAULTS_FUNCTION_REALLOC);
	}

	cerver_zstd_inflate_reset (zstd);
	input = frame;
	input_size = frame_size;
	test_check_int_eq (
		(int) cerver_zstd_inflate_run (zstd, &input, &input_size, output, sizeof (output), &produced),
		(int) CERVER_ZSTD_RESULT_END, NULL
	);
	test_check_unsigned_eq (produced, FAULTS_COMPRESSION_HELLO_SIZE, NULL);
	test_check (!memcmp (output, "hello", FAULTS_COMPRESSION_HELLO_SIZE), "the frame after the reset is wrong");

	// a frame that says a window of 8 MB and has one byte takes the memory of a block, not the one of the window
	static const u8 window[] = { 0x28, 0xB5, 0x2F, 0xFD, 0x00, 0x68, 0x09, 0x00, 0x00, 'a' };

	cerver_zstd_inflate_delete (zstd);
	zstd = cerver_zstd_inflate_create ();
	test_check_ptr (zstd);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);

	input = window;
	input_size = sizeof (window);
	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_COMPRESSION_ZSTD_BLOCK_SIZE);
	test_check_int_eq (
		(int) cerver_zstd_inflate_run (zstd, &input, &input_size, output, sizeof (output), &produced),
		(int) CERVER_ZSTD_RESULT_MEMORY, NULL
	);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_REALLOC), before + 1, NULL);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	cerver_zstd_inflate_delete (zstd);

}

#ifndef CERVER_ZLIB

// the same word as the payload of a WebSocket message (RFC 7692 section 7.2.3.1)
static const u8 faults_compression_message[] = { 0xF2, 0x48, 0xCD, 0xC9, 0xC9, 0x07, 0x00 };

static int faults_compression_sink (void *data, const u8 *bytes, size_t size) {

	(void) bytes;

	*((size_t *) data) += size;

	return 0;

}

// the decompressor of a connection that does not get its window fails, it is not the peer that sent
// a message that is not valid
static void test_faults_compression_message (void) {

	CerverHttpWebSocketDeflateOptions options;
	cerver_http_web_socket_deflate_options_init (&options);
	options.enabled = true;

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *client = cerver_http_web_socket_deflate_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters, &options);
	test_check_ptr (client);

	size_t received = 0;
	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_COMPRESSION_WINDOW_SIZE);
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (
			client, faults_compression_message, sizeof (faults_compression_message), true,
			faults_compression_sink, &received
		),
		CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED, NULL
	);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	cerver_http_web_socket_deflate_delete (client);

	// and the compression of a connection that is not created
	faults_arm (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE);
	test_check_null_ptr (cerver_http_web_socket_deflate_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters, &options));
	faults_disarm (FAULTS_FUNCTION_CALLOC);

}

#endif

void faults_tests_compression (void) {

	(void) printf ("Testing FAULTS compression...\n");

	test_run (test_faults_compression_window);
	test_run (test_faults_compression_inflate_create);
	test_run (test_faults_compression_deflate_create);
	test_run (test_faults_compression_gzip);
	test_run (test_faults_compression_zstd);

	#ifndef CERVER_ZLIB
	test_run (test_faults_compression_message);
	#endif

	(void) printf ("Done!\n");

}
