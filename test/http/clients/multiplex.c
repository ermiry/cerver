#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/events/events.h>

#include <cerver/http/clients/client.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/method.h>
#include <cerver/threads/thpool.h>

#include "cerver/http/clients/internal.h"

#include "../../handler.h"
#include "../../test.h"
#include "../http.h"

// the requests of a client of HTTP/2 between its connections, against a server of the test that counts what it gets
// and that refuses, ends or keeps quiet like each test says

// the fields that a script or a result does not name are zero
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

#define MULTIPLEX_BACKLOG					128
#define MULTIPLEX_CONNECTIONS				64
#define MULTIPLEX_STREAMS					256
#define MULTIPLEX_BUFFER_SIZE				(1 << 14)
#define MULTIPLEX_URL_SIZE					64

// the milliseconds between two looks of a thread, and the seconds that a test waits for its requests
#define MULTIPLEX_POLL						1
#define MULTIPLEX_WAIT						16

// a connection that is not kept ends long before this time, in milliseconds
#define MULTIPLEX_IDLE_TIMEOUT				600000
// the seconds that connections that are opened at the same time take: less than the ones that a server has to speak
#define MULTIPLEX_AT_ONCE					4

#define MULTIPLEX_MANY						1000
#define MULTIPLEX_SOME						50
#define MULTIPLEX_LIMIT						10
#define MULTIPLEX_SHUTS						2

// the times that the client sends a request that is always refused: once, and three more
#define MULTIPLEX_SENT_TIMES				4

// the times that a request is sent again at most by a server that processes 2 of each connection
#define MULTIPLEX_MOST_REPEATS				8

#define MULTIPLEX_SHORT_TIMEOUT				200
#define MULTIPLEX_LONG_TIMEOUT				1000
#define MULTIPLEX_SHORTER_TIMEOUT			50
#define MULTIPLEX_RAISE_AFTER				100
#define MULTIPLEX_SLOW						20
#define MULTIPLEX_DELETES					20

// more bytes than what the sockets of a server that does not read hold, and a window for all of them
#define MULTIPLEX_LONG_SIZE					((size_t) 16 * 1024 * 1024)
#define MULTIPLEX_LONG_WINDOW				(1 << 30)
#define MULTIPLEX_DEAF_BUFFER				4096
// the seconds that the end of a client takes at most, without the time of its requests
#define MULTIPLEX_DELETE_WAIT				2

#define MULTIPLEX_CERVER_PORT				7391
#define MULTIPLEX_CERVER_URL				"http://127.0.0.1:7391/"
#define MULTIPLEX_CERVER_DELETES			200
// the loops of the cerver: with more connections than them, one loop has many
#define MULTIPLEX_CERVER_LOOPS				4
#define MULTIPLEX_LOOKS						16000

// a host that is not an address, that a thread of the cerver looks for
#define MULTIPLEX_NAME_URL					"http://localhost:7391/"

// more than the ones that have a place in the thpool of the cerver
#define MULTIPLEX_NAMES						32

// the header block of a response of status 200, of the static table
#define MULTIPLEX_STATUS_OK					0x88

// what the server does
typedef struct MultiplexScript {

	// the streams that it says that it takes, with has_limit
	bool has_limit;
	unsigned int limit;
	// it says 0 streams first, and the limit after a while
	bool raises;

	// the streams that it refuses in total
	unsigned int refuses;
	// and always the ones that have a body
	bool refuses_bodies;
	// each connection ends with a GOAWAY after this number of streams, 0 for never; the last ones were not processed
	unsigned int streams_per_connection;
	// only the first connections do, 0 for all
	unsigned int endings;
	// that GOAWAY waits for a request after the last one, at most for MULTIPLEX_RAISE_AFTER looks
	bool gathers;
	// and after it nobody can connect, but its streams go on
	bool leaves;
	// the connections that it closes when a request arrives, without a GOAWAY
	unsigned int cuts;

	// the first connections that say that they take no streams, and end after a while
	unsigned int shuts;

	// the looks that it takes to answer, or to end, each connection
	unsigned int slow;
	// the connections after these ones get nothing, 0 for none
	unsigned int silent_after;

	// the requests that a connection that does not end has at once before its first answer, 0 for any
	unsigned int together;

	// it accepts and says nothing, or only its SETTINGS
	bool silent;
	bool unanswered;
	// it gives a window for everything, and never reads
	bool deaf;
	// the first connections that it does not read, and that it resets after a GOAWAY that says that it processed nothing
	unsigned int resets;
	// its queue is full: no connection ends its handshake until the server opens
	bool full;
	// it answers in HTTP/1.1
	bool plain;

} MultiplexScript;

typedef struct MultiplexPeer {

	struct MultiplexServer *server;

	int fd;

	size_t preface;
	Http2FrameParser parser;

	// the streams that wait for their answer: it is given when nothing more arrives, so they are all at once
	u32 pending[MULTIPLEX_STREAMS];
	unsigned int n_pending;

	unsigned int n_streams;
	unsigned int polls;
	// the streams that it processes before its GOAWAY, 0 for never
	unsigned int most;
	bool together;
	bool raised;
	bool shut;
	bool reset;
	bool silent;
	// it closes at once, or it says nothing more and reads until its client closes
	bool closing;
	bool ended;

} MultiplexPeer;

typedef struct MultiplexServer {

	MultiplexScript script;

	int listener;
	u16 port;

	pthread_t thread;
	bool stop;
	bool opened;

	// what fills its queue
	int filler;

	MultiplexPeer peers[MULTIPLEX_CONNECTIONS];

	unsigned int n_connections;
	unsigned int n_requests;
	unsigned int n_answered;
	unsigned int n_refused;
	unsigned int n_cut;
	unsigned int n_goaways;
	unsigned int n_over_limit;
	// the requests that arrived until a connection that does not end had as many at once as it takes
	unsigned int n_until_full;
	unsigned int polls_until_full;

} MultiplexServer;

static CerverEventsBackend multiplex_backend = CERVER_EVENTS_BACKEND_EPOLL;

#pragma region server

static void multiplex_count (unsigned int *counter) {

	(void) __atomic_add_fetch (counter, 1, __ATOMIC_SEQ_CST);

}

static unsigned int multiplex_value (const unsigned int *counter) {

	return __atomic_load_n (counter, __ATOMIC_SEQ_CST);

}

static void multiplex_write (
	const MultiplexPeer *peer, const Http2FrameType type, const u8 flags, const u32 stream_id,
	const u8 *payload, const u32 length
) {

	u8 bytes[HTTP2_FRAME_HEADER_SIZE + HTTP2_FRAME_GOAWAY_MIN_SIZE] = { 0 };

	const Http2Frame frame = { .length = length, .type = (u8) type, .flags = flags, .stream_id = stream_id };
	http2_frame_header_write (bytes, &frame);

	if (length) (void) memcpy (bytes + HTTP2_FRAME_HEADER_SIZE, payload, length);

	(void) send (peer->fd, bytes, HTTP2_FRAME_HEADER_SIZE + length, MSG_NOSIGNAL);

}

static void multiplex_settings (const MultiplexPeer *peer, const bool has_limit, const unsigned int limit) {

	u8 payload[HTTP2_FRAME_SETTING_SIZE] = { 0 };
	http2_frame_setting_write (payload, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, limit);

	multiplex_write (peer, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, payload, has_limit ? HTTP2_FRAME_SETTING_SIZE : 0);

}

static void multiplex_windows (const MultiplexPeer *peer) {

	u8 setting[HTTP2_FRAME_SETTING_SIZE] = { 0 };
	http2_frame_setting_write (setting, HTTP2_SETTING_INITIAL_WINDOW_SIZE, MULTIPLEX_LONG_WINDOW);
	multiplex_write (peer, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, setting, HTTP2_FRAME_SETTING_SIZE);

	u8 update[HTTP2_FRAME_WORD_SIZE] = { 0 };
	http2_frame_word_write (update, MULTIPLEX_LONG_WINDOW);
	multiplex_write (peer, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 0, update, HTTP2_FRAME_WORD_SIZE);

}

