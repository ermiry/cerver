#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/compression/deflate.h>

#include <cerver/http/websockets/deflate.h>
#include <cerver/http/websockets/frame.h>
#include <cerver/http/websockets/message.h>

#include "../test.h"

#include "websocket.h"

#define DEFLATE_TEST_OUTPUT_SIZE			(1 << 20)
#define DEFLATE_TEST_MESSAGES				8
#define DEFLATE_TEST_MESSAGE_SIZE			(1 << 14)

// the most bytes of a message in the test of the decompression bomb
#define DEFLATE_TEST_BOMB_LIMIT				(1 << 12)
#define DEFLATE_TEST_BOMB_SIZE				(1 << 20)

#define DEFLATE_TEST_SMALL_SIZE				(1 << 6)
#define DEFLATE_TEST_HELLO_SIZE				5
#define DEFLATE_TEST_TAIL_SIZE				4

// the pieces that a message is compressed in
#define DEFLATE_TEST_PIECES					3

// the most bytes that a decompressor gives to its sink at once
#define DEFLATE_TEST_PIECE_SIZE				(1 << 14)

// a memory level out of its range, whose lowest byte is the default one
#define DEFLATE_TEST_MEMORY_LEVEL_WRAPPED	((1 << 8) + 8)

// the window bits of the compression that takes the least memory
#define DEFLATE_TEST_DEGRADED_BITS			9

// the generator of the bytes that do not compress
#define DEFLATE_TEST_NOISE_SEED				0x2545F491
#define DEFLATE_TEST_NOISE_FACTOR			1664525
#define DEFLATE_TEST_NOISE_STEP				1013904223
#define DEFLATE_TEST_NOISE_SHIFT			24

// the smallest window of the extension: zlib does not compress with it, the compressor of cerver does
#ifdef CERVER_ZLIB
#define DEFLATE_TEST_MIN_COMPRESSION_BITS		CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_COMPRESSION_BITS
#define DEFLATE_TEST_SMALLEST_RESPONSE			""
#define DEFLATE_TEST_SMALLEST_FIRST_RESPONSE	"permessage-deflate; server_max_window_bits=9"
#else
#define DEFLATE_TEST_MIN_COMPRESSION_BITS		CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_WINDOW_BITS
#define DEFLATE_TEST_SMALLEST_RESPONSE			"permessage-deflate; server_max_window_bits=8"
#define DEFLATE_TEST_SMALLEST_FIRST_RESPONSE	"permessage-deflate; server_max_window_bits=8"
#endif

static CerverHttpWebSocketDeflateOptions deflate_test_options (void) {

	CerverHttpWebSocketDeflateOptions options;
	cerver_http_web_socket_deflate_options_init (&options);
	options.enabled = true;

	return options;

}

// the server negotiates the offers, and returns the value of its response, "" when it declined them
static const char *deflate_test_negotiate (
	const char *offers, const CerverHttpWebSocketDeflateOptions *options,
	CerverHttpWebSocketDeflateParameters *parameters
) {

	static char response[CERVER_HTTP_WEB_SOCKET_DEFLATE_HEADER_SIZE];
	response[0] = '\0';

	if (cerver_http_web_socket_deflate_negotiate (offers, strlen (offers), options, parameters)) {
		test_check (
			cerver_http_web_socket_deflate_response (parameters, response, CERVER_HTTP_WEB_SOCKET_DEFLATE_HEADER_SIZE) > 0,
			"the response did not fit"
		);
	}

	return response;

}

static void test_deflate_negotiate (void) {

	CerverHttpWebSocketDeflateOptions options = deflate_test_options ();
	CerverHttpWebSocketDeflateParameters parameters;

	test_check_str_eq (deflate_test_negotiate ("permessage-deflate", &options, &parameters), "permessage-deflate", NULL);

	test_check_str_eq (
		deflate_test_negotiate ("permessage-deflate; client_max_window_bits", &options, &parameters),
		"permessage-deflate", NULL
	);

	test_check_str_eq (
		deflate_test_negotiate ("permessage-deflate; server_max_window_bits=10", &options, &parameters),
		"permessage-deflate; server_max_window_bits=10", NULL
	);

	test_check_unsigned_eq (parameters.server_max_window_bits, 10, NULL);

	test_check_str_eq (
		deflate_test_negotiate ("permessage-deflate; server_max_window_bits=\"12\"", &options, &parameters),
		"permessage-deflate; server_max_window_bits=12", NULL
	);

	test_check_str_eq (
		deflate_test_negotiate (
			"x-webkit-deflate-frame, permessage-deflate; client_no_context_takeover; server_no_context_takeover",
			&options, &parameters
		),
		"permessage-deflate; server_no_context_takeover; client_no_context_takeover", NULL
	);

	test_check_true (parameters.server_no_context_takeover);
	test_check_true (parameters.client_no_context_takeover);

	// zlib can not compress with a window of 2^8, the next offer is taken; the compressor of cerver takes it
	test_check_str_eq (
		deflate_test_negotiate ("permessage-deflate; server_max_window_bits=8", &options, &parameters),
		DEFLATE_TEST_SMALLEST_RESPONSE, NULL
	);

	test_check_str_eq (
		deflate_test_negotiate (
			"permessage-deflate; server_max_window_bits=8, permessage-deflate; server_max_window_bits=9",
			&options, &parameters
		),
		DEFLATE_TEST_SMALLEST_FIRST_RESPONSE, NULL
	);

	// the options of the server
	options.no_context_takeover = true;
	options.window_bits = 11;
	test_check_str_eq (
		deflate_test_negotiate ("permessage-deflate", &options, &parameters),
		"permessage-deflate; server_no_context_takeover; client_no_context_takeover; server_max_window_bits=11", NULL
	);

	options.enabled = false;
	test_check_str_eq (deflate_test_negotiate ("permessage-deflate", &options, &parameters), "", NULL);

}

