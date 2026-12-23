#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>

#include "fuzz.h"

// the bytes of a client of HTTP/2 to a connection of an event loop: the loop reads them in pieces, opens the
// streams, runs their requests in the same thread and writes the frames of their responses, so every run is the same
// the first byte has the options of the run (STREAMS_OPTION_*), and the second one is the size of the pieces:
// without the option of the preface the bytes also choose between HTTP/1.1 and HTTP/2
// a client that does not read leaves the output of its streams waiting, and it is read at the end
// with the option of the pauses the requests run after the step that got them, like in a pool, and the handler of
// /pieces takes the next bytes of the client between two parts of its response

#define STREAMS_HEADER_SIZE				2

#define STREAMS_OPTION_PREFACE			(1 << 0)
#define STREAMS_OPTION_SETTINGS			(1 << 1)
#define STREAMS_OPTION_UNREAD			(1 << 2)
#define STREAMS_OPTION_PAUSES			(1 << 3)

// the requests that wait to run, the next ones find the pool full
#define STREAMS_MAX_JOBS				(1 << 1)

// the steps that the loop takes at most to end a connection whose client is done, and one more for each byte
#define STREAMS_STEPS_MAX				(1 << 8)

// the small limits of the cerver: a short input reaches them
#define STREAMS_MAX_STREAMS				(1 << 2)
#define STREAMS_MAX_LIST				(1 << 10)
#define STREAMS_MAX_RESETS				(1 << 3)
#define STREAMS_MAX_CONTROL				(1 << 5)

typedef struct StreamsJob {

	void (*work) (void *args);
	void *args;

} StreamsJob;

// the bytes of the client that were not sent yet
typedef struct StreamsRun {

	int fd;
	const uint8_t *data;
	size_t length;
	size_t start;
	size_t piece;
	bool unread;
	bool open;

} StreamsRun;

static EventDispatcher streams_inline;
static EventDispatcher streams_dispatcher;
static EventLoop *streams_events = NULL;

static StreamsRun streams_run;

static bool streams_pauses = false;
static StreamsJob streams_jobs[STREAMS_MAX_JOBS];
static unsigned int streams_n_jobs = 0;

static const char *streams_part = { "part" };

static const uint8_t streams_settings[HTTP2_FRAME_HEADER_SIZE] = { 0, 0, 0, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, 0, 0, 0 };

static bool streams_is_full (const EventDispatcher *dispatcher) {

	(void) dispatcher;

	return streams_pauses && (streams_n_jobs == STREAMS_MAX_JOBS);

}

static unsigned int streams_submit_work (
	EventDispatcher *dispatcher, void (*work) (void *), void (*reject) (void *), void *args
) {

	if (!streams_pauses) return streams_inline.submit_work (dispatcher, work, reject, args);

	const bool full = streams_is_full (dispatcher);
	if (!full) {
		streams_jobs[streams_n_jobs].work = work;
		streams_jobs[streams_n_jobs].args = args;
		streams_n_jobs += 1;
	}

	return full ? 1 : 0;

}

static void streams_connection_work (void *connection_ptr) {

	http_connection_work ((struct HttpConnection *) connection_ptr);

}

static unsigned int streams_submit (EventDispatcher *dispatcher, struct HttpConnection *connection) {

	return streams_submit_work (dispatcher, streams_connection_work, NULL, connection);

}

// runs the oldest request, outside of a step of the loop: its handler can make other steps
// returns false without one
static bool streams_run_job (void) {

	const bool found = (streams_n_jobs > 0);

	if (found) {
		const StreamsJob job = streams_jobs[0];

		streams_n_jobs -= 1;
		(void) memmove (streams_jobs, &streams_jobs[1], streams_n_jobs * sizeof (StreamsJob));

		job.work (job.args);

		// what the handler left for the end of its response
		(void) event_loop_step (streams_events, 0);
	}

	return found;

}

static void streams_drain_available (const int fd) {

	char response[FUZZ_RESPONSE_BUFFER_SIZE];
	while (recv (fd, response, FUZZ_RESPONSE_BUFFER_SIZE, MSG_DONTWAIT) > 0);

}

