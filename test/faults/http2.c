#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/collections/arena.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include "cerver/events/internal.h"

#include <cerver/http/core/context.h>
#include "cerver/http/core/handler.h"
#include <cerver/http/core/http.h>
#include "cerver/http/core/internal.h"
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include "cerver/http/http2/internal.h"
#include <cerver/http/requests/request.h>
#include "cerver/http/requests/internal.h"
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "../address.h"
#include "../handler.h"
#include "../http2/client.h"
#include "../test.h"
#include "../websockets/raw.h"
#include "faults.h"
#include "http2.h"

// the pieces of a request that arrives in a stream of HTTP/2, without memory to store each one of them:
// the connection ends, its stream is refused or it is answered with 500, and its handler never gets it incomplete

// after the ports of the WebSockets
#define FAULTS_HTTP2_PORT				((1 << 14) + (1 << 8))

#define FAULTS_HTTP2_THREADS			2

// one event loop: a PING that it answers shows that it handled what came before
#define FAULTS_HTTP2_IO_THREADS			1

#define FAULTS_HTTP2_STREAM				1

#define FAULTS_HTTP2_STATUS_OK			200
#define FAULTS_HTTP2_STATUS_ERROR		500

#define FAULTS_HTTP2_ROUTE				"/faults/"
#define FAULTS_HTTP2_BODY				"cerver"

#define FAULTS_HTTP2_FIELDS				8

// the letters of a small value and of a large one
#define FAULTS_HTTP2_SMALL				(1 << 4)
#define FAULTS_HTTP2_LARGE				3000

// the bytes of the head of a request start with 1024 and are doubled: only a large piece makes them grow to
// this size, and two halves of one grow to it with the second one
#define FAULTS_HTTP2_HEAD_SIZE			(1 << 12)

// the malloc () of a chunk of the arena of a request: its header is aligned
#define FAULTS_HTTP2_CHUNK_HEADER		(2 * ARENA_ALIGNMENT)
#define FAULTS_HTTP2_CHUNK_SIZE			(FAULTS_HTTP2_CHUNK_HEADER + ARENA_DEFAULT_CHUNK_SIZE)

// a value of a request at most, with its '\0', and the frames of a request at most
#define FAULTS_HTTP2_VALUE_SIZE			(ARENA_DEFAULT_CHUNK_SIZE + 1)
#define FAULTS_HTTP2_FRAMES_SIZE		(1 << 15)

// the buffers that grow for large trailers: the one of their block and the one of the decoder
#define FAULTS_HTTP2_TRAILERS_BUFFERS	2

// the bytes of the cerver that are looked at, more than its answer to a request
#define FAULTS_HTTP2_PEEK_SIZE			(1 << 12)

// the most runs of a sweep, more than the allocations of a request
#define FAULTS_HTTP2_MAX_RUNS			(1 << 8)

#define FAULTS_HTTP2_MILLISECONDS		1000

typedef enum FaultsHttp2Piece {

	FAULTS_HTTP2_PIECE_URL = 0,
	FAULTS_HTTP2_PIECE_QUERY = 1,
	FAULTS_HTTP2_PIECE_HEADER = 2,
	FAULTS_HTTP2_PIECE_JOINED = 3

} FaultsHttp2Piece;

// how a request ended for its client
typedef enum FaultsHttp2Outcome {

	FAULTS_HTTP2_OUTCOME_OK = 0,
	FAULTS_HTTP2_OUTCOME_ERROR = 1,
	FAULTS_HTTP2_OUTCOME_REFUSED = 2,
	FAULTS_HTTP2_OUTCOME_GOAWAY = 3,
	FAULTS_HTTP2_OUTCOME_CLOSED = 4,

	// its handler got it whole, and its answer could not be sent
	FAULTS_HTTP2_OUTCOME_UNANSWERED = 5,

	FAULTS_HTTP2_OUTCOMES = 6

} FaultsHttp2Outcome;

// a request and what its handler has to see
typedef struct FaultsHttp2Request {

	// the piece whose place in the arena is looked at
	FaultsHttp2Piece piece;

	char path[FAULTS_HTTP2_VALUE_SIZE];
	char query[FAULTS_HTTP2_VALUE_SIZE];
	char header[FAULTS_HTTP2_VALUE_SIZE];
	char repeated[FAULTS_HTTP2_VALUE_SIZE];

	// the last field, whose bytes move the pieces in the arena
	char padding[FAULTS_HTTP2_VALUE_SIZE];

	char trailer[FAULTS_HTTP2_VALUE_SIZE];

	// the trailers are sent once the cerver has the head and the body
	bool trailers_apart;

} FaultsHttp2Request;