// nothing goes after it, once its answers are out: see multiplex_peer_answer ()
static void multiplex_goaway (MultiplexPeer *peer, const u32 last_id) {

	u8 payload[HTTP2_FRAME_GOAWAY_MIN_SIZE] = { 0 };
	http2_frame_word_write (payload, last_id);

	multiplex_write (peer, HTTP2_FRAME_TYPE_GOAWAY, 0, 0, payload, HTTP2_FRAME_GOAWAY_MIN_SIZE);

	peer->ended = true;

}

static void multiplex_on_headers (MultiplexPeer *peer, const u32 stream_id, const bool has_body) {

	MultiplexServer *server = peer->server;
	const MultiplexScript *script = &server->script;

	multiplex_count (&server->n_requests);
	peer->n_streams += 1;

	if (script->has_limit && peer->raised && (peer->n_pending >= script->limit)) multiplex_count (&server->n_over_limit);

	if (server->n_cut < script->cuts) {
		server->n_cut += 1;
		peer->closing = true;
	}

	else if ((server->n_refused < script->refuses) || (script->refuses_bodies && has_body)) {
		server->n_refused += 1;

		u8 payload[HTTP2_FRAME_WORD_SIZE] = { 0 };
		http2_frame_word_write (payload, HTTP2_ERROR_REFUSED_STREAM);
		multiplex_write (peer, HTTP2_FRAME_TYPE_RST_STREAM, 0, stream_id, payload, HTTP2_FRAME_WORD_SIZE);
	}

	// the ones after the last stream of the GOAWAY are not answered
	else if (!peer->most || (peer->n_streams <= peer->most)) {
		if (peer->n_pending < MULTIPLEX_STREAMS) peer->pending[peer->n_pending++] = stream_id;
	}

}

static int multiplex_on_frame (Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload) {

	MultiplexPeer *peer = (MultiplexPeer *) parser->data;

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_HEADERS:
			multiplex_on_headers (peer, frame->stream_id, !(frame->flags & HTTP2_FRAME_FLAG_END_STREAM));
			break;

		case HTTP2_FRAME_TYPE_SETTINGS:
			if (!(frame->flags & HTTP2_FRAME_FLAG_ACK)) {
				multiplex_write (peer, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, NULL, 0);
			}
			break;

		case HTTP2_FRAME_TYPE_PING:
			if (!(frame->flags & HTTP2_FRAME_FLAG_ACK) && !peer->server->script.unanswered) {
				multiplex_write (peer, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0, payload, HTTP2_FRAME_PING_SIZE);
			}
			break;

		case HTTP2_FRAME_TYPE_GOAWAY: multiplex_count (&peer->server->n_goaways); break;

		default: break;
	}

	return 0;

}

static void multiplex_peer_close (MultiplexPeer *peer) {

	(void) close (peer->fd);
	peer->fd = -1;

	http2_frame_parser_end (&peer->parser);

}

// what a connection has to answer goes out when its client has nothing more to say
static void multiplex_peer_answer (MultiplexPeer *peer) {

	MultiplexServer *server = peer->server;
	const MultiplexScript *script = &server->script;

	peer->polls += 1;
	if (peer->polls < script->slow) return;

	if (script->raises && !peer->raised && (peer->polls >= test_milliseconds (MULTIPLEX_RAISE_AFTER))) {
		peer->raised = true;
		multiplex_settings (peer, true, script->limit);
	}

	if (peer->shut && (peer->polls >= test_milliseconds (MULTIPLEX_RAISE_AFTER))) multiplex_goaway (peer, 0);

	const u8 status = MULTIPLEX_STATUS_OK;

	peer->together = peer->together || peer->most || (peer->n_pending >= script->together);
	if (!peer->together) return;

	const bool gathered = !script->gathers || (peer->n_streams > peer->most)
		|| (peer->polls >= test_milliseconds (MULTIPLEX_RAISE_AFTER));

	const bool ends = peer->most && gathered && (peer->n_streams >= peer->most);

	// before its client knows that it has to connect again
	if (ends && script->leaves) {
		(void) close (server->listener);
		server->listener = -1;
	}

	if (ends) multiplex_goaway (peer, (u32) (peer->most * 2) - 1);

	if (!peer->most && !server->n_until_full && (peer->n_pending >= script->limit)) {
		__atomic_store_n (&server->polls_until_full, peer->polls, __ATOMIC_SEQ_CST);
		__atomic_store_n (&server->n_until_full, server->n_requests, __ATOMIC_SEQ_CST);
	}

	for (unsigned int idx = 0; (idx < peer->n_pending) && !script->unanswered; idx++) {
		multiplex_count (&server->n_answered);

		multiplex_write (
			peer, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS | HTTP2_FRAME_FLAG_END_STREAM,
			peer->pending[idx], &status, sizeof (status)
		);
	}

	if (!script->unanswered) peer->n_pending = 0;

	// a close with bytes that were not read drops the answers that did not go out yet
	if (peer->ended && !script->leaves) (void) shutdown (peer->fd, SHUT_WR);

}

static void multiplex_peer_read (MultiplexPeer *peer) {

	static const char plain[] = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n";

	const MultiplexScript *script = &peer->server->script;

	u8 bytes[MULTIPLEX_BUFFER_SIZE];
	const ssize_t length = recv (peer->fd, bytes, sizeof (bytes), 0);

	if (length <= 0) {
		multiplex_peer_close (peer);
	}

	else if (script->plain) {
		(void) send (peer->fd, plain, sizeof (plain) - 1, MSG_NOSIGNAL);
		multiplex_peer_close (peer);
	}

	else if (!peer->silent && !peer->ended) {
		const size_t missing = HTTP2_CLIENT_PREFACE_SIZE - peer->preface;
		const size_t preface = ((size_t) length < missing) ? (size_t) length : missing;
		peer->preface += preface;

		(void) http2_frame_parser_execute (&peer->parser, bytes + preface, (size_t) length - preface);

		// a connection that is cut ends without a word
		if (peer->closing) multiplex_peer_close (peer);
	}

}

// a close with bytes that were not read is a reset: the client can fail to send before it reads the GOAWAY
static void multiplex_peer_reset (MultiplexPeer *peer) {

	peer->polls += 1;
	if (peer->polls >= MULTIPLEX_SLOW) {
		multiplex_goaway (peer, 0);
		multiplex_peer_close (peer);
	}

}

static void multiplex_accept (MultiplexServer *server) {

	MultiplexPeer *peer = NULL;
	for (unsigned int idx = 0; !peer && (idx < MULTIPLEX_CONNECTIONS); idx++) {
		if (server->peers[idx].fd < 0) peer = &server->peers[idx];
	}

	const int fd = peer ? accept (server->listener, NULL, NULL) : -1;
	if (fd > -1) {
		// a small frame that waits for an ACK is lost when its connection is closed with bytes that were not read
		const int no_delay = 1;
		(void) setsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof (no_delay));

		(void) memset (peer, 0, sizeof (MultiplexPeer));

		peer->server = server;
		peer->fd = fd;
		peer->raised = !server->script.raises;

		http2_frame_parser_init (&peer->parser, multiplex_on_frame, peer, HTTP2_FRAME_DEFAULT_MAX_SIZE);

		multiplex_count (&server->n_connections);

		const bool ends = !server->script.endings || (server->n_connections <= server->script.endings);
		peer->most = ends ? server->script.streams_per_connection : 0;

		peer->shut = (server->n_connections <= server->script.shuts);
		peer->silent = server->script.silent
			|| (server->script.silent_after && (server->n_connections > server->script.silent_after));

		peer->reset = (server->n_connections <= server->script.resets);

		if (server->script.deaf || server->script.resets) {
			multiplex_windows (peer);
		}

		else if (!peer->silent && !server->script.plain) {
			const bool none = server->script.raises || peer->shut;

			multiplex_settings (peer, server->script.has_limit || none, none ? 0 : server->script.limit);
		}
	}

}