// the offers that are declined, and the ones after a broken one
static void test_deflate_declined (void) {

	const CerverHttpWebSocketDeflateOptions options = deflate_test_options ();
	CerverHttpWebSocketDeflateParameters parameters;

	static const char *declined[] = {
		"",
		"deflate",
		"permessage-deflate; unknown",
		"permessage-deflate; server_no_context_takeover; server_no_context_takeover",
		"permessage-deflate; server_no_context_takeover=1",
		"permessage-deflate; server_max_window_bits",
		"permessage-deflate; server_max_window_bits=16",
		"permessage-deflate; server_max_window_bits=7",
		"permessage-deflate; server_max_window_bits=09",
		"permessage-deflate; server_max_window_bits=abc",
		"permessage-deflate; client_max_window_bits=16",
		"permessage-deflate; client_max_window_bits=1x",
		"permessage-deflate; server_max_window_bits=\"10",
		"permessage-deflate; =10",
		"permessage-deflate;",
		"permessage-deflate x",
		"permessage-deflate; server_max_window_bits=10; server_max_window_bits=10"
		#ifdef CERVER_ZLIB
		, "permessage-deflate; server_max_window_bits=8"
		#endif
	};

	for (size_t i = 0; i < (sizeof (declined) / sizeof (declined[0])); i++) {
		if (deflate_test_negotiate (declined[i], &options, &parameters)[0]) {
			(void) fprintf (stderr, "offer: %s\n", declined[i]);
			test_check (false, "an offer that is not valid was accepted");
		}
	}

	// a broken offer stops the list, nothing after it can be trusted
	test_check_str_eq (
		deflate_test_negotiate ("permessage-deflate; =, permessage-deflate", &options, &parameters), "", NULL
	);

	// an invalid offer is skipped, the next one is taken
	test_check_str_eq (
		deflate_test_negotiate ("permessage-deflate; unknown, permessage-deflate", &options, &parameters),
		"permessage-deflate", NULL
	);

}

static bool deflate_test_accept (const char *response, CerverHttpWebSocketDeflateParameters *parameters) {

	const CerverHttpWebSocketDeflateOptions options = deflate_test_options ();

	return cerver_http_web_socket_deflate_accept (response, strlen (response), &options, parameters);

}

// the client validates the response to its offer
static void test_deflate_client (void) {

	CerverHttpWebSocketDeflateOptions options = deflate_test_options ();
	CerverHttpWebSocketDeflateParameters parameters;

	char offer[CERVER_HTTP_WEB_SOCKET_DEFLATE_HEADER_SIZE];
	test_check (cerver_http_web_socket_deflate_offer (&options, offer, sizeof (offer)) > 0, NULL);
	test_check_str_eq (offer, "permessage-deflate; client_max_window_bits", NULL);

	options.no_context_takeover = true;
	options.window_bits = 12;
	test_check (cerver_http_web_socket_deflate_offer (&options, offer, sizeof (offer)) > 0, NULL);
	test_check_str_eq (
		offer, "permessage-deflate; server_no_context_takeover; client_no_context_takeover; client_max_window_bits=12", NULL
	);

	test_check_true (deflate_test_accept ("permessage-deflate", &parameters));
	test_check_true (deflate_test_accept ("permessage-deflate; client_max_window_bits=10", &parameters));
	test_check_unsigned_eq (parameters.client_max_window_bits, 10, NULL);
	test_check_true (deflate_test_accept ("permessage-deflate; server_no_context_takeover", &parameters));
	test_check_true (parameters.server_no_context_takeover);

	test_check_false (deflate_test_accept ("", &parameters));
	test_check_false (deflate_test_accept ("permessage-deflate, permessage-deflate", &parameters));
	test_check_false (deflate_test_accept ("x-unknown", &parameters));
	test_check_false (deflate_test_accept ("permessage-deflate; client_max_window_bits", &parameters));
	#ifdef CERVER_ZLIB
	test_check_false (deflate_test_accept ("permessage-deflate; client_max_window_bits=8", &parameters));
	#else
	test_check_true (deflate_test_accept ("permessage-deflate; client_max_window_bits=8", &parameters));
	test_check_unsigned_eq (parameters.client_max_window_bits, CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_WINDOW_BITS, NULL);
	#endif
	test_check_false (deflate_test_accept ("permessage-deflate; unknown", &parameters));

}

static const u8 deflate_test_mask[CERVER_HTTP_WEB_SOCKET_MASK_SIZE] = { 0x0A, 0x0B, 0x0C, 0x0D };

typedef struct DeflateTestSink {

	u8 *data;
	size_t size;

} DeflateTestSink;

static int deflate_test_sink (void *sink_ptr, const u8 *bytes, size_t size) {

	DeflateTestSink *sink = (DeflateTestSink *) sink_ptr;

	test_check ((sink->size + size) <= DEFLATE_TEST_OUTPUT_SIZE, "the output is too big");
	(void) memcpy (sink->data + sink->size, bytes, size);
	sink->size += size;

	return 0;

}

static CerverHttpWebSocketDeflate *deflate_test_create (
	const CerverHttpWebSocketRole role, const CerverHttpWebSocketDeflateParameters *parameters
) {

	const CerverHttpWebSocketDeflateOptions options = deflate_test_options ();

	CerverHttpWebSocketDeflate *deflate = cerver_http_web_socket_deflate_create (role, parameters, &options);
	test_check_ptr (deflate);

	return deflate;

}

