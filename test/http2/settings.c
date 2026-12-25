#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// only the header that has every part of HTTP: a cerver of HTTP/2 needs no other one
#include <cerver/http/http.h>

#include "../test.h"
#include "http2.h"

// a byte that the settings and the stats do not have after they are set
#define SETTINGS_TEST_FILL					0xEE

#define SETTINGS_TEST_STREAMS				16
#define SETTINGS_TEST_TIMEOUT				2

static void test_settings_init (void) {

	Http2Settings settings;
	(void) memset (&settings, SETTINGS_TEST_FILL, sizeof (Http2Settings));

	cerver_http_http2_settings_init (&settings);

	test_check_unsigned_eq (settings.max_concurrent_streams, 128, NULL);
	test_check_unsigned_eq (settings.initial_window_size, 65535, NULL);
	test_check_unsigned_eq (settings.max_frame_size, 16384, NULL);
	test_check_unsigned_eq (settings.header_table_size, 4096, NULL);
	test_check_unsigned_eq (settings.max_header_list_size, 65536, NULL);
	test_check_unsigned_eq (settings.settings_timeout, 8, NULL);
	test_check_unsigned_eq (settings.abuse_window, 32, NULL);
	test_check_unsigned_eq (settings.max_resets, 512, NULL);
	test_check_unsigned_eq (settings.max_control_frames, 2048, NULL);

	cerver_http_http2_settings_init (NULL);

}

// a cerver serves HTTP/2 only after it is asked to, and stops when it is asked to
static void test_settings_enable (void) {

	CerverHttp *http_cerver = cerver_http_create (NULL);
	test_check_ptr (http_cerver);

	test_check_false (cerver_http_get_http2 (http_cerver));
	test_check_null_ptr (cerver_http_get_http2_settings (http_cerver));

	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);
	test_check_true (cerver_http_get_http2 (http_cerver));

	const Http2Settings *settings = cerver_http_get_http2_settings (http_cerver);
	test_check_ptr (settings);
	test_check_unsigned_eq (settings->max_concurrent_streams, HTTP2_DEFAULT_MAX_CONCURRENT_STREAMS, NULL);
	test_check_unsigned_eq (settings->initial_window_size, HTTP2_WINDOW_DEFAULT_SIZE, NULL);

	// asking again keeps what it has
	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);
	test_check_ptr_eq (cerver_http_get_http2_settings (http_cerver), settings);

	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, false), 0, NULL);
	test_check_false (cerver_http_get_http2 (http_cerver));
	test_check_null_ptr (cerver_http_get_http2_settings (http_cerver));

	test_check_unsigned_eq (cerver_http_set_http2 (NULL, true), 1, NULL);
	test_check_false (cerver_http_get_http2 (NULL));
	test_check_null_ptr (cerver_http_get_http2_settings (NULL));

	// a cerver that serves it is deleted with its settings
	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	cerver_http_delete (http_cerver);

}

static void test_settings_set (void) {

	CerverHttp *http_cerver = cerver_http_create (NULL);
	test_check_ptr (http_cerver);

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_concurrent_streams = SETTINGS_TEST_STREAMS;
	settings.settings_timeout = SETTINGS_TEST_TIMEOUT;

	// a cerver that does not serve HTTP/2 has no settings to set
	test_check_unsigned_eq (cerver_http_set_http2_settings (http_cerver, &settings), 1, NULL);

	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	test_check_unsigned_eq (cerver_http_set_http2_settings (http_cerver, &settings), 0, NULL);

	const Http2Settings *kept = cerver_http_get_http2_settings (http_cerver);
	test_check_ptr (kept);
	test_check_ptr_ne (kept, &settings);
	test_check_unsigned_eq (kept->max_concurrent_streams, SETTINGS_TEST_STREAMS, NULL);
	test_check_unsigned_eq (kept->settings_timeout, SETTINGS_TEST_TIMEOUT, NULL);

	test_check_unsigned_eq (cerver_http_set_http2_settings (http_cerver, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_http2_settings (NULL, &settings), 1, NULL);

	cerver_http_delete (http_cerver);

}

// sets the settings with one value changed, and returns what the cerver answered
static u8 test_settings_try (CerverHttp *http_cerver, void (*change) (Http2Settings *settings)) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);

	change (&settings);

	return cerver_http_set_http2_settings (http_cerver, &settings);

}

static void test_settings_no_streams (Http2Settings *settings) { settings->max_concurrent_streams = 0; }

static void test_settings_window_max (Http2Settings *settings) {

	settings->initial_window_size = HTTP2_MAX_INITIAL_WINDOW_SIZE;

}