static void *multiplex_server_run (void *server_ptr) {

	MultiplexServer *server = (MultiplexServer *) server_ptr;

	while (!__atomic_load_n (&server->stop, __ATOMIC_SEQ_CST)) {
		struct pollfd fds[MULTIPLEX_CONNECTIONS + 1] = { 0 };

		const bool accepts = !server->script.full || __atomic_load_n (&server->opened, __ATOMIC_SEQ_CST);

		fds[MULTIPLEX_CONNECTIONS].fd = accepts ? server->listener : -1;
		fds[MULTIPLEX_CONNECTIONS].events = POLLIN;

		for (unsigned int idx = 0; idx < MULTIPLEX_CONNECTIONS; idx++) {
			fds[idx].fd = (server->script.deaf || server->peers[idx].reset) ? -1 : server->peers[idx].fd;
			fds[idx].events = POLLIN;
		}

		(void) poll (fds, MULTIPLEX_CONNECTIONS + 1, MULTIPLEX_POLL);

		for (unsigned int idx = 0; idx < MULTIPLEX_CONNECTIONS; idx++) {
			MultiplexPeer *peer = &server->peers[idx];

			if ((peer->fd > -1) && peer->reset) multiplex_peer_reset (peer);
			else if (fds[idx].revents) multiplex_peer_read (peer);
			else if ((peer->fd > -1) && peer->preface && !peer->ended) multiplex_peer_answer (peer);

			if ((peer->fd > -1) && peer->closing) multiplex_peer_close (peer);
		}

		if (fds[MULTIPLEX_CONNECTIONS].revents) multiplex_accept (server);
	}

	// first its port: a client that loses its connection does not find it again
	if (server->listener > -1) (void) close (server->listener);

	for (unsigned int idx = 0; idx < MULTIPLEX_CONNECTIONS; idx++) {
		if (server->peers[idx].fd > -1) multiplex_peer_close (&server->peers[idx]);
	}

	return NULL;

}

static MultiplexServer *multiplex_server_start (const MultiplexScript script) {

	MultiplexServer *server = (MultiplexServer *) calloc (1, sizeof (MultiplexServer));
	test_check_ptr (server);

	server->script = script;
	for (unsigned int idx = 0; idx < MULTIPLEX_CONNECTIONS; idx++) server->peers[idx].fd = -1;

	struct sockaddr_in address = { 0 };
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	socklen_t length = sizeof (address);

	server->listener = socket (AF_INET, SOCK_STREAM, 0);

	// its connections take the size of the listener
	const int size = MULTIPLEX_DEAF_BUFFER;
	if (script.deaf) (void) setsockopt (server->listener, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size));

	test_check (!bind (server->listener, (struct sockaddr *) &address, length), "the server did not bind");
	test_check (!listen (server->listener, script.full ? 0 : MULTIPLEX_BACKLOG), "the server did not listen");
	test_check (!getsockname (server->listener, (struct sockaddr *) &address, &length), "the server has no port");

	server->port = ntohs (address.sin_port);

	server->filler = script.full ? socket (AF_INET, SOCK_STREAM, 0) : -1;
	if (script.full) {
		test_check (!connect (server->filler, (struct sockaddr *) &address, length), "the queue was not filled");
	}

	test_check (!pthread_create (&server->thread, NULL, multiplex_server_run, server), "the server did not start");

	return server;

}

static void multiplex_server_end (MultiplexServer *server) {

	__atomic_store_n (&server->stop, true, __ATOMIC_SEQ_CST);
	(void) pthread_join (server->thread, NULL);

	if (server->filler > -1) (void) close (server->filler);

	free (server);

}

#pragma endregion

#pragma region client

typedef struct MultiplexResults {

	unsigned int done;
	unsigned int good;
	// the times that one of them was sent again; its loop counts them
	unsigned int most;
	// what its destination remembered of a connection that ended early, with the last response
	unsigned int processed;
	unsigned int errors[CERVER_HTTP_CLIENT_ERROR_MAX];

} MultiplexResults;

static void multiplex_handler (const CerverHttpClientResponse *response, void *data) {

	MultiplexResults *results = (MultiplexResults *) data;

	const CerverHttpClientError error = cerver_http_client_response_error (response);

	const CerverHttpClientRequest *request = (const CerverHttpClientRequest *) (const void *) (
		(const char *) response - offsetof (CerverHttpClientRequest, response)
	);

	if (request->n_repeats > multiplex_value (&results->most)) {
		__atomic_store_n (&results->most, request->n_repeats, __ATOMIC_SEQ_CST);
	}

	const HttpClientPool *pool = request->client->loop ? request->client->pools : NULL;
	const HttpClientDestination *entry = pool ? pool->destinations : NULL;
	__atomic_store_n (&results->processed, entry ? entry->processed : 0, __ATOMIC_SEQ_CST);

	multiplex_count (&results->errors[error]);

	if ((error == CERVER_HTTP_CLIENT_ERROR_NONE) && (cerver_http_client_response_status (response) == 200)) {
		multiplex_count (&results->good);
	}

	multiplex_count (&results->done);

}

static CerverHttpClient *multiplex_client (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (multiplex_backend);
	test_check_ptr (client);

	cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);

	return client;

}

static void multiplex_send (
	CerverHttpClient *client, const u16 port, const unsigned int count, MultiplexResults *results
) {

	char url[MULTIPLEX_URL_SIZE] = { 0 };
	(void) snprintf (url, MULTIPLEX_URL_SIZE, "http://127.0.0.1:%u/", (unsigned int) port);

	for (unsigned int idx = 0; idx < count; idx++) {
		CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, url);

		test_check_unsigned_eq (cerver_http_client_request_send (request, multiplex_handler, results), 0, NULL);
	}

}

static void multiplex_wait_least (const unsigned int *counter, const unsigned int value) {

	const double deadline = test_wait_now () + (double) (MULTIPLEX_WAIT * test_time_scale ());
	while ((multiplex_value (counter) < value) && (test_wait_now () < deadline)) (void) poll (NULL, 0, MULTIPLEX_POLL);

	test_check (multiplex_value (counter) >= value, "it did not happen in time");

}

static void multiplex_wait (const unsigned int *counter, const unsigned int value) {

	multiplex_wait_least (counter, value);

	test_check_unsigned_eq (multiplex_value (counter), value, NULL);

}

// every request got its response, and its server answered each one once
static void multiplex_all_good (
	const MultiplexServer *server, const MultiplexResults *results, const unsigned int count
) {

	multiplex_wait (&results->done, count);

	// how the others ended
	for (unsigned int idx = 1; idx < CERVER_HTTP_CLIENT_ERROR_MAX; idx++) {
		const unsigned int errors = multiplex_value (&results->errors[idx]);
		if (errors) {
			(void) fprintf (
				stderr, "%u requests ended with %s: %u connections, %u requests, %u answered\n",
				errors, cerver_http_client_error_to_string ((CerverHttpClientError) idx),
				multiplex_value (&server->n_connections), multiplex_value (&server->n_requests),
				multiplex_value (&server->n_answered)
			);
		}
	}

	test_check_unsigned_eq (multiplex_value (&results->good), count, NULL);
	test_check_unsigned_eq (multiplex_value (&server->n_answered), count, NULL);
	test_check_unsigned_eq (multiplex_value (&server->n_over_limit), 0, NULL);

}