typedef struct FaultsHttp2Frames {

	u8 bytes[FAULTS_HTTP2_FRAMES_SIZE];
	size_t size;

} FaultsHttp2Frames;

// the runs with a failed allocation that ended in each outcome
typedef struct FaultsHttp2Tally {

	unsigned int runs[FAULTS_HTTP2_OUTCOMES];

} FaultsHttp2Tally;

typedef struct FaultsHttp2Server {

	Cerver *cerver;
	pthread_t thread;

} FaultsHttp2Server;

// the request that is sent, written before it and read by its handler
static FaultsHttp2Request faults_http2_sent;

static FaultsHttp2Frames faults_http2_head;
static FaultsHttp2Frames faults_http2_trailers;

// the requests that the handler got, whole and with something missing, read and written atomically
static unsigned int faults_http2_whole = 0;
static unsigned int faults_http2_incomplete = 0;

// where the piece is after the start of the first chunk of its arena, and whether it starts the second one
static size_t faults_http2_offset = 0;
static bool faults_http2_starts_chunk = false;

#pragma region server

static bool faults_http2_view_is (const CerverHttpView view, const char *expected) {

	return view.data && (view.length == strlen (expected)) && !memcmp (view.data, expected, view.length);

}

// the repeated header is its value two times
static bool faults_http2_joined_is_whole (const CerverHttpContext *context) {

	char expected[(2 * FAULTS_HTTP2_VALUE_SIZE) + HTTP_HEADER_VALUES_SEPARATOR_LEN];
	(void) snprintf (
		expected, sizeof (expected), "%s" HTTP_HEADER_VALUES_SEPARATOR "%s",
		faults_http2_sent.repeated, faults_http2_sent.repeated
	);

	return faults_http2_view_is (cerver_http_request_header (context, HTTP_HEADER_ACCEPT), expected);

}

static bool faults_http2_request_is_whole (const CerverHttpContext *context) {

	return faults_http2_view_is (cerver_http_request_path (context), faults_http2_sent.path)
		&& faults_http2_view_is (cerver_http_request_query (context), faults_http2_sent.query)
		&& faults_http2_view_is (cerver_http_request_header (context, HTTP_HEADER_ACCEPT_LANGUAGE), faults_http2_sent.header)
		&& faults_http2_view_is (cerver_http_request_header (context, HTTP_HEADER_USER_AGENT), faults_http2_sent.padding)
		&& faults_http2_view_is (cerver_http_request_body (context), FAULTS_HTTP2_BODY)
		&& faults_http2_joined_is_whole (context);

}

static const String *faults_http2_piece_get (const HttpRequest *request) {

	const String *piece = NULL;

	switch (faults_http2_sent.piece) {
		case FAULTS_HTTP2_PIECE_URL: piece = request->url; break;
		case FAULTS_HTTP2_PIECE_QUERY: piece = request->query; break;
		case FAULTS_HTTP2_PIECE_HEADER: piece = request->headers[HTTP_HEADER_ACCEPT_LANGUAGE]; break;
		case FAULTS_HTTP2_PIECE_JOINED: piece = request->headers[HTTP_HEADER_ACCEPT]; break;
	}

	return piece;

}

static void faults_http2_piece_find (const HttpRequest *request) {

	const Arena *arena = request->arena;
	const char *piece = (const char *) faults_http2_piece_get (request);

	const char *first = ((const char *) arena->chunks) + FAULTS_HTTP2_CHUNK_HEADER;
	const char *current = ((const char *) arena->current) + FAULTS_HTTP2_CHUNK_HEADER;

	__atomic_store_n (&faults_http2_offset, (size_t) (piece - first), __ATOMIC_SEQ_CST);
	__atomic_store_n (&faults_http2_starts_chunk, (current != first) && (piece == current), __ATOMIC_SEQ_CST);

}

