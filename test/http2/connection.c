#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/frame.h>

#include "cerver/http/http2/internal.h"

#include "../test.h"
#include "http2.h"

// the first frame of a client after its preface: an empty SETTINGS
#define CONNECTION_TEST_FRAME_SIZE			9

static const char connection_test_frame[CONNECTION_TEST_FRAME_SIZE] = { 0, 0, 0, 4, 0, 0, 0, 0, 0 };

static const char connection_test_preface[] = HTTP2_CLIENT_PREFACE;

// a request of HTTP/1.1 that shares nothing with the preface, and one that shares its first bytes
static const char *connection_test_request = "GET / HTTP/1.1\r\n\r\n";
static const char *connection_test_similar = "PRI * HTTP/1.1\r\n\r\n";
#define CONNECTION_TEST_SIMILAR_MATCHED		11

static void test_connection_preface_whole (void) {

	Http2Preface preface;
	(void) memset (&preface, 0, sizeof (Http2Preface));

	size_t consumed = 0;
	test_check_unsigned_eq (
		http2_preface_match (&preface, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE, &consumed),
		HTTP2_PREFACE_MATCH_YES, NULL
	);
	test_check_true (consumed == HTTP2_CLIENT_PREFACE_SIZE);
	test_check_true (preface.matched == HTTP2_CLIENT_PREFACE_SIZE);

}

// the frames that came with the preface are not part of it
static void test_connection_preface_frames (void) {

	char bytes[HTTP2_CLIENT_PREFACE_SIZE + CONNECTION_TEST_FRAME_SIZE];
	(void) memcpy (bytes, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	(void) memcpy (bytes + HTTP2_CLIENT_PREFACE_SIZE, connection_test_frame, CONNECTION_TEST_FRAME_SIZE);

	Http2Preface preface;
	(void) memset (&preface, 0, sizeof (Http2Preface));

	size_t consumed = 0;
	test_check_unsigned_eq (
		http2_preface_match (&preface, bytes, sizeof (bytes), &consumed), HTTP2_PREFACE_MATCH_YES, NULL
	);
	test_check_true (consumed == HTTP2_CLIENT_PREFACE_SIZE);

}

// the preface cut at each of its bytes, and one byte at a time
static void test_connection_preface_split (void) {

	for (size_t first = 1; first < HTTP2_CLIENT_PREFACE_SIZE; first++) {
		Http2Preface preface;
		(void) memset (&preface, 0, sizeof (Http2Preface));

		size_t consumed = 0;
		test_check_unsigned_eq (
			http2_preface_match (&preface, HTTP2_CLIENT_PREFACE, first, &consumed), HTTP2_PREFACE_MATCH_MORE, NULL
		);
		test_check_true (consumed == first);

		test_check_unsigned_eq (
			http2_preface_match (
				&preface, &connection_test_preface[first], HTTP2_CLIENT_PREFACE_SIZE - first, &consumed
			),
			HTTP2_PREFACE_MATCH_YES, NULL
		);
		test_check_true (consumed == (HTTP2_CLIENT_PREFACE_SIZE - first));
	}

	Http2Preface preface;
	(void) memset (&preface, 0, sizeof (Http2Preface));

	for (size_t index = 0; index < HTTP2_CLIENT_PREFACE_SIZE; index++) {
		size_t consumed = 0;
		const Http2PrefaceMatch match = http2_preface_match (&preface, &connection_test_preface[index], 1, &consumed);

		test_check_unsigned_eq (
			match, ((index + 1) == HTTP2_CLIENT_PREFACE_SIZE) ? HTTP2_PREFACE_MATCH_YES : HTTP2_PREFACE_MATCH_MORE, NULL
		);
		test_check_true (consumed == 1);
	}

}

static void test_connection_preface_other (void) {

	Http2Preface preface;
	(void) memset (&preface, 0, sizeof (Http2Preface));

	size_t consumed = 1;
	test_check_unsigned_eq (
		http2_preface_match (&preface, connection_test_request, strlen (connection_test_request), &consumed),
		HTTP2_PREFACE_MATCH_NO, NULL
	);
	test_check_true (consumed == 0);
	test_check_true (preface.matched == 0);

	// the bytes that are like the ones of the preface are not consumed either: its parser gets them all
	test_check_unsigned_eq (
		http2_preface_match (&preface, connection_test_similar, strlen (connection_test_similar), &consumed),
		HTTP2_PREFACE_MATCH_NO, NULL
	);
	test_check_true (consumed == 0);
	test_check_true (preface.matched == 0);

}

// bytes that stop matching after some that did: the ones that matched are still known, they are the first ones
// of the preface
static void test_connection_preface_stops (void) {

	Http2Preface preface;
	(void) memset (&preface, 0, sizeof (Http2Preface));

	size_t consumed = 0;
	test_check_unsigned_eq (
		http2_preface_match (&preface, connection_test_similar, CONNECTION_TEST_SIMILAR_MATCHED, &consumed),
		HTTP2_PREFACE_MATCH_MORE, NULL
	);
	test_check_true (consumed == CONNECTION_TEST_SIMILAR_MATCHED);

	test_check_unsigned_eq (
		http2_preface_match (
			&preface, connection_test_similar + CONNECTION_TEST_SIMILAR_MATCHED,
			strlen (connection_test_similar) - CONNECTION_TEST_SIMILAR_MATCHED, &consumed
		),
		HTTP2_PREFACE_MATCH_NO, NULL
	);
	test_check_true (consumed == 0);
	test_check_true (preface.matched == CONNECTION_TEST_SIMILAR_MATCHED);
	test_check_true (!memcmp (HTTP2_CLIENT_PREFACE, connection_test_similar, preface.matched));

}

void http2_tests_connection (void) {

	(void) printf ("\nTesting HTTP/2 connection...\n");

	test_run (test_connection_preface_whole);
	test_run (test_connection_preface_frames);
	test_run (test_connection_preface_split);
	test_run (test_connection_preface_other);
	test_run (test_connection_preface_stops);

	(void) printf ("Done!\n");

}