// every request failed with an error
static void multiplex_all_failed (
	const MultiplexResults *results, const CerverHttpClientError error, const unsigned int count
) {

	multiplex_wait (&results->done, count);

	test_check_unsigned_eq (multiplex_value (&results->errors[error]), count, NULL);

}

#pragma endregion

#pragma region tests

// a server without a limit gets a burst in one connection
static void test_multiplex_one (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { 0 });
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_all_good (server, &results, MULTIPLEX_SOME);

	test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);
	test_check_unsigned_eq (cerver_http_client_get_reused (client), MULTIPLEX_SOME - 1, NULL);

	// its protocol does not change after its first request
	cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_NEVER);
	multiplex_send (client, server->port, 1, &results);
	multiplex_all_good (server, &results, MULTIPLEX_SOME + 1);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// a server with a low limit refuses nothing: the client opens the connections that it needs
static void test_multiplex_limit (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .has_limit = true, .limit = MULTIPLEX_LIMIT }
	);
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_MANY / 4, &results);
	multiplex_all_good (server, &results, MULTIPLEX_MANY / 4);

	test_check (cerver_http_client_get_connections (client) > 1, "only one connection was opened");

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

static void test_multiplex_max_connections (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .has_limit = true, .limit = MULTIPLEX_LIMIT }
	);
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 1);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_MANY, &results);
	multiplex_all_good (server, &results, MULTIPLEX_MANY);

	test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// a server that takes no streams for a while gets one connection until it does, not one for each request
static void test_multiplex_shut (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .has_limit = true, .limit = MULTIPLEX_LIMIT, .raises = true }
	);
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);

	// the server takes them after this
	(void) poll (NULL, 0, MULTIPLEX_RAISE_AFTER / 2);
	test_check_unsigned_eq (multiplex_value (&server->n_connections), 1, NULL);

	multiplex_wait (&results.done, MULTIPLEX_SOME);
	test_check_unsigned_eq (multiplex_value (&results.good), MULTIPLEX_SOME, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// the last connection said that it takes no streams, and ended: the requests that wait open one, not one each
static void test_multiplex_shut_ended (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .shuts = 1 });
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_wait (&results.done, MULTIPLEX_SOME);

	test_check_unsigned_eq (multiplex_value (&results.good), MULTIPLEX_SOME, NULL);
	test_check_unsigned_eq (multiplex_value (&server->n_connections), 2, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// the same with more requests than the ones that a connection takes when its server says nothing: a server that takes
// none is not asked by more than one connection at a time
static void test_multiplex_shut_again (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .shuts = MULTIPLEX_SHUTS });
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_MANY / 2, &results);

	multiplex_wait_least (&server->n_connections, MULTIPLEX_SHUTS);
	(void) poll (NULL, 0, MULTIPLEX_RAISE_AFTER / 2);
	test_check_unsigned_eq (multiplex_value (&server->n_connections), MULTIPLEX_SHUTS, NULL);

	multiplex_wait (&results.done, MULTIPLEX_MANY / 2);
	test_check_unsigned_eq (multiplex_value (&results.good), MULTIPLEX_MANY / 2, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// with the limit of its server known, the connections that the requests need are opened at the same time
static void test_multiplex_known (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .has_limit = true, .limit = MULTIPLEX_LIMIT, .silent_after = 1, .unanswered = true }
	);
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	const double start = test_wait_now ();
	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);

	// the first one takes its limit, and the others wait for connections that do not answer
	multiplex_wait_least (&server->n_connections, MULTIPLEX_SOME / MULTIPLEX_LIMIT);
	test_check ((test_wait_now () - start) < MULTIPLEX_AT_ONCE, "the connections were opened one after the other");
	(void) poll (NULL, 0, MULTIPLEX_RAISE_AFTER);
	test_check_unsigned_eq (multiplex_value (&server->n_connections), MULTIPLEX_SOME / MULTIPLEX_LIMIT, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// the queue of a destination has its limit, over what the connection that is being opened can take
static void test_multiplex_waiting (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .has_limit = true, .limit = 1, .unanswered = true });
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 1);
	cerver_http_client_set_max_waiting (client, MULTIPLEX_LIMIT);
	cerver_http_client_set_request_timeout (client, MULTIPLEX_LONG_TIMEOUT);
	MultiplexResults results = { 0 };

	// the first one takes the only stream, and the queue takes the ones of its limit
	multiplex_send (client, server->port, 1, &results);
	multiplex_wait (&server->n_requests, 1);
	(void) poll (NULL, 0, MULTIPLEX_SHORT_TIMEOUT);

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_wait (&results.done, MULTIPLEX_SOME + 1);

	test_check_unsigned_eq (
		multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_LIMIT]), MULTIPLEX_SOME - MULTIPLEX_LIMIT, NULL
	);
	test_check_unsigned_eq (
		multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_TIMEOUT]), MULTIPLEX_LIMIT + 1, NULL
	);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// a request that is refused is sent again, also when there is only one connection and no time limit
static void test_multiplex_refused (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .refuses = 1 });
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 1);
	cerver_http_client_set_request_timeout (client, 0);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, 1, &results);
	multiplex_all_good (server, &results, 1);
	test_check_unsigned_eq (multiplex_value (&server->n_requests), 2, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

	server = multiplex_server_start ((MultiplexScript) { .refuses = MULTIPLEX_MANY });
	client = multiplex_client ();
	(void) memset (&results, 0, sizeof (results));

	multiplex_send (client, server->port, 1, &results);
	multiplex_all_failed (&results, CERVER_HTTP_CLIENT_ERROR_REFUSED, 1);
	test_check_unsigned_eq (multiplex_value (&server->n_requests), MULTIPLEX_SENT_TIMES, NULL);

	// its time ends while it waits to be sent again
	(void) memset (&results, 0, sizeof (results));
	cerver_http_client_set_request_timeout (client, MULTIPLEX_SHORTER_TIMEOUT);
	multiplex_send (client, server->port, 1, &results);
	multiplex_all_failed (&results, CERVER_HTTP_CLIENT_ERROR_TIMEOUT, 1);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// each connection ends with a GOAWAY: what it did not process goes in another one, and nothing is processed twice
static void test_multiplex_goaway (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .has_limit = true, .limit = MULTIPLEX_LIMIT, .streams_per_connection = MULTIPLEX_LIMIT }
	);
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_all_good (server, &results, MULTIPLEX_SOME);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// what a connection did not process goes to the other one of its destination, that is open
static void test_multiplex_goaway_other (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) {
		.has_limit = true, .limit = MULTIPLEX_LIMIT,
		.streams_per_connection = 2, .endings = 1, .gathers = true
	});
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 2);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_MANY, &results);
	multiplex_all_good (server, &results, MULTIPLEX_MANY);

	// the one that ended is replaced at most once
	test_check (multiplex_value (&server->n_connections) > 1, "there was only one connection");
	test_check (multiplex_value (&server->n_connections) <= 3, "the requests opened more connections");
	test_check (multiplex_value (&server->n_requests) > MULTIPLEX_MANY, "no request was sent again");

	// the other connection went on: its destination has no limit anymore
	test_check_unsigned_eq (multiplex_value (&results.processed), 0, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// a connection ends with more streams than the ones that its server processed: the rest goes in the next one
static void test_multiplex_goaway_over (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .has_limit = true, .limit = MULTIPLEX_LIMIT * 2, .streams_per_connection = MULTIPLEX_LIMIT }
	);
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 1);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_LIMIT + (MULTIPLEX_LIMIT / 2), &results);
	multiplex_all_good (server, &results, MULTIPLEX_LIMIT + (MULTIPLEX_LIMIT / 2));

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// each connection takes a few of the requests that it gets: the last ones need more connections than the times that a
// request that is refused is sent again
static void test_multiplex_goaway_many (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .streams_per_connection = MULTIPLEX_LIMIT });
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 1);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_MANY / 4, &results);
	multiplex_all_good (server, &results, MULTIPLEX_MANY / 4);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// the oldest ones go first in each connection: none is left behind by the ones that arrived after it
