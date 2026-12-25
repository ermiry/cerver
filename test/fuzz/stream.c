#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/listener.h>
#include <cerver/events/events.h>
#include "cerver/events/internal.h"

#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/websockets/registry.h>

#include "../handler.h"
#include "fuzz.h"

// the frames of a client of HTTP/2 to a connection of an event loop, after its preface: the streams that they
// open go through their whole life (their heads, their bodies with their windows, the pool, their responses
// with a file or without one, their resets and the errors of their connection), as in a cerver. The ones of a
// WebSocket start it, and it ends with its stream
// the bytes are read from the socket of the connection in pieces, and the jobs run in the same thread, so every
// run is the same
// the first byte selects the size of the pieces and where the handlers run, as in the target of the loop; the
// second one, the settings of the connection and whether the client reads while it writes
// the backend of the loop is the one that CERVER_TEST_BACKEND asks for (test/handler.h)

// the steps that the loop takes at most to end a connection whose client is done, and some more for each byte
#define STREAM_STEPS_MAX				256
#define STREAM_STEPS_PER_BYTE			4

#define STREAM_OPTIONS_SIZE				2

// the bit of the first byte that runs the handlers in the loop, the others are the size of the pieces
#define STREAM_HANDLERS_BIT				0x80
#define STREAM_PIECE_MASK				0x7F

// the bits of the second byte: a client that reads nothing until it is done, and small limits
#define STREAM_QUIET_BIT				0x01
#define STREAM_SMALL_BIT				0x02

// the small limits: a few frames reach them
#define STREAM_SMALL_STREAMS			4
#define STREAM_SMALL_WINDOW				64
#define STREAM_SMALL_BUFFERED			128
#define STREAM_SMALL_FRAMES				16

static EventDispatcher stream_dispatcher;
static EventLoop *stream_events = NULL;

static void stream_create (void) {

	if (stream_events) return;

	fuzz_cerver_create ();

	// a response that does not fit in the socket fails instead of waiting for its client
	cerver_set_send_timeout (fuzz_cerver, FUZZ_SEND_TIMEOUT_SECONDS);

	if (cerver_http_set_http2 ((HttpCerver *) fuzz_cerver->cerver_data, true)) abort ();

	cerver_set_events_backend (fuzz_cerver, test_events_backend ());

	event_dispatcher_inline (&stream_dispatcher);

	stream_events = event_loop_create (fuzz_cerver, &stream_dispatcher);
	if (!stream_events) abort ();

}

// each input chooses the settings of its connection: they are read when it starts
static void stream_settings (const bool small) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);

	if (small) {
		settings.max_concurrent_streams = STREAM_SMALL_STREAMS;
		settings.initial_window_size = STREAM_SMALL_WINDOW;
		settings.max_buffered_size = STREAM_SMALL_BUFFERED;
		settings.max_resets = STREAM_SMALL_FRAMES;
		settings.max_control_frames = STREAM_SMALL_FRAMES;
	}

	if (cerver_http_set_http2_settings ((HttpCerver *) fuzz_cerver->cerver_data, &settings)) abort ();

}

// a WebSocket of a stream can end one step after its connection
static bool stream_web_sockets (void) {

	return cerver_http_web_socket_count ((HttpCerver *) fuzz_cerver->cerver_data, NULL) > 0;

}

static bool stream_is_open (void) {

	return (event_loop_connections (stream_events) > 0) || stream_web_sockets ();

}

// a piece is one read of the loop, unless its client reads nothing and the socket is full
// returns false when the connection ended, the rest of the bytes is not sent
static bool stream_feed_piece (const int fd, const uint8_t *piece, const size_t piece_len, const bool quiet) {

	size_t sent = 0;

	for (size_t steps = 0; (sent < piece_len) && stream_is_open () && (steps < STREAM_STEPS_MAX); steps++) {
		const ssize_t result = send (fd, piece + sent, piece_len - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (result > 0) sent += (size_t) result;

		(void) event_loop_step (stream_events, 0);

		if (!quiet) fuzz_drain_available (fd);
	}

	return stream_is_open ();

}

static void stream_feed (
	const uint8_t *data, const size_t data_len, const size_t piece_len, const bool quiet
) {

	int fds[2] = { -1, -1 };
	if (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds)) return;

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	if (event_loop_adopt (stream_events, fds[FUZZ_SERVER], &address, CERVER_LISTENER_MAIN)) abort ();

	const size_t step = piece_len ? piece_len : data_len;

	bool open = stream_feed_piece (
		fds[FUZZ_CLIENT], (const uint8_t *) HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE, quiet
	);

	for (size_t start = 0; (start < data_len) && open; start += step) {
		const size_t left = data_len - start;

		open = stream_feed_piece (fds[FUZZ_CLIENT], data + start, (left < step) ? left : step, quiet);
	}

	// the client is done: its connection ends with it, and the streams that it left open end too
	(void) shutdown (fds[FUZZ_CLIENT], SHUT_WR);

	for (
		size_t steps = 0;
		stream_is_open () && (steps < (STREAM_STEPS_MAX + (data_len * STREAM_STEPS_PER_BYTE)));
		steps++
	) {
		(void) event_loop_step (stream_events, 0);

		fuzz_drain_available (fds[FUZZ_CLIENT]);
	}

	// a connection that is still there would only end with its timers: a state without an exit
	if (stream_is_open ()) abort ();

	(void) close (fds[FUZZ_CLIENT]);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < STREAM_OPTIONS_SIZE) return 0;

	stream_create ();

	stream_settings (data[1] & STREAM_SMALL_BIT);

	(void) cerver_http_set_handlers_pool (
		(HttpCerver *) fuzz_cerver->cerver_data,
		(data[0] & STREAM_HANDLERS_BIT) ? HTTP_POOL_LOOP_NAME : HTTP_POOL_DEFAULT_NAME
	);

	stream_feed (
		data + STREAM_OPTIONS_SIZE, size - STREAM_OPTIONS_SIZE,
		(size_t) (data[0] & STREAM_PIECE_MASK), data[1] & STREAM_QUIET_BIT
	);

	return 0;

}