static void faults_http2_handler (CerverHttpContext *context) {

	const bool whole = faults_http2_request_is_whole (context);
	if (whole) faults_http2_piece_find (context->request);

	test_counter_add (whole ? &faults_http2_whole : &faults_http2_incomplete);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

static void *faults_http2_server_thread (void *cerver) {

	(void) cerver_start ((Cerver *) cerver);

	return NULL;

}

static void faults_http2_server_start (FaultsHttp2Server *server) {

	Cerver *cerver = cerver_create_web ("faults-http2", FAULTS_HTTP2_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_io_threads (cerver, FAULTS_HTTP2_IO_THREADS);
	cerver_set_reusable_address_flags (cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (cerver, FAULTS_HTTP2_THREADS);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "faults");
	test_check_ptr (group);
	test_check_ptr (cerver_http_group_post (group, "*path", faults_http2_handler));

	server->cerver = cerver;
	test_check_int_eq (pthread_create (&server->thread, NULL, faults_http2_server_thread, cerver), 0, NULL);

	// the first connection waits until it listens: every thread of the cerver exists after it
	(void) close (raw_connect (FAULTS_HTTP2_PORT));

}

static void faults_http2_server_stop (FaultsHttp2Server *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region request

static void faults_http2_fill (char *value, const size_t length) {

	test_check (length < FAULTS_HTTP2_VALUE_SIZE, "the value does not fit");

	(void) memset (value, 'a', length);
	value[length] = '\0';

}

// a request with every piece small
static void faults_http2_request_init (const FaultsHttp2Piece piece) {

	FaultsHttp2Request *request = &faults_http2_sent;

	request->piece = piece;
	request->trailers_apart = false;

	(void) memcpy (request->path, FAULTS_HTTP2_ROUTE, sizeof (FAULTS_HTTP2_ROUTE));
	faults_http2_fill (request->path + strlen (FAULTS_HTTP2_ROUTE), FAULTS_HTTP2_SMALL);
	faults_http2_fill (request->query, FAULTS_HTTP2_SMALL);
	faults_http2_fill (request->header, FAULTS_HTTP2_SMALL);
	faults_http2_fill (request->repeated, FAULTS_HTTP2_SMALL);
	faults_http2_fill (request->padding, FAULTS_HTTP2_SMALL);
	faults_http2_fill (request->trailer, FAULTS_HTTP2_SMALL);

}

static void faults_http2_frame_add (
	FaultsHttp2Frames *frames, const u8 type, const u8 flags, const void *payload, const size_t length
) {

	test_check (length <= HTTP2_FRAME_DEFAULT_MAX_SIZE, "the payload does not fit in a frame");
	test_check ((frames->size + HTTP2_FRAME_HEADER_SIZE + length) <= FAULTS_HTTP2_FRAMES_SIZE, "too many frames");

	const Http2Frame frame = { (u32) length, type, flags, FAULTS_HTTP2_STREAM };
	http2_frame_header_write (frames->bytes + frames->size, &frame);
	(void) memcpy (frames->bytes + frames->size + HTTP2_FRAME_HEADER_SIZE, payload, length);

	frames->size += HTTP2_FRAME_HEADER_SIZE + length;

}

static void faults_http2_head_build (Http2TestClient *client) {

	static char target[2 * FAULTS_HTTP2_VALUE_SIZE];
	(void) snprintf (target, sizeof (target), "%s?%s", faults_http2_sent.path, faults_http2_sent.query);

	const Http2TestField fields[FAULTS_HTTP2_FIELDS] = {
		{ ":method", "POST" },
		{ ":scheme", "http" },
		{ ":path", target },
		{ ":authority", "localhost" },
		{ "accept-language", faults_http2_sent.header },
		{ "accept", faults_http2_sent.repeated },
		{ "accept", faults_http2_sent.repeated },
		{ "user-agent", faults_http2_sent.padding }
	};

	size_t size = 0;
	const u8 *block = http2_client_block (client, fields, FAULTS_HTTP2_FIELDS, &size);

	faults_http2_head.size = 0;
	faults_http2_frame_add (&faults_http2_head, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS, block, size);
	faults_http2_frame_add (&faults_http2_head, HTTP2_FRAME_TYPE_DATA, 0, FAULTS_HTTP2_BODY, strlen (FAULTS_HTTP2_BODY));

}

static void faults_http2_trailers_build (Http2TestClient *client) {

	const Http2TestField field = { "x-trailer", faults_http2_sent.trailer };

	size_t size = 0;
	const u8 *block = http2_client_block (client, &field, 1, &size);

	faults_http2_trailers.size = 0;
	faults_http2_frame_add (
		&faults_http2_trailers, HTTP2_FRAME_TYPE_HEADERS,
		HTTP2_FRAME_FLAG_END_HEADERS | HTTP2_FRAME_FLAG_END_STREAM, block, size
	);

}

static void faults_http2_frames_send (Http2TestClient *client, const FaultsHttp2Frames *frames) {

	http2_client_send_raw (client, frames->bytes, frames->size);

}

// the loop answers a PING after it handled the frames that came before it
static void faults_http2_ping (Http2TestClient *client) {

	const u8 data[HTTP2_FRAME_PING_SIZE] = { 0 };
	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, data, HTTP2_FRAME_PING_SIZE);

	Http2TestFrame frame;
	http2_client_expect (client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_PING, NULL);
	http2_client_frame_delete (&frame);

}

#pragma endregion

#pragma region outcome

static bool faults_http2_frame_ends (const Http2Frame *frame) {

	const bool carries = (frame->type == HTTP2_FRAME_TYPE_HEADERS) || (frame->type == HTTP2_FRAME_TYPE_DATA);

	return (frame->type == HTTP2_FRAME_TYPE_GOAWAY) || (frame->type == HTTP2_FRAME_TYPE_RST_STREAM)
		|| (carries && (frame->flags & HTTP2_FRAME_FLAG_END_STREAM));

}

// returns true when one of the whole frames ends the request
static bool faults_http2_frames_end (const u8 *bytes, const size_t size) {

	bool ends = false;

	size_t offset = 0;
	while (!ends && ((offset + HTTP2_FRAME_HEADER_SIZE) <= size)) {
		Http2Frame frame;
		http2_frame_header_read (bytes + offset, &frame);

		offset += HTTP2_FRAME_HEADER_SIZE + frame.length;
		ends = (offset <= size) && faults_http2_frame_ends (&frame);
	}

	return ends;

}

// the end of the request is in the socket, where its bytes stay
static bool faults_http2_outcome_arrived (const int fd) {

	struct pollfd descriptor = { fd, POLLIN | POLLRDHUP, 0 };
	if (poll (&descriptor, 1, 0) != 1) return false;

	if (descriptor.revents & (POLLRDHUP | POLLHUP | POLLERR)) return true;

	u8 bytes[FAULTS_HTTP2_PEEK_SIZE];
	const ssize_t received = recv (fd, bytes, FAULTS_HTTP2_PEEK_SIZE, MSG_PEEK | MSG_DONTWAIT);

	return (received > 0) && faults_http2_frames_end (bytes, (size_t) received);

}

// waits without an allocation, so the armed one is not taken by the client
static void faults_http2_outcome_wait (const int fd) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	bool arrived = faults_http2_outcome_arrived (fd);
	while (!arrived && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		arrived = faults_http2_outcome_arrived (fd);
	}

	test_check (arrived, "a request with a failed allocation never ended");

}

// a connection that ends with an error could not keep a block, or could not decode it
static void faults_http2_goaway_check (const Http2TestClient *client) {

	test_check (
		(client->goaway_error == HTTP2_ERROR_INTERNAL_ERROR) || (client->goaway_error == HTTP2_ERROR_COMPRESSION_ERROR),
		http2_error_to_string (client->goaway_error)
	);

}

static FaultsHttp2Outcome faults_http2_response_outcome (const Http2TestResponse *response) {

	if (response->reset && (response->reset_error == HTTP2_ERROR_INTERNAL_ERROR)) return FAULTS_HTTP2_OUTCOME_UNANSWERED;

	if (response->reset) {
		test_check_unsigned_eq (response->reset_error, HTTP2_ERROR_REFUSED_STREAM, NULL);
		return FAULTS_HTTP2_OUTCOME_REFUSED;
	}

	if (response->status == FAULTS_HTTP2_STATUS_OK) return FAULTS_HTTP2_OUTCOME_OK;

	test_check_unsigned_eq (response->status, FAULTS_HTTP2_STATUS_ERROR, NULL);

	return FAULTS_HTTP2_OUTCOME_ERROR;

}

static FaultsHttp2Outcome faults_http2_outcome_read (Http2TestClient *client) {

	FaultsHttp2Outcome outcome = FAULTS_HTTP2_OUTCOME_CLOSED;

	Http2TestResponse response;
	http2_client_response_init (&response, FAULTS_HTTP2_STREAM);

	if (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT)) {
		outcome = faults_http2_response_outcome (&response);
	}

	else if (client->goaway) {
		faults_http2_goaway_check (client);
		outcome = FAULTS_HTTP2_OUTCOME_GOAWAY;
	}

	else test_check_true (client->closed);

	http2_client_response_end (&response);

	return outcome;

}