static void test_multiplex_goaway_order (void) {

	for (unsigned int processed = 1; processed <= 2; processed++) {
		MultiplexServer *server = multiplex_server_start (
			(MultiplexScript) { .streams_per_connection = processed, .gathers = true }
		);
		CerverHttpClient *client = multiplex_client ();
		cerver_http_client_set_max_connections (client, 1);
		MultiplexResults results = { 0 };
		const unsigned int count = (processed == 1) ? (MULTIPLEX_MANY / 4) : MULTIPLEX_MANY;

		multiplex_send (client, server->port, count, &results);
		multiplex_all_good (server, &results, count);
		test_check (multiplex_value (&results.most) > 0, "no request was sent again");
		test_check (multiplex_value (&results.most) <= MULTIPLEX_MOST_REPEATS, "a request was left behind");

		cerver_http_client_delete (client);
		multiplex_server_end (server);
	}

}

// an old request always fails, or its time ends when it waits: the ones behind it go on
static void test_multiplex_first_fails (void) {

	const MultiplexScript scripts[] = {
		{ .has_limit = true, .limit = MULTIPLEX_LIMIT, .refuses_bodies = true },
		{ .has_limit = true, .limit = MULTIPLEX_LIMIT, .raises = true }
	};

	for (unsigned int idx = 0; idx < (sizeof (scripts) / sizeof (scripts[0])); idx++) {
		const bool refused = scripts[idx].refuses_bodies;

		MultiplexServer *server = multiplex_server_start (scripts[idx]);
		CerverHttpClient *client = multiplex_client ();
		cerver_http_client_set_max_connections (client, 1);
		MultiplexResults failed = { 0 };
		MultiplexResults results = { 0 };

		char url[MULTIPLEX_URL_SIZE] = { 0 };
		(void) snprintf (url, MULTIPLEX_URL_SIZE, "http://127.0.0.1:%u/", (unsigned int) server->port);

		CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, url);
		if (refused) {
			test_check_unsigned_eq (cerver_http_client_request_set_body (request, "text/plain", "body", 4), 0, NULL);
		}

		else {
			cerver_http_client_request_set_timeout (request, MULTIPLEX_SHORTER_TIMEOUT);
		}

		// the one that opens the connection does not wait for the streams that its server takes
		multiplex_send (client, server->port, 1, &results);
		test_check_unsigned_eq (cerver_http_client_request_send (request, multiplex_handler, &failed), 0, NULL);
		multiplex_send (client, server->port, MULTIPLEX_MANY - 1, &results);

		multiplex_all_failed (
			&failed, refused ? CERVER_HTTP_CLIENT_ERROR_REFUSED : CERVER_HTTP_CLIENT_ERROR_TIMEOUT, 1
		);
		multiplex_wait (&results.done, MULTIPLEX_MANY);
		test_check_unsigned_eq (multiplex_value (&results.good), MULTIPLEX_MANY, NULL);
		test_check_unsigned_eq (
			multiplex_value (&server->n_requests), MULTIPLEX_MANY + (refused ? MULTIPLEX_SENT_TIMES : 0), NULL
		);

		cerver_http_client_delete (client);
		multiplex_server_end (server);
	}

}

// a server ended a connection early once, and the next one answers when it has many requests: it gets them after a while
static void test_multiplex_goaway_once (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) {
		.streams_per_connection = 1, .endings = 1, .gathers = true, .together = MULTIPLEX_SOME / 2
	});
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_all_good (server, &results, MULTIPLEX_SOME);
	test_check_unsigned_eq (multiplex_value (&server->n_connections), 2, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// after a connection that ended early, each response makes room for more requests: the next one gets all that it takes
static void test_multiplex_goaway_grows (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) {
		.has_limit = true, .limit = MULTIPLEX_LIMIT, .streams_per_connection = 1, .endings = 1, .gathers = true
	});
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 1);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_MANY, &results);
	multiplex_all_good (server, &results, MULTIPLEX_MANY);
	test_check_unsigned_eq (multiplex_value (&server->n_connections), 2, NULL);
	// by its responses, long before the time that also makes room
	test_check (multiplex_value (&server->n_until_full) > 0, "the next connection never got all that it takes");
	test_check (multiplex_value (&server->n_until_full) <= (MULTIPLEX_MANY / 4), "the responses made no room");
	test_check (
		multiplex_value (&server->polls_until_full) < test_milliseconds (MULTIPLEX_LONG_TIMEOUT), "only the time made room"
	);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// a connection that starts with a few requests takes the others soon: they do not count in the limit of the ones that wait
static void test_multiplex_goaway_waiting (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) {
		.streams_per_connection = 1, .endings = 1, .gathers = true, .together = 4
	});
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 1);
	cerver_http_client_set_max_waiting (client, MULTIPLEX_LIMIT);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, 2, &results);
	multiplex_wait (&server->n_requests, 3);

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_all_good (server, &results, MULTIPLEX_SOME + 2);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// a request that was sent again as many times as it can be is not sent once more
static void test_multiplex_goaway_most (void) {

	for (unsigned int left = 0; left < 2; left++) {
		MultiplexServer *server = multiplex_server_start (
			(MultiplexScript) { .streams_per_connection = 1, .gathers = true }
		);
		CerverHttpClient *client = multiplex_client ();
		cerver_http_client_set_max_connections (client, 1);
		MultiplexResults first = { 0 };
		MultiplexResults second = { 0 };

		char url[MULTIPLEX_URL_SIZE] = { 0 };
		(void) snprintf (url, MULTIPLEX_URL_SIZE, "http://127.0.0.1:%u/", (unsigned int) server->port);

		multiplex_send (client, server->port, 1, &first);

		CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, url);
		request->n_repeats = HTTP_CLIENT_REPEATS - left;
		// a connection that processed others did not refuse it
		request->n_refusals = MULTIPLEX_SENT_TIMES - 1;
		test_check_unsigned_eq (cerver_http_client_request_send (request, multiplex_handler, &second), 0, NULL);

		multiplex_wait (&first.good, 1);
		multiplex_wait (left ? &second.good : &second.errors[CERVER_HTTP_CLIENT_ERROR_REFUSED], 1);
		test_check_unsigned_eq (multiplex_value (&server->n_requests), 2 + left, NULL);

		cerver_http_client_delete (client);
		multiplex_server_end (server);
	}

}

// the time of a request ends between the connections that did not process it, long before the limit of its repeats
static void test_multiplex_goaway_timeout (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .streams_per_connection = 1, .slow = MULTIPLEX_SLOW, .unanswered = true }
	);
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 1);
	cerver_http_client_set_request_timeout (client, MULTIPLEX_SHORT_TIMEOUT);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_wait (&results.done, MULTIPLEX_SOME);

	const unsigned int expired = multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_TIMEOUT]);
	const unsigned int received = multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_RECEIVE]);

	test_check_unsigned_eq (expired + received, MULTIPLEX_SOME, NULL);
	test_check (expired > 0, "no request ended with its time");
	test_check (multiplex_value (&server->n_connections) > 1, "no request was sent again");

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// a server that spoke HTTP/2 is not there anymore: the requests that wait fail together
static void test_multiplex_gone (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .has_limit = true, .limit = MULTIPLEX_LIMIT, .unanswered = true }
	);
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_connections (client, 1);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_wait (&server->n_requests, MULTIPLEX_LIMIT);
	multiplex_server_end (server);

	multiplex_wait (&results.done, MULTIPLEX_SOME);
	test_check_unsigned_eq (
		multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_RECEIVE]), MULTIPLEX_LIMIT, NULL
	);
	test_check_unsigned_eq (
		multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_CONNECT]), MULTIPLEX_SOME - MULTIPLEX_LIMIT, NULL
	);
	test_check_unsigned_eq (cerver_http_client_get_connections (client), 2, NULL);

	cerver_http_client_delete (client);

}

