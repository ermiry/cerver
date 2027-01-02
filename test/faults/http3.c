#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/http3/http3.h>
#include <cerver/http/requests/body.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "cerver/http/core/types.h"
#include "cerver/http/http3/internal.h"
#include "cerver/http/http3/session.h"

#include "cerver/quic/provider.h"

#include "../http3/client.h"
#include "../test.h"
#include "../tls/tls.h"
#include "faults.h"
#include "http3.h"

// a cerver with HTTP/3 whose allocations fail one by one, in any of its threads, while a client in a thread that never
// fails asks for all that it does: each request ends, with its answer or without it, and the next client finds it whole

#define FAULTS_HTTP3_PORT				7840
#define FAULTS_HTTP3_THREADS			2
#define FAULTS_HTTP3_LARGE				(1 << 19)
#define FAULTS_HTTP3_UPLOAD				50000
#define FAULTS_HTTP3_PIECE				3000
#define FAULTS_HTTP3_PIECES				20
// a run whose failures are not of its requests: what its threads do meanwhile
#define FAULTS_HTTP3_MAX_RUNS			(1 << 11)
#define FAULTS_HTTP3_CLEAN_RUNS			60
#define FAULTS_HTTP3_NEVER				(1 << 30)
#define FAULTS_HTTP3_WAIT				1000
#define FAULTS_HTTP3_WAITS				(1 << 14)

typedef struct FaultsHttp3 {

	const TestCertificates *certificates;
	Cerver *cerver;
	pthread_t thread;
	u16 port;
	char *large;
	unsigned long whole;
	unsigned long cut;

} FaultsHttp3;

static FaultsHttp3 *faults_http3 = NULL;

// the requests whose body did not have its last event; only the loop of the cerver changes it
static long faults_http3_takes = 0;

#pragma region server

static void faults_http3_text (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, "text", 4);

}

static void faults_http3_large (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, faults_http3->large, FAULTS_HTTP3_LARGE);

}

static void faults_http3_stream (CerverHttpContext *context) {

	if (!cerver_http_response_stream_begin (context)) {
		u8 failed = 0;
		for (unsigned int i = 0; !failed && (i < FAULTS_HTTP3_PIECES); i++) {
			failed = cerver_http_response_stream_write (context, faults_http3->large, FAULTS_HTTP3_PIECE);
		}

		(void) cerver_http_response_stream_end (context);
	}

}

static void faults_http3_upload (CerverHttpContext *context) {

	const CerverHttpView body = cerver_http_request_body (context);
	const bool same = (body.length == FAULTS_HTTP3_UPLOAD) && !memcmp (body.data, faults_http3->large, body.length);
	(void) cerver_http_response_send_text (context, same ? "same" : "none", 4);

}

typedef struct FaultsHttp3Take {

	size_t length;
	bool same;

} FaultsHttp3Take;

static void faults_http3_taken (CerverHttpContext *context, const FaultsHttp3Take *take, const bool ended) {

	const bool same = take->same && (take->length == FAULTS_HTTP3_UPLOAD);

	if (ended) (void) cerver_http_response_send_text (context, same ? "same" : "none", 4);
	else (void) cerver_http_response_send_json_error (context, HTTP_STATUS_INTERNAL_SERVER_ERROR, "cut");

}

static void faults_http3_take (FaultsHttp3Take *take, const void *piece, const size_t length) {

	take->same = take->same && ((take->length + length) <= FAULTS_HTTP3_UPLOAD)
		&& !memcmp (piece, faults_http3->large + take->length, length);
	take->length += length;

}

static void faults_http3_piece (
	CerverHttpContext *context, const CerverHttpBodyEvent event, const void *piece, const size_t length, void *data
) {

	FaultsHttp3Take *take = (FaultsHttp3Take *) data;

	if (event == CERVER_HTTP_BODY_EVENT_PIECE) faults_http3_take (take, piece, length);

	else {
		faults_http3_taken (context, take, event == CERVER_HTTP_BODY_EVENT_END);
		(void) cerver_http_context_complete (context);
		faults_http3_takes -= 1;
		free (take);
	}

}