// sends the next piece of the client; the run is not open when the connection ended, and the rest is not sent
static void streams_feed_next (StreamsRun *run) {

	const size_t left = run->length - run->start;
	const size_t length = (left < run->piece) ? left : run->piece;

	size_t sent = 0;
	while ((sent < length) && run->open) {
		const ssize_t result = send (
			run->fd, run->data + run->start + sent, length - sent, MSG_NOSIGNAL | MSG_DONTWAIT
		);
		if (result > 0) sent += (size_t) result;

		(void) event_loop_step (streams_events, 0);

		// a loop that stopped reading a client that does not read goes on only when it reads
		if (!run->unread || (result <= 0)) streams_drain_available (run->fd);

		run->open = (event_loop_connections (streams_events) > 0);
	}

	run->start += length;

}

// what the client sends while a handler runs
static void streams_pause (void) {

	if (streams_pauses) {
		// what the handler already sent leaves before the client sends more
		(void) event_loop_step (streams_events, 0);

		if (streams_run.open && (streams_run.start < streams_run.length)) streams_feed_next (&streams_run);
	}

}

static void streams_pieces_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	if (!http_response_stream_begin (http_receive, response)) {
		(void) http_response_stream_write (http_receive, streams_part, strlen (streams_part));
		streams_pause ();

		(void) http_response_stream_write (http_receive, streams_part, strlen (streams_part));
		streams_pause ();

		(void) http_response_stream_end (http_receive);
	}

	http_response_return (response);

}

static void streams_create (void) {

	if (streams_events) return;

	fuzz_web_sockets = false;
	fuzz_pieces_handler = streams_pieces_handler;

	fuzz_cerver_create ();

	// a response that does not fit fails instead of waiting for its client
	cerver_set_send_timeout (fuzz_cerver, FUZZ_SEND_TIMEOUT_SECONDS);

	HttpCerver *http_cerver = (HttpCerver *) fuzz_cerver->cerver_data;

	if (http_cerver_set_http2 (http_cerver, true)) abort ();

	Http2Settings settings;
	http2_settings_init (&settings);
	settings.max_concurrent_streams = STREAMS_MAX_STREAMS;
	settings.max_header_list_size = STREAMS_MAX_LIST;
	settings.max_resets = STREAMS_MAX_RESETS;
	settings.max_control_frames = STREAMS_MAX_CONTROL;

	if (http_cerver_set_http2_settings (http_cerver, &settings)) abort ();

	event_dispatcher_inline (&streams_inline);

	streams_dispatcher.submit = streams_submit;
	streams_dispatcher.is_full = streams_is_full;
	streams_dispatcher.submit_work = streams_submit_work;

	streams_events = event_loop_create (fuzz_cerver, &streams_dispatcher);
	if (!streams_events) abort ();

}

static void streams_send (
	const uint8_t *data, const size_t length, const size_t piece
) {

	streams_run.data = data;
	streams_run.length = length;
	streams_run.start = 0;
	streams_run.piece = piece ? piece : length;

	while (streams_run.open && (streams_run.start < length)) {
		streams_feed_next (&streams_run);

		while (streams_run_job ());
	}

}

static void streams_feed (
	const uint8_t *data, const size_t data_len, const size_t piece_len, const unsigned int options
) {

	int fds[2] = { -1, -1 };
	if (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds)) return;

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	if (event_loop_adopt (streams_events, fds[FUZZ_SERVER], &address, 0)) abort ();

	streams_pauses = (options & STREAMS_OPTION_PAUSES);

	(void) memset (&streams_run, 0, sizeof (StreamsRun));
	streams_run.fd = fds[FUZZ_CLIENT];
	streams_run.unread = (options & STREAMS_OPTION_UNREAD);
	streams_run.open = true;

	if (options & STREAMS_OPTION_PREFACE) {
		streams_send ((const uint8_t *) HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE, 0);
	}

	if (options & STREAMS_OPTION_SETTINGS) streams_send (streams_settings, sizeof (streams_settings), 0);

	streams_send (data, data_len, piece_len);

	(void) shutdown (fds[FUZZ_CLIENT], SHUT_WR);

	for (
		size_t steps = 0;
		event_loop_connections (streams_events) && (steps < (STREAMS_STEPS_MAX + data_len));
		steps++
	) {
		(void) event_loop_step (streams_events, 0);

		while (streams_run_job ());

		streams_drain_available (fds[FUZZ_CLIENT]);
	}

	// a connection that is still there would only end with its timers: a state without an exit
	if (event_loop_connections (streams_events)) abort ();

	(void) close (fds[FUZZ_CLIENT]);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < STREAMS_HEADER_SIZE) return 0;

	streams_create ();

	streams_feed (data + STREAMS_HEADER_SIZE, size - STREAMS_HEADER_SIZE, (size_t) data[1], (unsigned int) data[0]);

	return 0;

}