// a server that is not there anymore still answers a stream: its connection serves no other request, so the ones that
// wait fail together
static void test_multiplex_left (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .streams_per_connection = 1, .gathers = true, .leaves = true, .unanswered = true }
	);
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_request_timeout (client, 0);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_wait (&results.done, MULTIPLEX_SOME - 1);
	test_check_unsigned_eq (
		multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_CONNECT]), MULTIPLEX_SOME - 1, NULL
	);
	test_check_unsigned_eq (cerver_http_client_get_connections (client), 2, NULL);

	cerver_http_client_delete (client);
	test_check_unsigned_eq (multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_STOPPED]), 1, NULL);

	multiplex_server_end (server);

}

typedef struct MultiplexAgain {

	CerverHttpClient *client;
	u16 port;

	MultiplexResults failed;
	MultiplexResults results;
	u64 n_connections;

} MultiplexAgain;

// its loop takes all of these requests before it knows that their connection failed
static void multiplex_again_handler (const CerverHttpClientResponse *response, void *data) {

	MultiplexAgain *again = (MultiplexAgain *) data;

	again->n_connections = cerver_http_client_get_connections (again->client);

	multiplex_send (again->client, again->port, MULTIPLEX_SOME, &again->results);

	multiplex_handler (response, &again->failed);

}

// a connection that ends says nothing of the next ones, also when something happens to it later: a server that is not
// there gets one connection for all the requests that wait
static void test_multiplex_left_again (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) {
		.has_limit = true, .limit = MULTIPLEX_LIMIT,
		.streams_per_connection = 2, .gathers = true, .leaves = true, .unanswered = true
	});
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_request_timeout (client, 0);
	MultiplexResults first = { 0 };
	MultiplexAgain again = { .client = client, .port = server->port };

	char url[MULTIPLEX_URL_SIZE] = { 0 };
	(void) snprintf (url, MULTIPLEX_URL_SIZE, "http://127.0.0.1:%u/", (unsigned int) server->port);

	// its server processes these two, and it answers none
	multiplex_send (client, server->port, 1, &first);
	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, url);
	cerver_http_client_request_set_timeout (request, test_milliseconds (MULTIPLEX_LONG_TIMEOUT));
	test_check_unsigned_eq (cerver_http_client_request_send (request, multiplex_again_handler, &again), 0, NULL);

	// all of them have a place in that connection, so its server never gets another one
	multiplex_send (client, server->port, MULTIPLEX_LIMIT - 2, &first);
	multiplex_all_failed (&first, CERVER_HTTP_CLIENT_ERROR_CONNECT, MULTIPLEX_LIMIT - 2);

	multiplex_all_failed (&again.failed, CERVER_HTTP_CLIENT_ERROR_TIMEOUT, 1);
	multiplex_all_failed (&again.results, CERVER_HTTP_CLIENT_ERROR_CONNECT, MULTIPLEX_SOME);
	test_check_unsigned_eq (cerver_http_client_get_connections (client), again.n_connections + 1, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// a request that its server could have processed is not sent again
static void test_multiplex_cut (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .cuts = 1 });
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, 1, &results);
	multiplex_all_failed (&results, CERVER_HTTP_CLIENT_ERROR_RECEIVE, 1);
	test_check_unsigned_eq (multiplex_value (&server->n_requests), 1, NULL);

	// the next one opens another connection
	multiplex_send (client, server->port, 1, &results);
	multiplex_wait (&results.done, 2);
	test_check_unsigned_eq (multiplex_value (&results.good), 1, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// what no request can do is found out once, not once for each request
static void test_multiplex_never (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .plain = true });
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
	multiplex_all_failed (&results, CERVER_HTTP_CLIENT_ERROR_RESPONSE, MULTIPLEX_SOME);
	test_check (multiplex_value (&server->n_connections) < MULTIPLEX_SOME, "each request opened a connection");

	const u16 port = server->port;
	multiplex_server_end (server);

	(void) memset (&results, 0, sizeof (results));
	multiplex_send (client, port, MULTIPLEX_SOME, &results);
	multiplex_all_failed (&results, CERVER_HTTP_CLIENT_ERROR_CONNECT, MULTIPLEX_SOME);

	cerver_http_client_delete (client);

}

static void test_multiplex_timeout (void) {

	const MultiplexScript scripts[] = { { .silent = true }, { .unanswered = true } };

	for (unsigned int idx = 0; idx < (sizeof (scripts) / sizeof (scripts[0])); idx++) {
		MultiplexServer *server = multiplex_server_start (scripts[idx]);
		CerverHttpClient *client = multiplex_client ();
		cerver_http_client_set_request_timeout (client, MULTIPLEX_SHORT_TIMEOUT);
		MultiplexResults results = { 0 };

		multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
		multiplex_all_failed (&results, CERVER_HTTP_CLIENT_ERROR_TIMEOUT, MULTIPLEX_SOME);

		cerver_http_client_delete (client);
		multiplex_server_end (server);
	}

}

// a connection that is not kept says so to its server
static void test_multiplex_idle (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { 0 });
	CerverHttpClient *client = multiplex_client ();
	cerver_http_client_set_max_idle_connections (client, 0);
	cerver_http_client_set_idle_timeout (client, MULTIPLEX_IDLE_TIMEOUT);
	MultiplexResults results = { 0 };

	multiplex_send (client, server->port, 1, &results);
	multiplex_all_good (server, &results, 1);
	multiplex_wait (&server->n_goaways, 1);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// a client that is deleted ends its requests, at any moment of them
static void test_multiplex_delete (void) {

	MultiplexServer *server = multiplex_server_start (
		(MultiplexScript) { .has_limit = true, .limit = MULTIPLEX_LIMIT }
	);

	for (unsigned int idx = 0; idx < MULTIPLEX_DELETES; idx++) {
		CerverHttpClient *client = multiplex_client ();
		MultiplexResults results = { 0 };

		multiplex_send (client, server->port, MULTIPLEX_SOME, &results);
		(void) poll (NULL, 0, (int) (idx % MULTIPLEX_LIMIT));

		cerver_http_client_delete (client);
		test_check_unsigned_eq (multiplex_value (&results.done), MULTIPLEX_SOME, NULL);
	}

	multiplex_server_end (server);

}

// a request whose body does not fit in the sockets of a server that never reads
static void multiplex_send_long (
	CerverHttpClient *client, const u16 port, const u32 timeout, MultiplexResults *results
) {

	char url[MULTIPLEX_URL_SIZE] = { 0 };
	(void) snprintf (url, MULTIPLEX_URL_SIZE, "http://127.0.0.1:%u/", (unsigned int) port);

	char *body = (char *) calloc (1, MULTIPLEX_LONG_SIZE);
	test_check_ptr (body);

	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, url);
	test_check_unsigned_eq (
		cerver_http_client_request_set_body (request, "text/plain", body, MULTIPLEX_LONG_SIZE), 0, NULL
	);
	cerver_http_client_request_set_timeout (request, timeout);

	test_check_unsigned_eq (cerver_http_client_request_send (request, multiplex_handler, results), 0, NULL);

	free (body);

}

// the end of a client does not wait for the bytes that its server does not read
static void multiplex_delete_timed (CerverHttpClient *client, const double seconds) {

	const double start = test_wait_now ();
	cerver_http_client_delete (client);

	test_check (
		(test_wait_now () - start) < (seconds * (double) test_time_scale ()), "the client waited for its server"
	);

}