// the examples of RFC 7692 section 7.2.3: "Hello" alone, and two of them with a shared window
static void test_deflate_examples (void) {

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);

	u8 output[1 << 6];
	DeflateTestSink sink = { output, 0 };

	static const u8 hello[] = { 0xf2, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00 };
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, hello, sizeof (hello), true, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (sink.size, 5, NULL);
	test_check (!memcmp (output, "Hello", 5), "the first Hello is wrong");

	// the second message uses the window of the first, the output does not have the first one anymore
	static const u8 second[] = { 0xf2, 0x00, 0x11, 0x00, 0x00 };
	(void) memset (output, 0, sizeof (output));
	sink.size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, second, sizeof (second), true, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (sink.size, 5, NULL);
	test_check (!memcmp (output, "Hello", 5), "the second Hello is wrong");

	// an empty message is a single 0x00
	CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);
	const u8 *compressed = NULL;
	size_t compressed_size = 0;
	test_check_unsigned_eq (cerver_http_web_socket_deflate_compress (server, NULL, 0, true, &compressed, &compressed_size), 0, NULL);
	test_check_unsigned_eq (compressed_size, 1, NULL);
	test_check_unsigned_eq (compressed[0], 0, NULL);

	// "Hello" alone is the same as the example
	parameters.server_no_context_takeover = true;
	CerverHttpWebSocketDeflate *alone = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_compress (alone, "Hello", 5, true, &compressed, &compressed_size), 0, NULL);
	test_check_unsigned_eq (compressed_size, sizeof (hello), NULL);
	test_check (!memcmp (compressed, hello, sizeof (hello)), "the compressed Hello is not the one of the example");

	cerver_http_web_socket_deflate_delete (client);
	cerver_http_web_socket_deflate_delete (server);
	cerver_http_web_socket_deflate_delete (alone);

}

#define DEFLATE_TEST_EMPTY_MESSAGES		4

// an empty message is a single 0x00 also after other messages of the same context
// (RFC 7692 section 7.2.3.6): the compressor gives nothing for a flush without new input,
// so it went out as a payload of 0 bytes, that the peer can not inflate
static void test_deflate_empty_messages (void) {

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);
	CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);

	u8 output[1 << 6];
	DeflateTestSink sink = { output, 0 };

	const u8 *compressed = NULL;
	size_t compressed_size = 0;

	// Hello, two empty messages and Hello again, each one inflated by the peer
	static const char *messages[DEFLATE_TEST_EMPTY_MESSAGES] = { "Hello", "", "", "Hello" };
	for (unsigned int i = 0; i < DEFLATE_TEST_EMPTY_MESSAGES; i++) {
		const size_t size = strlen (messages[i]);

		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_compress (server, size ? messages[i] : NULL, size, true, &compressed, &compressed_size), 0, NULL
		);

		if (!size) {
			test_check_unsigned_eq (compressed_size, 1, NULL);
			test_check_unsigned_eq (compressed[0], 0, NULL);
		}

		sink.size = 0;
		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_decompress (client, compressed, compressed_size, true, deflate_test_sink, &sink), 0, NULL
		);

		test_check_unsigned_eq (sink.size, size, NULL);
		test_check (!memcmp (output, messages[i], size), "the message is not the one that was compressed");
	}

	cerver_http_web_socket_deflate_delete (client);
	cerver_http_web_socket_deflate_delete (server);

}

// fills a message with text that compresses, different in each message
static void deflate_test_message (u8 *message, const size_t size, const unsigned int n) {

	for (size_t i = 0; i < size; i++) message[i] = (u8) ('a' + ((i / (n + 1)) % 26));

}

// the messages of the server go through the decompressor of the client,
// with every combination of the context takeover and the windows
static void test_deflate_round_trip (void) {

	u8 *message = (u8 *) malloc (DEFLATE_TEST_MESSAGE_SIZE);
	u8 *output = (u8 *) malloc (DEFLATE_TEST_OUTPUT_SIZE);
	test_check_ptr (message);
	test_check_ptr (output);

	for (int takeover = 0; takeover <= 1; takeover++) {
		for (u8 bits = DEFLATE_TEST_MIN_COMPRESSION_BITS; bits <= CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS; bits++) {
			CerverHttpWebSocketDeflateParameters parameters;
			(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
			parameters.server_no_context_takeover = !takeover;
			parameters.server_max_window_bits = bits;
			parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

			CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);
			CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);

			for (unsigned int n = 0; n < DEFLATE_TEST_MESSAGES; n++) {
				const size_t size = (n * DEFLATE_TEST_MESSAGE_SIZE) / DEFLATE_TEST_MESSAGES;
				deflate_test_message (message, size, n);

				const u8 *compressed = NULL;
				size_t compressed_size = 0;
				test_check_unsigned_eq (
					cerver_http_web_socket_deflate_compress (server, message, size, true, &compressed, &compressed_size), 0, NULL
				);

				// the compressed message is decompressed in pieces of 3 bytes
				DeflateTestSink sink = { output, 0 };
				for (size_t position = 0; position < compressed_size; position += 3) {
					const size_t piece = ((compressed_size - position) > 3) ? 3 : (compressed_size - position);
					test_check_unsigned_eq (
						cerver_http_web_socket_deflate_decompress (client, compressed + position, piece, false, deflate_test_sink, &sink),
						0, NULL
					);
				}

				test_check_unsigned_eq (
					cerver_http_web_socket_deflate_decompress (client, NULL, 0, true, deflate_test_sink, &sink), 0, NULL
				);
				test_check_unsigned_eq (sink.size, size, NULL);
				test_check (!memcmp (output, message, size), "the message changed in its round trip");
			}

			cerver_http_web_socket_deflate_delete (server);
			cerver_http_web_socket_deflate_delete (client);
		}
	}

	free (message);
	free (output);

}