// the body comes by pieces to the loop of its request
static void faults_http3_receive (CerverHttpContext *context) {

	FaultsHttp3Take *take = (FaultsHttp3Take *) calloc (1, sizeof (FaultsHttp3Take));
	if (take) take->same = true;

	// its method can be called as soon as this handler returns, never before
	const bool taken = take && !cerver_http_request_body_receive (context, faults_http3_piece, take);

	if (taken) faults_http3_takes += 1;
	else (void) cerver_http_response_send_json_error (context, HTTP_STATUS_INTERNAL_SERVER_ERROR, "cut");

	if (!taken) free (take);

}

// or a thread waits for its pieces
static void faults_http3_read (CerverHttpContext *context) {

	FaultsHttp3Take take = { 0, true };
	char buffer[FAULTS_HTTP3_PIECE];

	ssize_t got = 0;
	while ((got = cerver_http_request_body_read (context, buffer, sizeof (buffer))) > 0) {
		faults_http3_take (&take, buffer, (size_t) got);
	}

	faults_http3_taken (context, &take, !got);

}

static void faults_http3_message (CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size) {

	(void) cerver_http_web_socket_send (web_socket, type, data, size);

}

static void faults_http3_routes (CerverHttp *http_cerver) {

	CerverHttpWebSocketHandlers handlers;
	(void) memset (&handlers, 0, sizeof (CerverHttpWebSocketHandlers));
	handlers.on_message = faults_http3_message;

	for (unsigned int i = 0; i < 2; i++) {
		CerverHttpGroup *group = cerver_http_group_create (http_cerver, i ? "pool" : "loop");
		test_check_ptr (group);
		if (i) cerver_http_group_set_pool (group, HTTP_POOL_DEFAULT_NAME);
		test_check_ptr (cerver_http_group_get (group, "text", faults_http3_text));
		test_check_ptr (cerver_http_group_get (group, "large", faults_http3_large));
		test_check_ptr (cerver_http_group_get (group, "stream", faults_http3_stream));
		test_check_ptr (cerver_http_group_post (group, "upload", faults_http3_upload));
		CerverHttpEndpoint *pieces = cerver_http_group_post (group, "pieces", i ? faults_http3_read : faults_http3_receive);
		test_check_ptr (pieces);
		cerver_http_endpoint_set_body_streaming (pieces, true);
		test_check_ptr (cerver_http_group_web_socket_add (group, "socket", &handlers));
	}

}

static void *faults_http3_thread (void *cerver) {

	(void) cerver_start ((Cerver *) cerver);

	return NULL;

}

static void faults_http3_start (FaultsHttp3 *faults) {

	faults->port += 1;
	faults->cerver = cerver_create_web ("faults-http3", faults->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (faults->cerver);
	cerver_set_reusable_address_flags (faults->cerver, true);
	cerver_set_thpool_n_threads (faults->cerver, FAULTS_HTTP3_THREADS);
	cerver_set_io_threads (faults->cerver, 1);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, faults->certificates->server_chain, faults->certificates->server_key), 0, NULL
	);
	test_check_unsigned_eq (cerver_set_tls (faults->cerver, settings), 0, NULL);

	HttpCerver *http_cerver = (HttpCerver *) cerver_http_get (faults->cerver);
	test_check_unsigned_eq (cerver_http_set_http3 (http_cerver, true), 0, NULL);
	faults_http3_routes (http_cerver);

	test_check_int_eq (pthread_create (&faults->thread, NULL, faults_http3_thread, faults->cerver), 0, NULL);
	while (!__atomic_load_n (&http_cerver->http3->listeners, __ATOMIC_ACQUIRE)) (void) usleep (FAULTS_HTTP3_WAIT);

}

static void faults_http3_stop (FaultsHttp3 *faults) {

	(void) cerver_shutdown (faults->cerver);
	(void) pthread_join (faults->thread, NULL);
	test_check_unsigned_eq (cerver_teardown (faults->cerver), 0, NULL);
	test_check_true (!faults_http3_takes);

}