static void test_multiplex_deaf (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .deaf = true });

	// its request ends before it, or with it
	for (unsigned int idx = 0; idx < 2; idx++) {
		CerverHttpClient *client = multiplex_client ();
		MultiplexResults results = { 0 };

		multiplex_send_long (client, server->port, idx ? MULTIPLEX_SHORT_TIMEOUT : 0, &results);
		multiplex_wait (&server->n_connections, idx + 1);

		if (idx) multiplex_wait (&results.done, 1);
		else (void) poll (NULL, 0, MULTIPLEX_SHORT_TIMEOUT);

		multiplex_delete_timed (client, MULTIPLEX_DELETE_WAIT);
		multiplex_all_failed (
			&results, idx ? CERVER_HTTP_CLIENT_ERROR_TIMEOUT : CERVER_HTTP_CLIENT_ERROR_STOPPED, 1
		);
	}

	multiplex_server_end (server);

}

// a request that was being sent when its connection was reset is sent again when a GOAWAY says that it was not processed
static void test_multiplex_reset (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .resets = MULTIPLEX_SHUTS });
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults results = { 0 };

	multiplex_send_long (client, server->port, 0, &results);
	multiplex_all_good (server, &results, 1);
	test_check_unsigned_eq (multiplex_value (&server->n_connections), MULTIPLEX_SHUTS + 1, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

// the time of the request that opened a connection ends before it connects: the one that waits takes the connection
static void test_multiplex_handed (void) {

	MultiplexServer *server = multiplex_server_start ((MultiplexScript) { .full = true });
	CerverHttpClient *client = multiplex_client ();
	MultiplexResults first = { 0 };
	MultiplexResults second = { 0 };

	char url[MULTIPLEX_URL_SIZE] = { 0 };
	(void) snprintf (url, MULTIPLEX_URL_SIZE, "http://127.0.0.1:%u/", (unsigned int) server->port);

	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, url);
	cerver_http_client_request_set_timeout (request, MULTIPLEX_SHORT_TIMEOUT);
	test_check_unsigned_eq (cerver_http_client_request_send (request, multiplex_handler, &first), 0, NULL);
	multiplex_send (client, server->port, MULTIPLEX_SOME, &second);

	multiplex_all_failed (&first, CERVER_HTTP_CLIENT_ERROR_TIMEOUT, 1);
	test_check_unsigned_eq (multiplex_value (&second.done), 0, NULL);
	__atomic_store_n (&server->opened, true, __ATOMIC_SEQ_CST);

	multiplex_all_good (server, &second, MULTIPLEX_SOME);
	test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);

	cerver_http_client_delete (client);
	multiplex_server_end (server);

}

static void *multiplex_cerver_run (void *cerver_ptr) {

	test_check_start (cerver_start ((Cerver *) cerver_ptr));

	return NULL;

}