// a message compressed in pieces, as cerver_http_web_socket_send_write () does
static void test_deflate_stream (void) {

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);
	CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);

	u8 *message = (u8 *) malloc (DEFLATE_TEST_MESSAGE_SIZE);
	u8 *output = (u8 *) malloc (DEFLATE_TEST_OUTPUT_SIZE);
	test_check_ptr (message);
	test_check_ptr (output);
	deflate_test_message (message, DEFLATE_TEST_MESSAGE_SIZE, 3);

	DeflateTestSink sink = { output, 0 };

	const size_t pieces = 7;
	const size_t piece = DEFLATE_TEST_MESSAGE_SIZE / pieces;
	for (size_t i = 0; i <= pieces; i++) {
		const bool end = (i == pieces);
		const size_t size = end ? (DEFLATE_TEST_MESSAGE_SIZE - (piece * pieces)) : piece;

		const u8 *compressed = NULL;
		size_t compressed_size = 0;
		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_compress (server, message + (i * piece), size, end, &compressed, &compressed_size), 0, NULL
		);

		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_decompress (client, compressed, compressed_size, end, deflate_test_sink, &sink), 0, NULL
		);
	}

	test_check_unsigned_eq (sink.size, DEFLATE_TEST_MESSAGE_SIZE, NULL);
	test_check (!memcmp (output, message, DEFLATE_TEST_MESSAGE_SIZE), "the streamed message changed");

	cerver_http_web_socket_deflate_delete (server);
	cerver_http_web_socket_deflate_delete (client);
	free (message);
	free (output);

}

static int deflate_test_count (void *data, CerverHttpWebSocketOpcode type, const u8 *payload, size_t size) {

	(void) type;
	(void) payload;
	(void) size;

	*((unsigned int *) data) += 1;

	return 0;

}

static const CerverHttpWebSocketReceiverHandlers deflate_test_handlers = {
	deflate_test_count, NULL, NULL, NULL, NULL
};

// a small frame that decompresses to more than the limit fails with 1009
// without decompressing it all
static void test_deflate_bomb (void) {

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);
	CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);

	u8 *zeros = (u8 *) calloc (1, DEFLATE_TEST_BOMB_SIZE);
	test_check_ptr (zeros);

	const u8 *compressed = NULL;
	size_t compressed_size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_compress (client, zeros, DEFLATE_TEST_BOMB_SIZE, true, &compressed, &compressed_size), 0, NULL
	);

	test_check (compressed_size < DEFLATE_TEST_BOMB_LIMIT, "the bomb is not small");

	u8 *frame = (u8 *) malloc (compressed_size + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE);
	test_check_ptr (frame);
	size_t size = cerver_http_web_socket_frame_header (
		frame, true, true, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, compressed_size, deflate_test_mask
	);
	(void) memcpy (frame + size, compressed, compressed_size);
	cerver_http_web_socket_mask (frame + size, compressed_size, deflate_test_mask, 0);
	size += compressed_size;

	unsigned int n_messages = 0;
	CerverHttpWebSocketReceiver receiver;
	cerver_http_web_socket_receiver_init (
		&receiver, CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, DEFLATE_TEST_BOMB_LIMIT, DEFLATE_TEST_BOMB_LIMIT,
		server, &deflate_test_handlers, &n_messages
	);

	test_check_int_eq (cerver_http_web_socket_receiver_execute (&receiver, frame, size, NULL), CERVER_HTTP_WEB_SOCKET_RECEIVE_FAILED, NULL);
	test_check_unsigned_eq (receiver.close_code, CERVER_HTTP_WEB_SOCKET_CLOSE_MESSAGE_TOO_BIG, NULL);
	test_check_unsigned_eq (n_messages, 0, NULL);
	test_check (receiver.message_capacity <= DEFLATE_TEST_BOMB_LIMIT, "the bomb was kept in memory");

	cerver_http_web_socket_receiver_end (&receiver);
	cerver_http_web_socket_deflate_delete (client);
	cerver_http_web_socket_deflate_delete (server);
	free (zeros);
	free (frame);

}

// a message whose last block (BFINAL) comes in its first fragment, and an empty last fragment
static void test_deflate_final_block (void) {

	// a stream that ends, as a peer that finishes each message writes it
	u8 compressed[1 << 6];
	CerverDeflate *stream = cerver_deflate_create (
		CERVER_DEFLATE_DEFAULT_LEVEL, CERVER_DEFLATE_MAX_WINDOW_BITS, CERVER_DEFLATE_DEFAULT_MEMORY_LEVEL
	);
	test_check_ptr (stream);
	const u8 *final_input = (const u8 *) "Final";
	size_t final_size = 5;
	size_t compressed_size = 0;
	test_check_int_eq (
		cerver_deflate_run (
			stream, &final_input, &final_size, compressed, sizeof (compressed), &compressed_size,
			CERVER_DEFLATE_FLUSH_FINISH
		),
		CERVER_DEFLATE_RESULT_DONE, NULL
	);
	cerver_deflate_delete (stream);

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);

	u8 output[1 << 6];
	for (int message = 0; message < 2; message++) {
		DeflateTestSink sink = { output, 0 };
		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_decompress (client, compressed, compressed_size, false, deflate_test_sink, &sink), 0, NULL
		);
		test_check_unsigned_eq (cerver_http_web_socket_deflate_decompress (client, NULL, 0, true, deflate_test_sink, &sink), 0, NULL);
		test_check_unsigned_eq (sink.size, 5, NULL);
		test_check (!memcmp (output, "Final", 5), "the final block is wrong");
	}

	// a block with BFINAL ends the stream of zlib, not the message: other blocks can follow it
	DeflateTestSink sink = { output, 0 };
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, compressed, compressed_size, false, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, compressed, compressed_size, true, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (sink.size, 10, NULL);
	test_check (!memcmp (output, "FinalFinal", 10), "the final blocks are wrong");

	// the example of RFC 7692 section 7.2.3.4: Hello in a block with BFINAL and then the 0x00
	// of an empty block without its tail, it was rejected because something followed the last block
	static const u8 hello[] = { 0xf3, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x00 };
	sink.size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, hello, sizeof (hello), true, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (sink.size, 5, NULL);
	test_check (!memcmp (output, "Hello", 5), "the Hello of the example is wrong");

	// the context goes on after the last block: the second message of section 7.2.3.2
	// is only a reference to the Hello that the window has
	static const u8 second[] = { 0xf2, 0x00, 0x11, 0x00, 0x00 };
	(void) memset (output, 0, sizeof (output));
	sink.size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, second, sizeof (second), true, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (sink.size, 5, NULL);
	test_check (!memcmp (output, "Hello", 5), "the Hello with the window is wrong");

	cerver_http_web_socket_deflate_delete (client);

}