// a connection that ended after the handler got its request lost only the answer
static FaultsHttp2Outcome faults_http2_outcome_handled (const FaultsHttp2Outcome outcome, const bool handled) {

	const bool ended = (outcome == FAULTS_HTTP2_OUTCOME_GOAWAY) || (outcome == FAULTS_HTTP2_OUTCOME_CLOSED);

	return (ended && handled) ? FAULTS_HTTP2_OUTCOME_UNANSWERED : outcome;

}

// a request that is answered with 500, that is refused or whose connection ended before never gets to its
// handler, and one that does is whole
static void faults_http2_handler_check (
	const FaultsHttp2Outcome outcome, const unsigned int handled, const unsigned int incomplete
) {

	test_check_unsigned_eq (incomplete, 0, "the handler got a request with a piece missing");

	const bool expected = (outcome == FAULTS_HTTP2_OUTCOME_OK) || (outcome == FAULTS_HTTP2_OUTCOME_UNANSWERED);
	test_check_unsigned_eq (handled, (expected ? 1 : 0), "the handler and the outcome of its request do not match");

}

#pragma endregion

#pragma region runs

// the request in a connection of its own, with the buffers that its loop keeps or with new ones, and an allocation
// that fails after some that pass: the loop makes it, so it is armed for any thread, and from the moment
// that the frames are ready until the answer is in the socket the client allocates nothing
static FaultsHttp2Outcome faults_http2_run (
	const FaultsFunction function, const size_t size, const unsigned int passed, bool *triggered
) {

	const unsigned int whole = __atomic_load_n (&faults_http2_whole, __ATOMIC_SEQ_CST);
	const unsigned int incomplete = __atomic_load_n (&faults_http2_incomplete, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, FAULTS_HTTP2_PORT);

	faults_http2_head_build (&client);
	faults_http2_trailers_build (&client);

	if (faults_http2_sent.trailers_apart) {
		faults_http2_frames_send (&client, &faults_http2_head);
		faults_http2_ping (&client);
	}

	const unsigned int before = faults_triggered (function);

	if (triggered) faults_arm_after (function, false, size, passed);

	if (!faults_http2_sent.trailers_apart) faults_http2_frames_send (&client, &faults_http2_head);
	faults_http2_frames_send (&client, &faults_http2_trailers);
	faults_http2_outcome_wait (client.fd);

	faults_disarm (function);

	if (triggered) *triggered = (faults_triggered (function) != before);

	const FaultsHttp2Outcome read = faults_http2_outcome_read (&client);

	const unsigned int handled = __atomic_load_n (&faults_http2_whole, __ATOMIC_SEQ_CST) - whole;
	const FaultsHttp2Outcome outcome = faults_http2_outcome_handled (read, handled != 0);

	faults_http2_handler_check (
		outcome, handled, __atomic_load_n (&faults_http2_incomplete, __ATOMIC_SEQ_CST) - incomplete
	);

	http2_client_close (&client);

	return outcome;

}