static void test_settings_window_above (Http2Settings *settings) {

	settings->initial_window_size = HTTP2_MAX_INITIAL_WINDOW_SIZE + 1;

}

static void test_settings_window_none (Http2Settings *settings) { settings->initial_window_size = 0; }

static void test_settings_frame_below (Http2Settings *settings) {

	settings->max_frame_size = HTTP2_FRAME_DEFAULT_MAX_SIZE - 1;

}

static void test_settings_frame_max (Http2Settings *settings) { settings->max_frame_size = HTTP2_FRAME_MAX_SIZE; }

static void test_settings_frame_above (Http2Settings *settings) {

	settings->max_frame_size = HTTP2_FRAME_MAX_SIZE + 1;

}

static void test_settings_table_max (Http2Settings *settings) {

	settings->header_table_size = HTTP2_HPACK_MAX_TABLE_SIZE;

}

static void test_settings_table_above (Http2Settings *settings) {

	settings->header_table_size = HTTP2_HPACK_MAX_TABLE_SIZE + 1;

}

static void test_settings_table_none (Http2Settings *settings) { settings->header_table_size = 0; }

static void test_settings_no_window (Http2Settings *settings) { settings->abuse_window = 0; }
static void test_settings_no_share (Http2Settings *settings) { settings->pool_share = 0; }
static void test_settings_large_share (Http2Settings *settings) { settings->pool_share = HTTP2_MAX_POOL_SHARE + 1; }

static void test_settings_no_tunnels_limit (Http2Settings *settings) { settings->max_web_sockets = 0; }

static void test_settings_no_timeout (Http2Settings *settings) { settings->settings_timeout = 0; }

// each limit at its edge: the value that is taken, and the first one that is not
static void test_settings_ranges (void) {

	CerverHttp *http_cerver = cerver_http_create (NULL);
	test_check_ptr (http_cerver);

	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_no_streams), 1, NULL);

	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_window_max), 0, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_window_above), 1, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_window_none), 1, NULL);

	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_frame_below), 1, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_frame_max), 0, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_frame_above), 1, NULL);

	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_table_max), 0, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_table_above), 1, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_table_none), 0, NULL);

	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_no_window), 1, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_no_share), 1, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_large_share), 1, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_no_tunnels_limit), 0, NULL);
	test_check_unsigned_eq (test_settings_try (http_cerver, test_settings_no_timeout), 0, NULL);

	// a refused value leaves the settings that the cerver had: the last ones that were taken
	const Http2Settings *kept = cerver_http_get_http2_settings (http_cerver);
	test_check_ptr (kept);
	test_check_unsigned_eq (kept->settings_timeout, 0, NULL);
	test_check_unsigned_eq (kept->abuse_window, HTTP2_DEFAULT_ABUSE_WINDOW, NULL);

	cerver_http_delete (http_cerver);

}

static void test_settings_stats (void) {

	CerverHttp *http_cerver = cerver_http_create (NULL);
	test_check_ptr (http_cerver);

	Http2Stats stats;
	(void) memset (&stats, SETTINGS_TEST_FILL, sizeof (Http2Stats));

	// a cerver that does not serve HTTP/2 has stats of 0
	test_check_unsigned_eq (cerver_http_get_http2_stats (http_cerver, &stats), 0, NULL);
	test_check_true (stats.n_connections == 0);
	test_check_true (stats.n_active_connections == 0);
	test_check_true (stats.n_streams == 0);
	test_check_true (stats.n_refused_streams == 0);
	test_check_true (stats.n_reset_streams == 0);
	test_check_true (stats.n_stream_errors == 0);
	test_check_true (stats.n_connection_errors == 0);
	test_check_true (stats.n_abuse_connections == 0);

	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	(void) memset (&stats, SETTINGS_TEST_FILL, sizeof (Http2Stats));
	test_check_unsigned_eq (cerver_http_get_http2_stats (http_cerver, &stats), 0, NULL);
	test_check_true (stats.n_connections == 0);
	test_check_true (stats.n_abuse_connections == 0);

	test_check_unsigned_eq (cerver_http_get_http2_stats (http_cerver, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_get_http2_stats (NULL, &stats), 1, NULL);

	cerver_http_delete (http_cerver);

}

void http2_tests_settings (void) {

	(void) printf ("\nTesting HTTP/2 settings...\n");

	test_run (test_settings_init);
	test_run (test_settings_enable);
	test_run (test_settings_set);
	test_run (test_settings_ranges);
	test_run (test_settings_stats);

	(void) printf ("Done!\n");

}