// the client of a cerver is deleted while its loops go on, right after its last response: the loops have the
// connections that it kept, and they do not touch it once it is released
static void test_multiplex_cerver (void) {

	Cerver *cerver = cerver_create_web ("multiplex", MULTIPLEX_CERVER_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, multiplex_backend);
	cerver_set_io_threads (cerver, MULTIPLEX_CERVER_LOOPS);
	cerver_set_reusable_address_flags (cerver, true);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	cerver_http_set_not_found_handler (http_cerver);
	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	pthread_t thread;
	test_check (!pthread_create (&thread, NULL, multiplex_cerver_run, cerver), "the cerver did not start");

	// its clients send when its loops are open
	CerverHttpClient *probe = cerver_http_client_create (http_cerver);
	MultiplexResults probed = { 0 };
	for (unsigned int idx = 0; !probed.done && (idx < MULTIPLEX_LOOKS); idx++) {
		CerverHttpClientRequest *request = cerver_http_client_request_create (
			probe, REQUEST_METHOD_GET, MULTIPLEX_CERVER_URL
		);

		if (cerver_http_client_request_send (request, multiplex_handler, &probed)) (void) poll (NULL, 0, MULTIPLEX_POLL);
		else multiplex_wait (&probed.done, 1);
	}

	for (unsigned int idx = 0; idx < MULTIPLEX_CERVER_DELETES; idx++) {
		CerverHttpClient *client = cerver_http_client_create (http_cerver);
		test_check_ptr (client);

		if (idx % 2) cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);

		MultiplexResults results = { 0 };
		multiplex_send (client, MULTIPLEX_CERVER_PORT, MULTIPLEX_LIMIT, &results);

		cerver_http_client_delete (client);

		test_check_unsigned_eq (multiplex_value (&results.done), MULTIPLEX_LIMIT, NULL);
		test_check_unsigned_eq (multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_NONE]), MULTIPLEX_LIMIT, NULL);
	}

	// and with many connections for the same server, that a loop closes together
	MultiplexServer *limited = multiplex_server_start (
		(MultiplexScript) { .has_limit = true, .limit = 1, .slow = MULTIPLEX_SLOW }
	);
	CerverHttpClient *many = cerver_http_client_create (http_cerver);
	cerver_http_client_set_http2 (many, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	MultiplexResults answered = { 0 };
	multiplex_send (many, limited->port, MULTIPLEX_SOME, &answered);
	multiplex_all_good (limited, &answered, MULTIPLEX_SOME);
	test_check (multiplex_value (&limited->n_connections) > MULTIPLEX_CERVER_LOOPS, "no loop had many connections");
	cerver_http_client_delete (many);
	multiplex_server_end (limited);

	// and with a request whose server never reads
	MultiplexServer *deaf = multiplex_server_start ((MultiplexScript) { .deaf = true });
	CerverHttpClient *stuck = cerver_http_client_create (http_cerver);
	cerver_http_client_set_http2 (stuck, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	MultiplexResults ended = { 0 };
	multiplex_send_long (stuck, deaf->port, MULTIPLEX_SHORT_TIMEOUT, &ended);
	multiplex_delete_timed (stuck, MULTIPLEX_DELETE_WAIT);
	multiplex_all_failed (&ended, CERVER_HTTP_CLIENT_ERROR_TIMEOUT, 1);
	multiplex_server_end (deaf);

	// the cerver ends with the connections of a client in its loops
	CerverHttpClient *last = cerver_http_client_create (http_cerver);
	cerver_http_client_set_http2 (last, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	MultiplexResults results = { 0 };
	multiplex_send (last, MULTIPLEX_CERVER_PORT, MULTIPLEX_LIMIT, &results);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	(void) pthread_join (thread, NULL);

	cerver_http_client_delete (last);
	cerver_http_client_delete (probe);
	test_check_unsigned_eq (multiplex_value (&results.done), MULTIPLEX_LIMIT, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

typedef struct MultiplexBusy {

	unsigned int started;
	unsigned int released;

} MultiplexBusy;

// a job that has the only thread of its pool until it is released
static void multiplex_busy_work (void *busy_ptr) {

	MultiplexBusy *busy = (MultiplexBusy *) busy_ptr;

	multiplex_count (&busy->started);

	while (!multiplex_value (&busy->released)) (void) poll (NULL, 0, MULTIPLEX_POLL);

}

static void *multiplex_cerver_teardown (void *cerver_ptr) {

	test_check_unsigned_eq (cerver_teardown ((Cerver *) cerver_ptr), 0, NULL);

	return NULL;

}

// the cerver ends and rejects the look for an address that waits in its thpool: its requests fail and its client ends
static void test_multiplex_resolve_dropped (void) {

	Cerver *cerver = cerver_create_web ("resolve", MULTIPLEX_CERVER_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, multiplex_backend);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_io_threads (cerver, 1);
	cerver_set_thpool_n_threads (cerver, 1);
	cerver_set_drain_policy (cerver, CERVER_DRAIN_POLICY_REJECT);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	cerver_http_set_not_found_handler (http_cerver);

	CerverHttpClient *client = cerver_http_client_create (http_cerver);
	test_check_ptr (client);

	pthread_t thread;
	test_check (!pthread_create (&thread, NULL, multiplex_cerver_run, cerver), "the cerver did not start");

	// its loops are open when a request of its client is answered
	MultiplexResults probed = { 0 };
	for (unsigned int idx = 0; !probed.done && (idx < MULTIPLEX_LOOKS); idx++) {
		CerverHttpClientRequest *probe = cerver_http_client_request_create (
			client, REQUEST_METHOD_GET, MULTIPLEX_CERVER_URL
		);

		if (cerver_http_client_request_send (probe, multiplex_handler, &probed)) (void) poll (NULL, 0, MULTIPLEX_POLL);
		else multiplex_wait (&probed.done, 1);
	}

	MultiplexBusy busy = { 0 };
	test_check_int_eq (thpool_add_work (cerver->thpool, multiplex_busy_work, &busy), 0, NULL);
	multiplex_wait (&busy.started, 1);

	MultiplexResults results = { 0 };
	for (unsigned int idx = 0; idx < MULTIPLEX_AT_ONCE; idx++) {
		CerverHttpClientRequest *request = cerver_http_client_request_create (
			client, REQUEST_METHOD_GET, MULTIPLEX_NAME_URL
		);
		test_check_unsigned_eq (cerver_http_client_request_send (request, multiplex_handler, &results), 0, NULL);
	}

	const double deadline = test_wait_now () + (double) (MULTIPLEX_WAIT * test_time_scale ());
	while (!thpool_get_queued (cerver->thpool) && (test_wait_now () < deadline)) (void) poll (NULL, 0, MULTIPLEX_POLL);
	test_check_unsigned_eq (thpool_get_queued (cerver->thpool), 1, NULL);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	(void) pthread_join (thread, NULL);

	// the job that has the thread goes on: only what is queued is rejected
	test_check (!pthread_create (&thread, NULL, multiplex_cerver_teardown, cerver), "the cerver did not end");

	multiplex_wait (&results.done, MULTIPLEX_AT_ONCE);
	test_check_unsigned_eq (multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_RESOLVE]), MULTIPLEX_AT_ONCE, NULL);

	// a client is deleted before the memory of its cerver, that waits for the job
	multiplex_delete_timed (client, MULTIPLEX_DELETE_WAIT);

	multiplex_count (&busy.released);
	(void) pthread_join (thread, NULL);

}

// many requests to a name that is not known yet look for it once, with one place in the thpool of the cerver: the
// time of the one that looks for it can end, and the rest still take its addresses
static void test_multiplex_resolve_once (void) {

	Cerver *cerver = cerver_create_web ("names", MULTIPLEX_CERVER_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, multiplex_backend);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_io_threads (cerver, 1);
	cerver_set_thpool_n_threads (cerver, 1);
	cerver_set_thpool_queue_size (cerver, 1);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	cerver_http_set_not_found_handler (http_cerver);

	CerverHttpClient *client = cerver_http_client_create (http_cerver);
	test_check_ptr (client);

	pthread_t thread;
	test_check (!pthread_create (&thread, NULL, multiplex_cerver_run, cerver), "the cerver did not start");

	MultiplexResults probed = { 0 };
	for (unsigned int idx = 0; !probed.done && (idx < MULTIPLEX_LOOKS); idx++) {
		CerverHttpClientRequest *probe = cerver_http_client_request_create (
			client, REQUEST_METHOD_GET, MULTIPLEX_CERVER_URL
		);

		if (cerver_http_client_request_send (probe, multiplex_handler, &probed)) (void) poll (NULL, 0, MULTIPLEX_POLL);
		else multiplex_wait (&probed.done, 1);
	}

	MultiplexBusy busy = { 0 };
	test_check_int_eq (thpool_add_work (cerver->thpool, multiplex_busy_work, &busy), 0, NULL);
	multiplex_wait (&busy.started, 1);

	MultiplexResults first = { 0 };
	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, REQUEST_METHOD_GET, MULTIPLEX_NAME_URL
	);
	cerver_http_client_request_set_timeout (request, MULTIPLEX_LONG_TIMEOUT);
	test_check_unsigned_eq (cerver_http_client_request_send (request, multiplex_handler, &first), 0, NULL);

	MultiplexResults results = { 0 };
	for (unsigned int idx = 0; idx < MULTIPLEX_NAMES; idx++) {
		request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, MULTIPLEX_NAME_URL);
		test_check_unsigned_eq (cerver_http_client_request_send (request, multiplex_handler, &results), 0, NULL);
	}

	// all of them are in the loop when the time of the first one ends
	multiplex_wait (&first.done, 1);
	test_check_unsigned_eq (multiplex_value (&first.errors[CERVER_HTTP_CLIENT_ERROR_TIMEOUT]), 1, NULL);
	test_check_unsigned_eq (multiplex_value (&results.done), 0, "a request did not wait for the address");
	test_check_unsigned_eq (thpool_get_queued (cerver->thpool), 1, NULL);

	multiplex_count (&busy.released);

	multiplex_wait (&results.done, MULTIPLEX_NAMES);
	test_check_unsigned_eq (multiplex_value (&results.errors[CERVER_HTTP_CLIENT_ERROR_NONE]), MULTIPLEX_NAMES, NULL);
	test_check_null_ptr (client->pools[0].resolving);

	multiplex_delete_timed (client, MULTIPLEX_DELETE_WAIT);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	(void) pthread_join (thread, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

#pragma endregion

static void multiplex_tests_run (void) {

	(void) printf ("\nTesting the connections of HTTP/2 of the HTTP client with %s...\n",
		cerver_events_backend_to_string (multiplex_backend)
	);

	test_run (test_multiplex_one);
	test_run (test_multiplex_limit);
	test_run (test_multiplex_max_connections);
	test_run (test_multiplex_shut);
	test_run (test_multiplex_shut_ended);
	test_run (test_multiplex_shut_again);
	test_run (test_multiplex_known);
	test_run (test_multiplex_waiting);
	test_run (test_multiplex_refused);
	test_run (test_multiplex_goaway);
	test_run (test_multiplex_goaway_other);
	test_run (test_multiplex_goaway_over);
	test_run (test_multiplex_goaway_many);
	test_run (test_multiplex_goaway_order);
	test_run (test_multiplex_goaway_once);
	test_run (test_multiplex_goaway_grows);
	test_run (test_multiplex_goaway_waiting);
	test_run (test_multiplex_goaway_most);
	test_run (test_multiplex_first_fails);
	test_run (test_multiplex_goaway_timeout);
	test_run (test_multiplex_gone);
	test_run (test_multiplex_left);
	test_run (test_multiplex_left_again);
	test_run (test_multiplex_cut);
	test_run (test_multiplex_never);
	test_run (test_multiplex_timeout);
	test_run (test_multiplex_idle);
	test_run (test_multiplex_delete);
	test_run (test_multiplex_deaf);
	test_run (test_multiplex_reset);
	test_run (test_multiplex_handed);
	test_run (test_multiplex_cerver);
	test_run (test_multiplex_resolve_dropped);
	test_run (test_multiplex_resolve_once);

}

void http_tests_client_multiplex (void) {

	if (!test_backend_is (TEST_BACKEND_URING)) {
		multiplex_backend = CERVER_EVENTS_BACKEND_EPOLL;

		multiplex_tests_run ();
	}

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_URING);
	const bool available = (client != NULL);
	cerver_http_client_delete (client);

	if (!test_backend_is (TEST_BACKEND_EPOLL) && (available || test_backend_is (TEST_BACKEND_URING))) {
		multiplex_backend = CERVER_EVENTS_BACKEND_URING;

		multiplex_tests_run ();
	}

	(void) printf ("Done!\n");

}