static void faults_http2_run_ok (void) {

	test_check_unsigned_eq (
		faults_http2_run (FAULTS_FUNCTION_MALLOC, FAULTS_ANY_SIZE, 0, NULL), FAULTS_HTTP2_OUTCOME_OK, NULL
	);

}

// the loop keeps the small buffers of its connections between two blocks, or each block allocates its own. They exist
// from the first connection, the request before the change ended, and the one after it leaves them in their new state
static void faults_http2_buffers_keep (const FaultsHttp2Server *server, const bool keep) {

	faults_http2_run_ok ();

	const EventLoopGroup *group = __atomic_load_n (&server->cerver->event_loops, __ATOMIC_SEQ_CST);
	test_check_ptr (group);
	test_check_unsigned_eq (group->n_loops, FAULTS_HTTP2_IO_THREADS, NULL);
	test_check_ptr (group->loops[0]->http2_buffers);

	group->loops[0]->http2_buffers->keep = keep;

	faults_http2_run_ok ();

}

// each call of the function with a size fails in its own run, until a run has no call left to fail
static void faults_http2_sweep_function (
	const FaultsFunction function, const size_t size, FaultsHttp2Tally *tally
) {

	unsigned int runs = 0;

	bool failed = true;
	while (failed && (runs < FAULTS_HTTP2_MAX_RUNS)) {
		const FaultsHttp2Outcome outcome = faults_http2_run (function, size, runs, &failed);

		if (failed) {
			tally->runs[outcome] += 1;
			runs += 1;
		}

		else test_check_unsigned_eq (outcome, FAULTS_HTTP2_OUTCOME_OK, NULL);
	}

	test_check (runs < FAULTS_HTTP2_MAX_RUNS, "the sweep did not end");

}