static u64 faults_http3_active (const FaultsHttp3 *faults) {

	Http3Stats stats;
	(void) cerver_http_get_http3_stats (cerver_http_get (faults->cerver), &stats);

	return stats.n_active_connections;

}

#pragma endregion

#pragma region client

// what a response says that is whole is whole: one that is cut says so
static void faults_http3_check (FaultsHttp3 *faults, const H3Exchange *exchange, const size_t length, const char *text) {

	if (!exchange->cancelled && (exchange->status == 200)) {
		test_check_unsigned_eq (exchange->length, length, NULL);
		if (text) test_check_true (!memcmp (exchange->received, text, length));
		else test_check_true (!memcmp (exchange->received, faults->large, FAULTS_HTTP3_PIECE));
		faults->whole += 1;
	}

	else {
		test_check_true (exchange->cancelled || (exchange->status >= 500));
		faults->cut += 1;
	}

}

static void faults_http3_ask (FaultsHttp3 *faults, H3Client *client, const char *place) {

	static const char *const paths[] = { "text", "large", "stream", "large" };

	const size_t first = client->count;
	char path[32];
	for (unsigned int i = 0; i < 4; i++) {
		(void) snprintf (path, sizeof (path), "/%s/%s", place, paths[i]);
		(void) h3_client_ask (client, "GET", path, NULL, 0, -1);
	}
	(void) snprintf (path, sizeof (path), "/%s/upload", place);
	for (unsigned int i = 0; i < 2; i++) (void) h3_client_ask (
		client, "POST", path, faults->large, FAULTS_HTTP3_UPLOAD, i ? FAULTS_HTTP3_UPLOAD : -1
	);

	(void) snprintf (path, sizeof (path), "/%s/pieces", place);
	for (unsigned int i = 0; i < 2; i++) (void) h3_client_ask (
		client, "POST", path, faults->large, FAULTS_HTTP3_UPLOAD, i ? FAULTS_HTTP3_UPLOAD : -1
	);

	(void) snprintf (path, sizeof (path), "/%s/socket", place);
	H3Exchange *socket = h3_client_tunnel (client, path);
	static const u8 hello[] = { 0x82, 0x85, 0, 0, 0, 0, 'h', 'e', 'l', 'l', 'o' };
	h3_client_say (client, socket, hello, sizeof (hello));
	while (!socket->ended && (socket->length < 7)) h3_client_step (client);

	// the last one is left in the middle
	h3_client_leave (socket);
	h3_client_leave (&client->exchanges[first + 3]);
	bool done = false;
	while (!done) {
		h3_client_step (client);
		done = true;
		for (size_t i = first; done && (i < client->count); i++) done = client->exchanges[i].ended;
	}

	faults_http3_check (faults, &client->exchanges[first], 4, "text");
	faults_http3_check (faults, &client->exchanges[first + 1], FAULTS_HTTP3_LARGE, faults->large);
	faults_http3_check (faults, &client->exchanges[first + 2], (size_t) FAULTS_HTTP3_PIECE * FAULTS_HTTP3_PIECES, NULL);
	for (size_t i = 4; i < 8; i++) faults_http3_check (faults, &client->exchanges[first + i], 4, "same");

}

static void faults_http3_wait_none (const FaultsHttp3 *faults) {

	for (unsigned int i = 0; faults_http3_active (faults) && (i < FAULTS_HTTP3_WAITS); i++) (void) usleep (FAULTS_HTTP3_WAIT);
	test_check_unsigned_eq (faults_http3_active (faults), 0, "a connection did not end");

}

// the failures start once the client is connected: the handshake has its own sweeps
static bool faults_http3_run (FaultsHttp3 *faults, const FaultsFunction function, const unsigned int passed, const char *place) {

	H3Client *client = h3_client_create (faults->port);

	const unsigned int triggered = faults_triggered (function);
	faults_arm_after (function, false, FAULTS_ANY_SIZE, passed);
	faults_http3_ask (faults, client, place);
	faults_disarm (function);

	h3_client_delete (client);
	faults_http3_wait_none (faults);

	return faults_triggered (function) != triggered;

}