// a message that ends in the middle of a block is not complete: it was given as it was,
// and the message after it failed because the inflater was still inside that block
static void test_deflate_truncated (void) {

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	u8 output[1 << 6];
	DeflateTestSink sink = { output, 0 };

	// a compressed message without a payload, an empty one is a 0x00
	CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_decompress (client, NULL, 0, true, deflate_test_sink, &sink), 1, NULL);
	cerver_http_web_socket_deflate_delete (client);

	// Hello without its last byte
	static const u8 cut[] = { 0xf2, 0x48, 0xcd, 0xc9, 0xc9, 0x07 };
	client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);
	sink.size = 0;
	test_check_unsigned_eq (cerver_http_web_socket_deflate_decompress (client, cut, sizeof (cut), true, deflate_test_sink, &sink), 1, NULL);
	cerver_http_web_socket_deflate_delete (client);

	// the frames of a connection: a compressed text without payload is a 1007 and no message,
	// it was an empty text and the 1007 was for the valid message after it
	CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);

	u8 frame[CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE];
	const size_t size = cerver_http_web_socket_frame_header (frame, true, true, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, 0, deflate_test_mask);

	unsigned int n_messages = 0;
	CerverHttpWebSocketReceiver receiver;
	cerver_http_web_socket_receiver_init (
		&receiver, CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, DEFLATE_TEST_BOMB_LIMIT, DEFLATE_TEST_BOMB_LIMIT,
		server, &deflate_test_handlers, &n_messages
	);

	test_check_int_eq (cerver_http_web_socket_receiver_execute (&receiver, frame, size, NULL), CERVER_HTTP_WEB_SOCKET_RECEIVE_FAILED, NULL);
	test_check_unsigned_eq (receiver.close_code, CERVER_HTTP_WEB_SOCKET_CLOSE_INVALID_PAYLOAD, NULL);
	test_check_unsigned_eq (n_messages, 0, NULL);

	cerver_http_web_socket_receiver_end (&receiver);
	cerver_http_web_socket_deflate_delete (server);

}

// what is not in the bytes of the peer: without its decompressor a message fails with 1011 and not
// with the 1007 of a payload that is not valid, and a size that zlib does not take in a call
// was cut to its 32 bits and reported as a success
static void test_deflate_failures (void) {

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	u8 output[1 << 6];
	DeflateTestSink sink = { output, 0 };

	static const u8 hello[] = { 0xf2, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00 };
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (NULL, hello, sizeof (hello), true, deflate_test_sink, &sink),
		CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED, NULL
	);

	CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);

	const u8 *compressed = NULL;
	size_t compressed_size = 0;

	// only zlib has a limit of the bytes of a call
	#if defined (CERVER_ZLIB) && (SIZE_MAX > UINT_MAX)
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_compress (
			server, hello, CERVER_HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX + 1, true, &compressed, &compressed_size
		), 1, NULL
	);

	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (
			server, hello, CERVER_HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX + 1, true, deflate_test_sink, &sink
		),
		CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED, NULL
	);
	#endif

	// nothing of them was taken
	test_check_unsigned_eq (cerver_http_web_socket_deflate_compress (server, "Hello", 5, true, &compressed, &compressed_size), 0, NULL);
	test_check_unsigned_eq (compressed_size, sizeof (hello), NULL);
	test_check (!memcmp (compressed, hello, sizeof (hello)), "the Hello of the compressor is wrong");

	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (server, hello, sizeof (hello), true, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (sink.size, 5, NULL);

	cerver_http_web_socket_deflate_delete (server);

}

// a message whose last block is an empty one without compression that is also the last of its stream:
// the tail that the receiver adds ends it (RFC 7692 section 7.2.1), it was taken as a message that was cut
static void test_deflate_final_tail (void) {

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);

	static const u8 last_empty[] = { 0x01 };
	u8 output[DEFLATE_TEST_SMALL_SIZE];
	DeflateTestSink sink = { output, 0 };
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, last_empty, sizeof (last_empty), true, deflate_test_sink, &sink),
		0, NULL
	);
	test_check_unsigned_eq (sink.size, 0, NULL);

	// the connection goes on
	static const u8 hello[] = { 0xf2, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00 };
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, hello, sizeof (hello), true, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (sink.size, DEFLATE_TEST_HELLO_SIZE, NULL);
	test_check (!memcmp (output, "Hello", DEFLATE_TEST_HELLO_SIZE), "the Hello after the last block is wrong");

	// a last block that ends before the last byte of the tail leaves bytes that are not a block
	static const u8 last_short[] = { 0x01, 0x00, 0x00, 0xFF, 0xFF };
	sink.size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, last_short, sizeof (last_short) - 1, true, deflate_test_sink, &sink),
		CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID, NULL
	);

	cerver_http_web_socket_deflate_delete (client);

}

