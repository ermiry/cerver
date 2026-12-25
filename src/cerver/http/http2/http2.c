#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/core/data.h"

#include "cerver/http/core/types.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/stream.h"

#pragma region settings

void cerver_http_http2_settings_init (Http2Settings *settings) {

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

		settings->pool_share = HTTP2_DEFAULT_POOL_SHARE;

		settings->max_web_sockets = HTTP2_DEFAULT_MAX_WEB_SOCKETS;
	}

}

// the values that a SETTINGS frame can carry, and the ones that a connection can work with: the bytes of a stream
// that wait for its request are kept in a buffer of the size of the largest window, and a window of nothing would
// never let a body start
static bool http2_settings_are_valid (const Http2Settings *settings) {

	return (settings->max_concurrent_streams > 0)
		&& (settings->initial_window_size > 0)
		&& (settings->initial_window_size <= HTTP2_MAX_INITIAL_WINDOW_SIZE)
		&& (settings->max_frame_size >= HTTP2_FRAME_DEFAULT_MAX_SIZE)
		&& (settings->max_frame_size <= HTTP2_FRAME_MAX_SIZE)
		&& (settings->header_table_size <= HTTP2_HPACK_MAX_TABLE_SIZE)
		&& (settings->abuse_window > 0)
		&& (settings->pool_share > 0)
		&& (settings->pool_share <= HTTP2_MAX_POOL_SHARE);

}

#pragma endregion

#pragma region cerver

void http2_server_delete (HttpCerver *http_cerver) {

	if (http_cerver) {
		free (http_cerver->http2);
		http_cerver->http2 = NULL;
	}

}

static u8 http2_server_create (HttpCerver *http_cerver) {

	u8 retval = 0;

	if (!http_cerver->http2) {
		Http2Server *server = (Http2Server *) calloc (1, sizeof (Http2Server));
		if (server) cerver_http_http2_settings_init (&server->settings);
		else retval = 1;

		http_cerver->http2 = server;
	}

	return retval;

}

u8 cerver_http_set_http2 (
	CerverHttp *http_cerver, const bool http2
) {

	u8 retval = 1;

	if (http_cerver) {
		if (http2) retval = http2_server_create (http_cerver);

		else {
			http2_server_delete (http_cerver);
			retval = 0;
		}
	}

	return retval;

}

bool cerver_http_get_http2 (
	const CerverHttp *http_cerver
) {

	return http_cerver && http_cerver->http2;

}

u8 cerver_http_set_http2_settings (
	CerverHttp *http_cerver, const Http2Settings *settings
) {

	u8 retval = 1;

	if (http_cerver && http_cerver->http2 && settings && http2_settings_are_valid (settings)) {
		http_cerver->http2->settings = *settings;

		retval = 0;
	}

	return retval;

}

const Http2Settings *cerver_http_get_http2_settings (
	const CerverHttp *http_cerver
) {

	return (http_cerver && http_cerver->http2) ? &http_cerver->http2->settings : NULL;

}

static void http2_stats_copy (Http2Stats *stats, const Http2Stats *source) {

	stats->n_connections = CERVER_STATS_GET (source->n_connections);
	stats->n_active_connections = CERVER_STATS_GET (source->n_active_connections);
	stats->n_streams = CERVER_STATS_GET (source->n_streams);
	stats->n_refused_streams = CERVER_STATS_GET (source->n_refused_streams);
	stats->n_reset_streams = CERVER_STATS_GET (source->n_reset_streams);
	stats->n_stream_errors = CERVER_STATS_GET (source->n_stream_errors);
	stats->n_connection_errors = CERVER_STATS_GET (source->n_connection_errors);
	stats->n_abuse_connections = CERVER_STATS_GET (source->n_abuse_connections);
	stats->n_timeout_streams = CERVER_STATS_GET (source->n_timeout_streams);

}

u8 cerver_http_get_http2_stats (
	const CerverHttp *http_cerver, Http2Stats *stats
) {

	u8 retval = 1;

	if (http_cerver && stats) {
		(void) memset (stats, 0, sizeof (Http2Stats));

		if (http_cerver->http2) http2_stats_copy (stats, &http_cerver->http2->stats);

		retval = 0;
	}

	return retval;

}

#pragma endregion