// a run whose failures are of what a connection has from its start
static void faults_http3_opened (FaultsHttp3 *faults) {

	const size_t sizes[] = { sizeof (Http3Session), sizeof (Http3Connection) };
	for (unsigned int i = 0; i < 2; i++) {
		const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);
		faults_arm (FAULTS_FUNCTION_CALLOC, false, sizes[i]);
		H3Client *client = h3_client_begin (faults->port);
		h3_client_wait_end (client);
		h3_client_delete (client);
		faults_disarm (FAULTS_FUNCTION_CALLOC);
		test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, "it was not made");
		faults_http3_wait_none (faults);
	}

}

#pragma endregion

#pragma region tests

// returns what the cerver left alive
static long faults_http3_sweep (FaultsHttp3 *faults, const bool fails) {

	static const FaultsFunction functions[] = { FAULTS_FUNCTION_MALLOC, FAULTS_FUNCTION_CALLOC, FAULTS_FUNCTION_REALLOC };
	static const char *const names[] = { "malloc", "calloc", "realloc" };
	static const char *const places[] = { "loop", "pool" };

	const long alive = faults_alive ();
	h3_client_context_create (faults->certificates, false);
	faults_http3_start (faults);

	for (unsigned int i = 0; i < 6; i++) {
		unsigned int runs = 0;
		if (fails) while ((runs < FAULTS_HTTP3_MAX_RUNS) && faults_http3_run (faults, functions[i / 2], runs, places[i & 1])) runs += 1;
		// as many clients as the ones of the failures, whose memory all goes back
		else for (unsigned int run = 0; run < FAULTS_HTTP3_CLEAN_RUNS; run++) {
			(void) faults_http3_run (faults, functions[i / 2], FAULTS_HTTP3_NEVER, places[i & 1]);
		}
		test_check_true (runs < FAULTS_HTTP3_MAX_RUNS);
		if (fails) (void) printf ("http3 %s: %u runs with a %s that fails\n", places[i & 1], runs, names[i / 2]);
	}
	if (fails) faults_http3_opened (faults);

	// without a failure all of them have their answer
	const unsigned long cut = faults->cut;
	H3Client *client = h3_client_create (faults->port);
	for (unsigned int i = 0; i < 2; i++) faults_http3_ask (faults, client, places[i]);
	h3_client_delete (client);
	test_check_true (faults->cut == cut);
	faults_http3_wait_none (faults);

	faults_http3_stop (faults);
	h3_client_context_delete ();

	return faults_alive () - alive;

}

void faults_tests_http3 (void) {

	if (quic_provider_available ()) {
		(void) printf ("Testing FAULTS of HTTP/3...\n");
		faults_spare_thread (true);

		TestCertificates certificates;
		test_certificates_create (&certificates);
		FaultsHttp3 faults;
		(void) memset (&faults, 0, sizeof (FaultsHttp3));
		faults.certificates = &certificates;
		faults.port = FAULTS_HTTP3_PORT;
		faults.large = (char *) malloc (FAULTS_HTTP3_LARGE);
		test_check_ptr (faults.large);
		for (size_t i = 0; i < FAULTS_HTTP3_LARGE; i++) faults.large[i] = (char) ('a' + ((i * 7) % 26));
		faults_http3 = &faults;

		// the first ones fill what the process keeps
		(void) faults_http3_sweep (&faults, false);
		const long clean = faults_http3_sweep (&faults, false);
		const long swept = faults_http3_sweep (&faults, true);
		(void) printf (
			"http3: %lu whole responses, %lu without memory, %ld allocations left (%ld without a failure)\n",
			faults.whole, faults.cut, swept, clean
		);
		test_check_true (faults.cut > 0);
		test_check (swept <= clean, "a cerver without memory left some of it");

		free (faults.large);
		test_certificates_delete (&certificates);
		faults_spare_thread (false);
	}

}

#pragma endregion