// fills a message that does not compress
static void deflate_test_noise (u8 *message, const size_t size) {

	u32 state = DEFLATE_TEST_NOISE_SEED;

	for (size_t i = 0; i < size; i++) {
		state = (state * DEFLATE_TEST_NOISE_FACTOR) + DEFLATE_TEST_NOISE_STEP;
		message[i] = (u8) (state >> DEFLATE_TEST_NOISE_SHIFT);
	}

}

// compresses a message in some pieces, and returns the bytes of its whole output
static size_t deflate_test_compress_pieces (
	CerverHttpWebSocketDeflate *deflate, const u8 *message, const size_t size, const size_t pieces
) {

	size_t total = 0;

	const size_t piece = size / pieces;
	for (size_t i = 0; i < pieces; i++) {
		const bool end = ((i + 1) == pieces);
		const u8 *compressed = NULL;
		size_t compressed_size = 0;

		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_compress (
				deflate, message + (i * piece), end ? (size - (i * piece)) : piece, end,
				&compressed, &compressed_size
			),
			0, NULL
		);

		total += compressed_size;
	}

	return total;

}

// the output of a message never passes its bound, with bytes that compress and with bytes that do not,
// in one call and in several
static void test_deflate_bound (void) {

	test_check_unsigned_eq (cerver_http_web_socket_deflate_bound (NULL, DEFLATE_TEST_MESSAGE_SIZE), 0, NULL);

	u8 *message = (u8 *) malloc (DEFLATE_TEST_MESSAGE_SIZE);
	test_check_ptr (message);

	for (u8 bits = DEFLATE_TEST_MIN_COMPRESSION_BITS; bits <= CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS; bits++) {
		CerverHttpWebSocketDeflateParameters parameters;
		(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
		parameters.server_max_window_bits = bits;
		parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
		CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);

		const size_t bound = cerver_http_web_socket_deflate_bound (server, DEFLATE_TEST_MESSAGE_SIZE);
		test_check (bound >= DEFLATE_TEST_MESSAGE_SIZE, "the bound is smaller than the message");

		deflate_test_noise (message, DEFLATE_TEST_MESSAGE_SIZE);
		for (size_t pieces = 1; pieces <= DEFLATE_TEST_PIECES; pieces++) {
			test_check (
				deflate_test_compress_pieces (server, message, DEFLATE_TEST_MESSAGE_SIZE, pieces) <= bound,
				"a message that does not compress passed its bound"
			);
		}

		deflate_test_message (message, DEFLATE_TEST_MESSAGE_SIZE, bits);
		test_check (
			deflate_test_compress_pieces (server, message, DEFLATE_TEST_MESSAGE_SIZE, DEFLATE_TEST_PIECES) <= bound,
			"a message passed its bound"
		);

		cerver_http_web_socket_deflate_delete (server);
	}

	free (message);

}

// the parameters of the compression that takes the least memory, as the server answers an offer
static CerverHttpWebSocketDeflateParameters deflate_test_degraded (const bool client_bits) {

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_no_context_takeover = true;
	parameters.client_no_context_takeover = true;
	parameters.server_max_window_bits = DEFLATE_TEST_DEGRADED_BITS;
	parameters.server_max_window_bits_set = true;
	parameters.client_max_window_bits = client_bits ?
		DEFLATE_TEST_DEGRADED_BITS : CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits_set = client_bits;

	return parameters;

}

// a budget without connections: its values, and the methods with NULL
static void test_deflate_budget_values (void) {

	test_check_unsigned_eq (cerver_http_web_socket_deflate_budget_limit (NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_budget_used (NULL), 0, NULL);
	cerver_http_web_socket_deflate_budget_set_limit (NULL, DEFLATE_TEST_MESSAGE_SIZE);
	cerver_http_web_socket_deflate_budget_delete (NULL);

	CerverHttpWebSocketDeflateBudget *budget = cerver_http_web_socket_deflate_budget_create (DEFLATE_TEST_MESSAGE_SIZE);
	test_check_ptr (budget);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_budget_limit (budget), DEFLATE_TEST_MESSAGE_SIZE, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_budget_used (budget), 0, NULL);

	cerver_http_web_socket_deflate_budget_set_limit (budget, 0);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_budget_limit (budget), 0, NULL);

	cerver_http_web_socket_deflate_budget_delete (budget);

	// the options do not have a budget until they are given one
	const CerverHttpWebSocketDeflateOptions options = deflate_test_options ();
	test_check_null_ptr (options.budget);

	// a smaller window costs less, and the cost needs its arguments
	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	const CerverHttpWebSocketDeflateParameters degraded = deflate_test_degraded (true);

	const size_t cost = cerver_http_web_socket_deflate_cost (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters, &options);
	test_check (cost > 0, "a compression has no cost");
	test_check (
		cerver_http_web_socket_deflate_cost (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &degraded, &options) < cost,
		"the smallest compression does not cost less"
	);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_cost (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, NULL, &options), 0, NULL);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_cost (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters, NULL), 0, NULL);

}