static void faults_http2_tally_print (const char *name, const FaultsHttp2Tally *tally) {

	(void) printf (
		"\thttp2 %s: %u ok, %u with 500, %u refused, %u with GOAWAY, %u closed, %u unanswered\n", name,
		tally->runs[FAULTS_HTTP2_OUTCOME_OK], tally->runs[FAULTS_HTTP2_OUTCOME_ERROR],
		tally->runs[FAULTS_HTTP2_OUTCOME_REFUSED], tally->runs[FAULTS_HTTP2_OUTCOME_GOAWAY],
		tally->runs[FAULTS_HTTP2_OUTCOME_CLOSED], tally->runs[FAULTS_HTTP2_OUTCOME_UNANSWERED]
	);

}

// every allocation of the request, of any size
static void faults_http2_sweep (const char *name, FaultsHttp2Tally *tally) {

	(void) memset (tally, 0, sizeof (FaultsHttp2Tally));

	faults_http2_sweep_function (FAULTS_FUNCTION_MALLOC, FAULTS_ANY_SIZE, tally);
	faults_http2_sweep_function (FAULTS_FUNCTION_CALLOC, FAULTS_ANY_SIZE, tally);
	faults_http2_sweep_function (FAULTS_FUNCTION_REALLOC, FAULTS_ANY_SIZE, tally);

	faults_http2_tally_print (name, tally);

}

#pragma endregion

#pragma region pieces

// the padding makes the bytes before the piece fill the first chunk of the arena, so the piece itself is what
// needs the second one: a request that is handled shows it
static void faults_http2_piece_align (void) {

	faults_http2_run_ok ();

	const size_t offset = __atomic_load_n (&faults_http2_offset, __ATOMIC_SEQ_CST);
	test_check (offset < ARENA_DEFAULT_CHUNK_SIZE, "the piece is not in the first chunk");

	faults_http2_fill (faults_http2_sent.padding, FAULTS_HTTP2_SMALL + (ARENA_DEFAULT_CHUNK_SIZE - offset));
	faults_http2_run_ok ();

	test_check (
		__atomic_load_n (&faults_http2_starts_chunk, __ATOMIC_SEQ_CST), "the piece does not start the second chunk"
	);

}

// without memory for the bytes of the head that the piece makes grow, its stream is refused
static void faults_http2_piece_refused (void) {

	FaultsHttp2Tally tally;
	(void) memset (&tally, 0, sizeof (FaultsHttp2Tally));
	faults_http2_sweep_function (FAULTS_FUNCTION_REALLOC, FAULTS_HTTP2_HEAD_SIZE, &tally);

	test_check_unsigned_eq (tally.runs[FAULTS_HTTP2_OUTCOME_REFUSED], 1, "the stream was not refused");

}

// without memory for the chunk that the piece needs, the request is answered with 500
static void faults_http2_piece_error (void) {

	FaultsHttp2Tally tally;
	(void) memset (&tally, 0, sizeof (FaultsHttp2Tally));
	faults_http2_sweep_function (FAULTS_FUNCTION_MALLOC, FAULTS_HTTP2_CHUNK_SIZE, &tally);

	test_check_unsigned_eq (tally.runs[FAULTS_HTTP2_OUTCOME_ERROR], 1, "the request was not answered with 500");

}

