#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cerver/types/types.h"

#include "cerver/events/internal.h"

#include "cerver/http/core/http.h"
#include "cerver/http/http2/connection.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/stream.h"

// the time between two looks at the connections of a cerver that stops
#define HTTP2_SERVER_WAIT_NANOSECONDS			1000000L

#pragma region settings

void http2_settings_init (Http2Settings *settings) {

	if (settings) {
		settings->max_concurrent_streams = HTTP2_DEFAULT_MAX_CONCURRENT_STREAMS;
		settings->initial_window_size = HTTP2_WINDOW_DEFAULT_SIZE;
		settings->max_frame_size = HTTP2_FRAME_DEFAULT_MAX_SIZE;
		settings->header_table_size = HTTP2_HPACK_DEFAULT_TABLE_SIZE;
		settings->max_header_list_size = HTTP2_DEFAULT_MAX_HEADER_LIST_SIZE;

		settings->settings_timeout = HTTP2_DEFAULT_SETTINGS_TIMEOUT;

		settings->abuse_window = HTTP2_DEFAULT_ABUSE_WINDOW;
		settings->max_resets = HTTP2_DEFAULT_MAX_RESETS;
		settings->max_control_frames = HTTP2_DEFAULT_MAX_CONTROL_FRAMES;

		settings->max_buffered_size = HTTP2_DEFAULT_MAX_BUFFERED_SIZE;

		settings->max_stream_output = HTTP2_DEFAULT_MAX_STREAM_OUTPUT;
		settings->max_output = HTTP2_DEFAULT_MAX_OUTPUT;

		settings->goaway_timeout = HTTP2_DEFAULT_GOAWAY_TIMEOUT;
	}

}

// the values that a SETTINGS frame can carry, and the ones that a connection can work with
static bool http2_settings_are_valid (const Http2Settings *settings) {

	return (settings->max_concurrent_streams > 0)
		&& (settings->initial_window_size <= HTTP2_WINDOW_MAX_SIZE)
		&& (settings->max_frame_size >= HTTP2_FRAME_DEFAULT_MAX_SIZE)
		&& (settings->max_frame_size <= HTTP2_FRAME_MAX_SIZE)
		&& (settings->header_table_size <= HTTP2_HPACK_MAX_TABLE_SIZE)
		&& (settings->abuse_window > 0)
		&& (settings->max_stream_output > 0)
		&& (settings->max_output > 0);

}

#pragma endregion

#pragma region cerver

void http2_server_delete (HttpCerver *http_cerver) {

	if (http_cerver) {
		free (http_cerver->http2);
		http_cerver->http2 = NULL;
	}

}

static bool http2_server_is_quiet (const Http2Server *server) {

	return !__atomic_load_n (&server->n_busy, __ATOMIC_ACQUIRE);

}

// returns true when the connections are done before the deadline, in the milliseconds of event_clock_milliseconds ()
static bool http2_server_wait (const Http2Server *server, const u64 deadline) {

	const struct timespec interval = { 0, HTTP2_SERVER_WAIT_NANOSECONDS };

	while (
		!http2_server_is_quiet (server)
		&& ((deadline == EVENT_LOOP_GROUP_NO_DEADLINE) || (event_clock_milliseconds () < deadline))
	) {
		(void) nanosleep (&interval, NULL);
	}

	return http2_server_is_quiet (server);

}

bool http2_server_quiesce (
	HttpCerver *http_cerver, const bool reject, const u64 deadline
) {

	bool quiet = true;

	Http2Server *server = http_cerver ? http_cerver->http2 : NULL;
	if (server) {
		if (reject) __atomic_store_n (&server->rejecting, true, __ATOMIC_RELEASE);

		quiet = http2_server_wait (server, event_loop_group_quiet_deadline (deadline));

		// the time ended: what the thpool did not get is refused
		__atomic_store_n (&server->rejecting, true, __ATOMIC_RELEASE);
		if (!quiet) quiet = http2_server_wait (server, deadline);
	}

	return quiet;

}

static u8 http2_server_create (HttpCerver *http_cerver) {

	u8 retval = 0;

	if (!http_cerver->http2) {
		Http2Server *server = (Http2Server *) calloc (1, sizeof (Http2Server));
		if (server) {
			http2_settings_init (&server->settings);
			server->tail_limit = HTTP2_CONNECTION_TAIL_LIMIT;
		}

		else retval = 1;

		http_cerver->http2 = server;
	}

	return retval;

}

u8 http_cerver_set_http2 (
	HttpCerver *http_cerver, const bool enable
) {

	u8 retval = 1;

	if (http_cerver) {
		if (enable) retval = http2_server_create (http_cerver);

		else {
			http2_server_delete (http_cerver);
			retval = 0;
		}
	}

	return retval;

}

bool http_cerver_get_http2 (
	const HttpCerver *http_cerver
) {

	return http_cerver && http_cerver->http2;

}

u8 http_cerver_set_http2_settings (
	HttpCerver *http_cerver, const Http2Settings *settings
) {

	u8 retval = 1;

	if (http_cerver && http_cerver->http2 && settings && http2_settings_are_valid (settings)) {
		http_cerver->http2->settings = *settings;

		retval = 0;
	}

	return retval;

}

const Http2Settings *http_cerver_get_http2_settings (
	const HttpCerver *http_cerver
) {

	return (http_cerver && http_cerver->http2) ? &http_cerver->http2->settings : NULL;

}

void http_cerver_get_http2_stats (
	const HttpCerver *http_cerver, Http2Stats *stats
) {

	if (stats) {
		(void) memset (stats, 0, sizeof (Http2Stats));

		if (http_cerver && http_cerver->http2) {
			const Http2Stats *source = &http_cerver->http2->stats;

			stats->n_connections = __atomic_load_n (&source->n_connections, __ATOMIC_RELAXED);
			stats->n_active_connections = __atomic_load_n (&source->n_active_connections, __ATOMIC_RELAXED);
			stats->n_streams = __atomic_load_n (&source->n_streams, __ATOMIC_RELAXED);
			stats->n_refused_streams = __atomic_load_n (&source->n_refused_streams, __ATOMIC_RELAXED);
			stats->n_reset_streams = __atomic_load_n (&source->n_reset_streams, __ATOMIC_RELAXED);
			stats->n_stream_errors = __atomic_load_n (&source->n_stream_errors, __ATOMIC_RELAXED);
			stats->n_connection_errors = __atomic_load_n (&source->n_connection_errors, __ATOMIC_RELAXED);
			stats->n_abuse_connections = __atomic_load_n (&source->n_abuse_connections, __ATOMIC_RELAXED);
		}
	}

}

#pragma endregion