// the server gives the usual parameters while they fit in its budget, then the ones that take
// the least memory, and then it declines; what a connection took goes back when it ends
static void test_deflate_budget (void) {

	CerverHttpWebSocketDeflateOptions options = deflate_test_options ();
	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	const CerverHttpWebSocketDeflateParameters degraded = deflate_test_degraded (false);

	const size_t cost = cerver_http_web_socket_deflate_cost (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters, &options);
	const size_t least = cerver_http_web_socket_deflate_cost (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &degraded, &options);

	// the budget has room for a usual connection and for one that takes the least
	options.budget = cerver_http_web_socket_deflate_budget_create (cost + least);
	test_check_ptr (options.budget);

	CerverHttpWebSocketDeflateParameters first;
	test_check_str_eq (deflate_test_negotiate ("permessage-deflate", &options, &first), "permessage-deflate", NULL);
	CerverHttpWebSocketDeflate *usual = cerver_http_web_socket_deflate_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &first, &options);
	test_check_ptr (usual);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_budget_used (options.budget), cost, NULL);

	// a client that did not offer its window is not told one
	CerverHttpWebSocketDeflateParameters second;
	test_check_str_eq (
		deflate_test_negotiate ("permessage-deflate", &options, &second),
		"permessage-deflate; server_no_context_takeover; client_no_context_takeover; server_max_window_bits=9", NULL
	);
	test_check_false (second.client_max_window_bits_set);

	// a client that offered its window gets the small one, and one that asked for less keeps it
	CerverHttpWebSocketDeflateParameters offered;
	test_check (
		deflate_test_negotiate ("permessage-deflate; client_max_window_bits", &options, &offered)[0],
		"an offer with the window of the client was declined"
	);
	test_check_true (offered.client_max_window_bits_set);
	test_check_unsigned_eq (offered.client_max_window_bits, DEFLATE_TEST_DEGRADED_BITS, NULL);
	test_check_true (offered.client_no_context_takeover);

	test_check (
		deflate_test_negotiate ("permessage-deflate; client_max_window_bits=8", &options, &offered)[0],
		"an offer with a small window of the client was declined"
	);
	test_check_unsigned_eq (offered.client_max_window_bits, CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_WINDOW_BITS, NULL);

	CerverHttpWebSocketDeflate *smallest = cerver_http_web_socket_deflate_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &second, &options);
	test_check_ptr (smallest);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_budget_used (options.budget), cost + least, NULL);

	// nothing else fits
	CerverHttpWebSocketDeflateParameters third;
	test_check_str_eq (deflate_test_negotiate ("permessage-deflate", &options, &third), "", NULL);
	test_check_str_eq (
		deflate_test_negotiate ("permessage-deflate; client_max_window_bits", &options, &third), "", NULL
	);

	// without a limit everything fits again, and the connections that were accepted are not touched
	cerver_http_web_socket_deflate_budget_set_limit (options.budget, 0);
	test_check_str_eq (deflate_test_negotiate ("permessage-deflate", &options, &third), "permessage-deflate", NULL);
	cerver_http_web_socket_deflate_budget_set_limit (options.budget, cost + least);

	// the connection with the least memory works, and it releases its compressor after each message
	const u8 *compressed = NULL;
	size_t compressed_size = 0;
	for (int message = 0; message < DEFLATE_TEST_PIECES; message++) {
		test_check_unsigned_eq (
			cerver_http_web_socket_deflate_compress (smallest, "Hello", DEFLATE_TEST_HELLO_SIZE, true, &compressed, &compressed_size),
			0, NULL
		);
		test_check_unsigned_eq (compressed_size, DEFLATE_TEST_HELLO_SIZE + 2, NULL);

		#ifndef CERVER_ZLIB
		test_check_null_ptr (smallest->compressor);
		#endif
	}

	// what a connection took goes back to the budget, and the usual parameters fit again
	cerver_http_web_socket_deflate_delete (usual);
	test_check_unsigned_eq (cerver_http_web_socket_deflate_budget_used (options.budget), least, NULL);
	test_check_str_eq (deflate_test_negotiate ("permessage-deflate", &options, &third), "permessage-deflate", NULL);

	// a connection can outlive the owner of its budget
	cerver_http_web_socket_deflate_budget_delete (options.budget);
	cerver_http_web_socket_deflate_delete (smallest);

}

#ifndef CERVER_ZLIB

// compresses a message as a client with the largest window does
static size_t deflate_test_client_message (const u8 *message, const size_t size, u8 *output, const size_t output_size) {

	CerverDeflate *stream = cerver_deflate_create (
		CERVER_DEFLATE_DEFAULT_LEVEL, CERVER_DEFLATE_MAX_WINDOW_BITS, CERVER_DEFLATE_DEFAULT_MEMORY_LEVEL
	);
	test_check_ptr (stream);

	const u8 *input = message;
	size_t input_size = size;
	size_t produced = 0;
	test_check_int_eq (
		cerver_deflate_run (stream, &input, &input_size, output, output_size, &produced, CERVER_DEFLATE_FLUSH_SYNC),
		CERVER_DEFLATE_RESULT_DONE, NULL
	);

	cerver_deflate_delete (stream);

	// without the tail of its flush
	return produced - DEFLATE_TEST_TAIL_SIZE;

}