static void faults_http2_piece (const char *name) {

	faults_http2_piece_align ();

	faults_http2_piece_refused ();
	faults_http2_piece_error ();

	FaultsHttp2Tally tally;
	faults_http2_sweep (name, &tally);

	test_check_unsigned_gt (tally.runs[FAULTS_HTTP2_OUTCOME_ERROR], 0);
	test_check_unsigned_gt (tally.runs[FAULTS_HTTP2_OUTCOME_REFUSED], 0);
	test_check_unsigned_gt (tally.runs[FAULTS_HTTP2_OUTCOME_GOAWAY], 0);

	// the cerver goes on
	faults_http2_run_ok ();

}

static void faults_http2_url (void) {

	faults_http2_request_init (FAULTS_HTTP2_PIECE_URL);
	faults_http2_fill (faults_http2_sent.path + strlen (FAULTS_HTTP2_ROUTE), FAULTS_HTTP2_LARGE);

	faults_http2_piece ("url");

}

static void faults_http2_query (void) {

	faults_http2_request_init (FAULTS_HTTP2_PIECE_QUERY);
	faults_http2_fill (faults_http2_sent.query, FAULTS_HTTP2_LARGE);

	faults_http2_piece ("query");

}

static void faults_http2_header (void) {

	faults_http2_request_init (FAULTS_HTTP2_PIECE_HEADER);
	faults_http2_fill (faults_http2_sent.header, FAULTS_HTTP2_LARGE);

	faults_http2_piece ("header");

}

static void faults_http2_header_joined (void) {

	faults_http2_request_init (FAULTS_HTTP2_PIECE_JOINED);
	faults_http2_fill (faults_http2_sent.repeated, FAULTS_HTTP2_LARGE / 2);

	faults_http2_piece ("joined header");

}

#pragma endregion

#pragma region trailers

// trailers that fit in the buffers that the loop keeps allocate nothing: only the answer of their request does
static void faults_http2_trailers_small (const FaultsHttp2Server *server) {

	faults_http2_request_init (FAULTS_HTTP2_PIECE_URL);
	faults_http2_sent.trailers_apart = true;

	faults_http2_buffers_keep (server, true);

	FaultsHttp2Tally tally;
	faults_http2_sweep ("small trailers", &tally);

	test_check_unsigned_eq (tally.runs[FAULTS_HTTP2_OUTCOME_ERROR], 0, NULL);
	test_check_unsigned_eq (tally.runs[FAULTS_HTTP2_OUTCOME_REFUSED], 0, NULL);
	test_check_unsigned_eq (tally.runs[FAULTS_HTTP2_OUTCOME_GOAWAY], 0, "small trailers allocated a buffer");
	test_check_unsigned_eq (tally.runs[FAULTS_HTTP2_OUTCOME_CLOSED], 0, NULL);

	faults_http2_run_ok ();

}

// the buffers grow for larger ones, that are checked and not kept: without memory for them the connection ends
static void faults_http2_trailers_large (const FaultsHttp2Server *server) {

	faults_http2_request_init (FAULTS_HTTP2_PIECE_URL);
	faults_http2_fill (faults_http2_sent.trailer, FAULTS_HTTP2_LARGE);
	faults_http2_sent.trailers_apart = true;

	faults_http2_buffers_keep (server, false);

	FaultsHttp2Tally tally;
	faults_http2_sweep ("large trailers", &tally);

	test_check_unsigned_eq (tally.runs[FAULTS_HTTP2_OUTCOME_ERROR], 0, NULL);
	test_check_unsigned_eq (tally.runs[FAULTS_HTTP2_OUTCOME_REFUSED], 0, NULL);
	test_check (
		tally.runs[FAULTS_HTTP2_OUTCOME_GOAWAY] >= FAULTS_HTTP2_TRAILERS_BUFFERS,
		"the connection did not end without memory for each buffer of the trailers"
	);

	faults_http2_run_ok ();

}

#pragma endregion

void faults_tests_http2 (void) {

	(void) printf ("Testing FAULTS http2...\n");

	FaultsHttp2Server server;
	faults_http2_server_start (&server);

	faults_http2_request_init (FAULTS_HTTP2_PIECE_URL);
	faults_http2_buffers_keep (&server, false);

	faults_http2_url ();
	faults_http2_query ();
	faults_http2_header ();
	faults_http2_header_joined ();

	faults_http2_trailers_small (&server);
	faults_http2_trailers_large (&server);

	faults_http2_server_stop (&server);

	(void) printf ("Done!\n");

}