// the server reads the messages of a client with the largest window, unless its response told the client
// a smaller one (RFC 7692 section 7.2.2): what the client offered is only a hint
static void test_deflate_window (void) {

	// the second half of the message is the first one again, farther than a small window
	u8 *message = (u8 *) malloc (DEFLATE_TEST_MESSAGE_SIZE);
	u8 *compressed = (u8 *) malloc (DEFLATE_TEST_MESSAGE_SIZE);
	u8 *output = (u8 *) malloc (DEFLATE_TEST_OUTPUT_SIZE);
	test_check_ptr (message);
	test_check_ptr (compressed);
	test_check_ptr (output);

	deflate_test_noise (message, DEFLATE_TEST_MESSAGE_SIZE / 2);
	(void) memcpy (message + (DEFLATE_TEST_MESSAGE_SIZE / 2), message, DEFLATE_TEST_MESSAGE_SIZE / 2);

	const size_t compressed_size = deflate_test_client_message (
		message, DEFLATE_TEST_MESSAGE_SIZE, compressed, DEFLATE_TEST_MESSAGE_SIZE
	);
	test_check (compressed_size < DEFLATE_TEST_MESSAGE_SIZE, "the far half of the message was not a match");

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = DEFLATE_TEST_DEGRADED_BITS;

	// the client was not told its window
	CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);
	DeflateTestSink sink = { output, 0 };
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (server, compressed, compressed_size, true, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (sink.size, DEFLATE_TEST_MESSAGE_SIZE, NULL);
	test_check (!memcmp (output, message, DEFLATE_TEST_MESSAGE_SIZE), "the message with the far match is wrong");
	cerver_http_web_socket_deflate_delete (server);

	// the client was told its window, and it did not keep to it
	parameters.client_max_window_bits_set = true;
	server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);
	sink.size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (server, compressed, compressed_size, true, deflate_test_sink, &sink),
		CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID, NULL
	);
	cerver_http_web_socket_deflate_delete (server);

	// the same from the other side: a client reads the messages of a server with the largest window,
	// unless the response told the window of the server
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = DEFLATE_TEST_DEGRADED_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);
	sink.size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, compressed, compressed_size, true, deflate_test_sink, &sink), 0, NULL
	);
	test_check_unsigned_eq (sink.size, DEFLATE_TEST_MESSAGE_SIZE, NULL);
	test_check (!memcmp (output, message, DEFLATE_TEST_MESSAGE_SIZE), "the message of the server is wrong");
	cerver_http_web_socket_deflate_delete (client);

	parameters.server_max_window_bits_set = true;
	client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);
	sink.size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (client, compressed, compressed_size, true, deflate_test_sink, &sink),
		CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID, NULL
	);
	cerver_http_web_socket_deflate_delete (client);

	free (message);
	free (compressed);
	free (output);

}

#endif

// a sink that counts what it receives and stops over a limit, as the receiver of a connection does
typedef struct DeflateTestLimit {

	size_t received;
	size_t limit;

} DeflateTestLimit;

static int deflate_test_limit_sink (void *limit_ptr, const u8 *bytes, size_t size) {

	DeflateTestLimit *limit = (DeflateTestLimit *) limit_ptr;

	(void) bytes;

	limit->received += size;

	return (limit->received > limit->limit) ? 1 : 0;

}

// the decompression of a message stops when its sink says so: a message of zeros that is a thousand times
// bigger than its bytes gives the limit and one more piece, not all of it
static void test_deflate_stopped (void) {

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *server = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters);
	CerverHttpWebSocketDeflate *client = deflate_test_create (CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &parameters);

	u8 *zeros = (u8 *) calloc (1, DEFLATE_TEST_BOMB_SIZE);
	test_check_ptr (zeros);

	const u8 *compressed = NULL;
	size_t compressed_size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_compress (server, zeros, DEFLATE_TEST_BOMB_SIZE, true, &compressed, &compressed_size),
		0, NULL
	);
	test_check (compressed_size < DEFLATE_TEST_BOMB_LIMIT, "the zeros were not compressed");

	DeflateTestLimit limit = { 0, DEFLATE_TEST_BOMB_LIMIT };
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_decompress (
			client, compressed, compressed_size, true, deflate_test_limit_sink, &limit
		),
		CERVER_HTTP_WEB_SOCKET_INFLATE_STOPPED, NULL
	);

	test_check (limit.received > DEFLATE_TEST_BOMB_LIMIT, "the sink did not get over its limit");
	test_check (
		limit.received <= (DEFLATE_TEST_BOMB_LIMIT + DEFLATE_TEST_PIECE_SIZE),
		"the decompression went on after its sink stopped it"
	);

	free (zeros);

	cerver_http_web_socket_deflate_delete (server);
	cerver_http_web_socket_deflate_delete (client);

}

// a memory level out of its range is an error, also one whose lowest byte is a valid level
static void test_deflate_memory_level (void) {

	CerverHttpWebSocketDeflateOptions options = deflate_test_options ();
	options.memory_level = DEFLATE_TEST_MEMORY_LEVEL_WRAPPED;

	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));
	parameters.server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	parameters.client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	CerverHttpWebSocketDeflate *server = cerver_http_web_socket_deflate_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &parameters, &options);
	test_check_ptr (server);

	const u8 *compressed = NULL;
	size_t compressed_size = 0;
	test_check_unsigned_eq (
		cerver_http_web_socket_deflate_compress (server, "Hello", DEFLATE_TEST_HELLO_SIZE, true, &compressed, &compressed_size),
		1, NULL
	);

	cerver_http_web_socket_deflate_delete (server);

}

void web_socket_tests_deflate (void) {

	(void) printf ("Testing WebSocket permessage-deflate...\n");

	// cerver always compresses: with its own code, or with zlib
	test_check_true (cerver_http_web_socket_deflate_available ());

	test_run (test_deflate_negotiate);
	test_run (test_deflate_declined);
	test_run (test_deflate_client);

	test_run (test_deflate_examples);
	test_run (test_deflate_empty_messages);
	test_run (test_deflate_round_trip);
	test_run (test_deflate_stream);
	test_run (test_deflate_bomb);
	test_run (test_deflate_final_block);
	test_run (test_deflate_truncated);
	test_run (test_deflate_failures);
	test_run (test_deflate_final_tail);
	test_run (test_deflate_bound);
	test_run (test_deflate_budget_values);
	test_run (test_deflate_budget);
	test_run (test_deflate_stopped);
	test_run (test_deflate_memory_level);

	#ifndef CERVER_ZLIB
	test_run (test_deflate_window);
	#endif

	(void) printf ("Done!\n");

}
