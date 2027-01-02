#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <netinet/in.h>
#include <sys/socket.h>

#include <openssl/ssl.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>

#include <cerver/events/events.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/gateway/gateway.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/http3/http3.h>
#include <cerver/http/requests/request.h>

#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/threads/thpool.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/types.h"
#include "cerver/http/http3/session.h"

#include "../handler.h"
#include "../test.h"
#include "../tls/tls.h"
#include "client.h"
#include "http3.h"
#include "served.h"

// the microseconds that a client says nothing
#define SERVED_END_PAUSE				100000
#define SERVED_REST_MILLISECONDS		1000
// after the drain of a second, and long before the end of its grace
#define SERVED_LATE_MILLISECONDS		1400
#define SERVED_LINGER_HALF				500
#define SERVED_LINGER_MOST				3000

#define SERVED_THREADS				4
#define SERVED_READERS				6
#define SERVED_READERS_TIMEOUT		(1 << 20)
// a stream that has far more than what is read in a test, and the time that a client reads it slowly
#define SERVED_ENDLESS_PIECES		(1 << 16)
#define SERVED_ENDLESS_SECONDS		6
// the pieces that a handler writes before it stops, less than what a connection keeps, and the microseconds that it does
#define SERVED_LATE_PIECES			180
#define SERVED_LATE_PAUSE			600000
#define SERVED_ENDLESS_PAUSE		50000
#define SERVED_LOOPS				4
#define SERVED_BIG_SIZE				3000017
#define SERVED_WHOLE_SIZE			200000
#define SERVED_WHOLE_REQUESTS		12
#define SERVED_CONTROL_FRAMES		50
#define SERVED_PART_SIZE			3000
#define SERVED_PARTS				3
#define SERVED_LIMIT_STREAMS		7
#define SERVED_IDLE_MILLISECONDS	300
#define SERVED_IDLE_TIMES			4
#define SERVED_WAIT_STEPS			50
#define SERVED_SHARE_REQUESTS		40
#define SERVED_PACE_STEPS			8
#define SERVED_DRAIN_SHORT			1
#define SERVED_DRAIN_SECONDS		5
#define SERVED_STREAM_PIECES		64
#define SERVED_STREAM_PIECE_SIZE	5000
#define SERVED_SLOW_MICROSECONDS	300000
// one that reads half of a small window at a time: around 5 KiB in each send timeout, 16 are progress
#define SERVED_SIP_TIMEOUT			300
#define SERVED_SIP_WINDOW			2048
#define SERVED_SIP_SECONDS			0.06
#define SERVED_TEXT_SIZE			256
#define SERVED_PORT					7600
#define SERVED_UPLOAD_SIZE			700001

static char *served_big = NULL;
static char served_file[] = "/tmp/cerver-http3-XXXXXX";

#pragma region handlers

static void served_text_handler (CerverHttpContext *context) {

	static const char text[] = "hello from cerver";
	(void) cerver_http_response_send_text (context, text, sizeof (text) - 1);

}

static void served_big_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, served_big, SERVED_BIG_SIZE);

}

// one that its stream takes complete
static void served_whole_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, served_big, SERVED_WHOLE_SIZE);

}

static void served_file_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_file (context, served_file);

}

static void served_video_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_video (context, served_file);

}

static void served_slow_handler (CerverHttpContext *context) {

	(void) usleep (SERVED_SLOW_MICROSECONDS);
	served_text_handler (context);

}

// how many bytes the body had, and their sum
static void served_upload_handler (CerverHttpContext *context) {

	const CerverHttpView body = cerver_http_request_body (context);

	unsigned long sum = 0;
	for (size_t i = 0; i < body.length; i++) sum += (unsigned char) body.data[i];

	char text[SERVED_TEXT_SIZE];
	const int size = snprintf (text, sizeof (text), "%zu %lu", body.length, sum);
	(void) cerver_http_response_send_text (context, text, (size_t) size);

}

static void served_stream_handler (CerverHttpContext *context) {

	u8 failed = cerver_http_response_stream_begin (context);
	for (unsigned int i = 0; !failed && (i < SERVED_STREAM_PIECES); i++) {
		failed = cerver_http_response_stream_write (context, served_big + (i * SERVED_STREAM_PIECE_SIZE), SERVED_STREAM_PIECE_SIZE);
	}
	if (!failed) (void) cerver_http_response_stream_end (context);

}

// the handlers of the late route that went on
static unsigned int served_late_resumed = 0;

// more than what any client of the tests reads: it ends when its client leaves
static void served_endless_handler (CerverHttpContext *context) {

	u8 failed = cerver_http_response_stream_begin (context);
	for (unsigned int i = 0; !failed && (i < SERVED_ENDLESS_PIECES); i++) {
		failed = cerver_http_response_stream_write (context, served_big, SERVED_STREAM_PIECE_SIZE);
	}
	if (!failed) (void) cerver_http_response_stream_end (context);

}

// writes less than what a connection keeps, stops for a moment, and goes on: its first wait is after that
static void served_paused_handler (CerverHttpContext *context) {

	u8 failed = cerver_http_response_stream_begin (context);
	for (unsigned int i = 0; !failed && (i < SERVED_ENDLESS_PIECES); i++) {
		if (i == SERVED_LATE_PIECES) {
			(void) usleep (SERVED_LATE_PAUSE);
			(void) __atomic_add_fetch (&served_late_resumed, 1, __ATOMIC_SEQ_CST);
		}

		failed = cerver_http_response_stream_write (context, served_big, SERVED_STREAM_PIECE_SIZE);
	}
	if (!failed) (void) cerver_http_response_stream_end (context);

}

// what a handler sees of the connection: its name and the one of the certificate of its client
static void served_tls_handler (CerverHttpContext *context) {

	const TlsCertificate *certificate = cerver_http_context_client_certificate (context);
	const char *name = cerver_http_context_server_name (context);

	char text[SERVED_TEXT_SIZE];
	const int size = snprintf (
		text, sizeof (text), "%d %s %s", (int) cerver_http_context_is_secure (context),
		name ? name : "-", certificate ? "certificate" : "-"
	);
	(void) cerver_http_response_send_text (context, text, (size_t) size);

}

// a browser asks for the others from here, and tells in its title how each one came
static void served_page_handler (CerverHttpContext *context) {

	static const char page[] =
		"<!DOCTYPE html><html><head><title>waits</title></head><body><script>\n"
		"const get = async (path, options) => (await (await fetch (path, options)).arrayBuffer ()).byteLength;\n"
		"const run = async () => {\n"
		"	const sizes = [await get ('/h3/text')];\n"
		"	for (const group of ['h3', 'pool']) for (const name of ['big', 'file', 'stream']) sizes.push (await get (`/${group}/${name}`));\n"
		"	const body = new Uint8Array (1000003).fill (7);\n"
		"	const upload = await (await fetch ('/pool/upload', { method: 'POST', body })).text ();\n"
		"	const many = await Promise.all (Array.from ({ length: 100 }, (none, i) => get (`/pool/text?n=${i}`)));\n"
		"	const entries = performance.getEntriesByType ('resource').concat (performance.getEntriesByType ('navigation'));\n"
		"	const protocols = {};\n"
		"	for (const entry of entries) protocols[entry.nextHopProtocol] = (protocols[entry.nextHopProtocol] || 0) + 1;\n"
		"	return JSON.stringify ({ sizes, upload, many: many.filter ((size) => size === 17).length, protocols });\n"
		"};\n"
		"run ().then ((text) => { document.title = text; }, (error) => { document.title = `failed: ${error}`; });\n"
		"</script></body></html>\n";

	(void) cerver_http_response_send_content (context, HTTP_CONTENT_TYPE_HTML, page, sizeof (page) - 1);

}

// the place that the endpoint gives to its response before the ones of the others
static void served_priority_handler (CerverHttpContext *context) {

	const QuicStream *stream = context->connection->http3_request->stream->quic;

	char text[SERVED_TEXT_SIZE];
	const int size = snprintf (text, sizeof (text), "%u %d", (unsigned int) stream->urgency, (int) stream->whole);
	(void) cerver_http_response_send_text (context, text, (size_t) size);

}

// the requests that are in a gate, and the ones that can leave it; atomic
static unsigned int served_waiting = 0;
static bool served_open = false;
// whether the last one that left still had the certificate of its client
static bool served_certified = false;

static void served_gate_handler (CerverHttpContext *context) {

	const TlsCertificate *certificate = cerver_http_context_client_certificate (context);
	const bool shown = certificate && (certificate->not_after > 0);

	(void) __atomic_add_fetch (&served_waiting, 1, __ATOMIC_SEQ_CST);
	while (!__atomic_load_n (&served_open, __ATOMIC_SEQ_CST)) (void) usleep (1000);

	// it is read again: the one of a client that left was not released
	const bool certified = shown && (certificate->not_after > 0);
	__atomic_store_n (&served_certified, certified, __ATOMIC_SEQ_CST);
	(void) __atomic_sub_fetch (&served_waiting, 1, __ATOMIC_SEQ_CST);

	(void) cerver_http_response_send_text (context, certified ? "yes" : "no", certified ? 3 : 2);

}

// the memory of the bodies of its connection, and the requests that wait because of it: its loop runs it
static void served_memory_handler (CerverHttpContext *context) {

	const Http3Session *session = context->connection->http3_request->session;

	unsigned int held = 0;
	for (const Http3Request *request = session->requests; request; request = request->next) held += request->held;

	char text[SERVED_TEXT_SIZE];
	const int size = snprintf (text, sizeof (text), "%lu %u", (unsigned long) session->buffered, held);
	(void) cerver_http_response_send_text (context, text, (size_t) size);

}

// from now on the certificate of its client is one that expired
static void served_expire_handler (CerverHttpContext *context) {

	TlsCertificate *certificate = (TlsCertificate *) cerver_http_context_client_certificate (context);
	certificate->not_after = 1;
	(void) cerver_http_response_send_text (context, "expired", 7);

}

// a file that is shorter after its response started
static char served_short[] = "/tmp/http3-short-XXXXXX";

static void served_short_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_file (context, served_short);

}

static CerverHttpContext *served_deferred = NULL;

static void served_deferred_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);
	__atomic_store_n (&served_deferred, context, __ATOMIC_SEQ_CST);

}

static void served_route (CerverHttpGroup *group, const char *path, const CerverHttpHandler handler) {

	test_check_ptr (cerver_http_group_get (group, path, handler));

}

static void served_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "h3");
	test_check_ptr (group);
	served_route (group, "text", served_text_handler);
	served_route (group, "big", served_big_handler);
	served_route (group, "whole", served_whole_handler);
	served_route (group, "file", served_file_handler);
	served_route (group, "stream", served_stream_handler);
	served_route (group, "tls", served_tls_handler);
	served_route (group, "deferred", served_deferred_handler);
	served_route (group, "memory", served_memory_handler);
	served_route (group, "short", served_short_handler);
	served_route (group, "page", served_page_handler);
	served_route (group, "default", served_priority_handler);
	CerverHttpEndpoint *first = cerver_http_group_get (group, "first", served_priority_handler);
	test_check_ptr (first);
	cerver_http_endpoint_set_priority (first, 1, false);
	test_check_ptr (cerver_http_group_post (group, "upload", served_upload_handler));

	CerverHttpGroup *pool = cerver_http_group_create (http_cerver, "pool");
	test_check_ptr (pool);
	served_route (pool, "text", served_text_handler);
	served_route (pool, "big", served_big_handler);
	served_route (pool, "file", served_file_handler);
	served_route (pool, "video", served_video_handler);
	served_route (pool, "stream", served_stream_handler);
	served_route (pool, "slow", served_slow_handler);
	served_route (pool, "gate", served_gate_handler);
	served_route (pool, "endless", served_endless_handler);
	served_route (pool, "late", served_paused_handler);
	CerverHttpEndpoint *urgent = cerver_http_group_get (pool, "urgent", served_endless_handler);
	test_check_ptr (urgent);
	cerver_http_endpoint_set_priority (urgent, 1, false);
	test_check_ptr (cerver_http_group_post (pool, "upload", served_upload_handler));
	cerver_http_group_set_pool (pool, HTTP_POOL_DEFAULT_NAME);

}

#pragma endregion

#pragma region cerver

static void served_data (void) {

	served_big = (char *) malloc (SERVED_BIG_SIZE);
	test_check_ptr (served_big);
	for (size_t i = 0; i < SERVED_BIG_SIZE; i++) served_big[i] = (char) ('a' + (((i * 7) + (i >> 8)) % 26));

	const int fd = mkstemp (served_file);
	test_check_true (fd > -1);
	test_check_true (write (fd, served_big, SERVED_BIG_SIZE) == SERVED_BIG_SIZE);
	(void) close (fd);

}

static void served_data_end (void) {

	(void) unlink (served_file);
	free (served_big);

}

static Cerver *served_create (const TestCertificates *certificates, const u16 port, const ServedOptions *options) {

	Cerver *cerver = cerver_create_web ("http3-cerver", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, SERVED_THREADS);
	cerver_set_io_threads (cerver, options->loops ? options->loops : SERVED_LOOPS);
	cerver_set_drain_timeout (cerver, options->drain ? options->drain : SERVED_DRAIN_SECONDS);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, options->chain ? options->chain : certificates->server_chain,
		options->key ? options->key : certificates->server_key), 0, NULL
	);
	if (options->client_verify) {
		test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
		tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_OPTIONAL);
	}
	if (options->clear) tls_settings_delete (settings);
	else test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);
	if (options->second) test_check_unsigned_eq (cerver_listener_add (cerver, NULL, port + 1, NULL), 0, NULL);
	if (options->max_connections) cerver_set_max_connections (cerver, options->max_connections);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);
	test_check_unsigned_eq (cerver_http_set_http3 (http_cerver, true), 0, NULL);
	if (options->settings) test_check_unsigned_eq (cerver_http_set_http3_settings (http_cerver, options->settings), 0, NULL);
	if (options->send_timeout) cerver_http_set_send_timeout_milliseconds (http_cerver, options->send_timeout);
	if (options->headers_timeout) cerver_http_set_headers_timeout_milliseconds (http_cerver, options->headers_timeout);
	// without its setter: nobody chose it
	if (options->default_send_timeout) cerver->send_timeout = options->default_send_timeout;
	cerver_http_set_not_found_handler (http_cerver);
	served_routes (http_cerver);
	if (options->routes) options->routes (http_cerver);

	return cerver;

}

static void *served_thread (void *cerver_ptr) {

	test_check_start (cerver_start ((Cerver *) cerver_ptr));

	return NULL;

}

// serves the clients of others until a signal comes
void http3_test_serve (const TestCertificates *certificates, const char *port) {

	sigset_t signals;
	(void) sigemptyset (&signals);
	(void) sigaddset (&signals, SIGTERM);
	(void) sigaddset (&signals, SIGINT);
	(void) pthread_sigmask (SIG_BLOCK, &signals, NULL);

	served_data ();

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.routes = http3_tunnel_routes;
	Cerver *cerver = served_create (certificates, (u16) atoi (port), &options);
	CerverHttp *http_cerver = cerver_http_get (cerver);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, served_thread, cerver), 0, NULL);

	(void) printf ("serving %s\n", certificates->authority);
	(void) fflush (stdout);

	int received = 0;
	(void) sigwait (&signals, &received);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	(void) pthread_join (thread, NULL);

	Http3Stats stats;
	test_check_unsigned_eq (cerver_http_get_http3_stats (http_cerver, &stats), 0, NULL);
	(void) printf (
		"%lu connections (%lu open), %lu requests, %lu refused, %lu reset, %lu errors, %lu abuses, %lu late\n",
		(unsigned long) stats.n_connections, (unsigned long) stats.n_active_connections, (unsigned long) stats.n_streams,
		(unsigned long) stats.n_refused_streams, (unsigned long) stats.n_reset_streams,
		(unsigned long) stats.n_connection_errors, (unsigned long) stats.n_abuse_connections,
		(unsigned long) stats.n_timeout_streams
	);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	served_data_end ();

}

#pragma endregion

#pragma region tests

static const TestCertificates *served_certificates = NULL;
static u16 served_port = SERVED_PORT;

static bool served_listener_second (const Http3Server *server) {

	const Http3Listener *listener = __atomic_load_n (&server->listeners, __ATOMIC_ACQUIRE);

	return listener && listener->next;

}

void served_start (ServedTest *test, const ServedOptions *options) {

	static const ServedOptions none = { false, false, false, 0, 0, 0, false, 0, 0, NULL, NULL, NULL, NULL, 0 };

	__atomic_store_n (&served_open, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&served_deferred, NULL, __ATOMIC_SEQ_CST);

	test->port = served_port;
	served_port += (options && options->second) ? 2 : 1;
	test->cerver = served_create (served_certificates, test->port, options ? options : &none);
	test->http_cerver = cerver_http_get (test->cerver);
	test_check_int_eq (pthread_create (&test->thread, NULL, served_thread, test->cerver), 0, NULL);

	const Http3Server *server = ((const HttpCerver *) test->http_cerver)->http3;
	const bool without = options && options->without;
	served_until (without || __atomic_load_n (&server->listeners, __ATOMIC_ACQUIRE), "the cerver did not start HTTP/3");
	if (options && options->second) served_until (served_listener_second (server), "the second listener did not start HTTP/3");

}

void served_stats (const ServedTest *test, Http3Stats *stats) {

	test_check_unsigned_eq (cerver_http_get_http3_stats (test->http_cerver, stats), 0, NULL);

}

u64 served_active (const ServedTest *test) {

	Http3Stats stats;
	served_stats (test, &stats);

	return stats.n_active_connections;

}

void served_join (ServedTest *test) {

	(void) pthread_join (test->thread, NULL);
	test_check_unsigned_eq (cerver_teardown (test->cerver), 0, NULL);

}

void served_stop (ServedTest *test) {

	test_check_unsigned_eq (cerver_shutdown (test->cerver), 0, NULL);
	served_join (test);

}

static void served_check (const H3Exchange *exchange, const unsigned int status, const char *body, const size_t length) {

	test_check_false (exchange->cancelled);
	test_check_unsigned_eq (exchange->status, status, NULL);
	test_check_unsigned_eq (exchange->length, length, NULL);
	if (length) test_check_true (!memcmp (exchange->received, body, length));

}

static void served_check_text (const H3Exchange *exchange, const char *text) {

	served_check (exchange, 200, text, strlen (text));

}

static H3Exchange *served_get (H3Client *client, const char *path) {

	return h3_client_ask (client, "GET", path, NULL, 0, -1);

}

static void test_served_settings (void) {

	Http3Settings settings;
	cerver_http_http3_settings_init (NULL);
	cerver_http_http3_settings_init (&settings);

	test_check_unsigned_eq (cerver_http_set_http3 (NULL, true), 1, NULL);
	test_check_false (cerver_http_get_http3 (NULL));
	test_check_null_ptr (cerver_http_get_http3_settings (NULL));

	Cerver *cerver = cerver_create_web ("http3-settings", served_port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);
	CerverHttp *http_cerver = cerver_http_get (cerver);

	Http3Stats stats;
	test_check_false (cerver_http_get_http3 (http_cerver));
	test_check_unsigned_eq (cerver_http_set_http3_settings (http_cerver, &settings), 1, "it does not serve it");
	test_check_unsigned_eq (cerver_http_get_http3_stats (http_cerver, &stats), 0, NULL);
	test_check_unsigned_eq (cerver_http_get_http3_stats (http_cerver, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_get_http3_stats (NULL, &stats), 1, NULL);

	test_check_unsigned_eq (cerver_http_set_http3 (http_cerver, true), 0, NULL);
	test_check_unsigned_eq (cerver_http_set_http3 (http_cerver, true), 0, NULL);
	test_check_true (cerver_http_get_http3 (http_cerver));
	test_check_true (cerver_http_get_http3_settings (http_cerver)->alt_svc);

	for (unsigned int i = 0; i < 9; i++) {
		cerver_http_http3_settings_init (&settings);
		switch (i) {
			case 0: settings.max_concurrent_streams = 0; break;
			case 1: settings.stream_window = 0; break;
			case 2: settings.connection_window = settings.stream_window - 1; break;
			case 3: settings.connection_window = HTTP3_MAX_WINDOW + 1; break;
			case 4: settings.abuse_window = 0; break;
			case 5: settings.pool_share = 0; break;
			case 6: settings.pool_share = HTTP3_MAX_POOL_SHARE + 1; break;
			default: break;
		}
		test_check_unsigned_eq (cerver_http_set_http3_settings (http_cerver, (i < 8) ? &settings : NULL), (i == 7) ? 0 : 1, NULL);
	}

	test_check_unsigned_eq (cerver_http_set_http3 (http_cerver, false), 0, NULL);
	test_check_false (cerver_http_get_http3 (http_cerver));
	test_check_unsigned_eq (cerver_http_set_http3 (http_cerver, true), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static void test_served_responses (void) {

	static const char *const places[] = { "h3", "pool" };

	ServedTest test;
	served_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);

	for (size_t i = 0; i < 2; i++) {
		char paths[4][64];
		static const char *const names[] = { "text", "big", "file", "stream" };
		for (size_t j = 0; j < 4; j++) (void) snprintf (paths[j], sizeof (paths[j]), "/%s/%s", places[i], names[j]);

		H3Exchange *text = served_get (client, paths[0]);
		H3Exchange *big = served_get (client, paths[1]);
		H3Exchange *file = served_get (client, paths[2]);
		H3Exchange *stream = served_get (client, paths[3]);
		H3Exchange *head = h3_client_ask (client, "HEAD", paths[2], NULL, 0, -1);
		h3_client_wait (client);

		served_check_text (text, "hello from cerver");
		served_check (big, 200, served_big, SERVED_BIG_SIZE);
		served_check (file, 200, served_big, SERVED_BIG_SIZE);
		served_check (stream, 200, served_big, (size_t) SERVED_STREAM_PIECES * SERVED_STREAM_PIECE_SIZE);
		served_check (head, 200, NULL, 0);
		test_check_str_eq (text->alt_svc, "", "a client of HTTP/3 is told where it is");
	}

	H3Exchange *nothing = served_get (client, "/nothing");
	H3Exchange *method = h3_client_ask (client, "BREW", "/h3/text", NULL, 0, -1);
	H3Exchange *tls = served_get (client, "/h3/tls");
	h3_client_wait (client);
	test_check_unsigned_eq (nothing->status, 404, NULL);
	test_check_unsigned_eq (method->status, 501, NULL);
	served_check_text (tls, "1 localhost -");

	// also the ones that are written by parts were whole
	test_check_unsigned_eq (__atomic_load_n (&((const HttpCerver *) test.http_cerver)->n_failed_responses, __ATOMIC_SEQ_CST), 0, NULL);

	h3_client_delete (client);
	served_until (!served_active (&test), "the connection is still there");
	served_stop (&test);

}

static void test_served_uploads (void) {

	static const size_t sizes[] = { 0, 1, 16384, SERVED_UPLOAD_SIZE };

	ServedTest test;
	served_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);

	for (size_t i = 0; i < 16; i++) {
		const size_t size = sizes[i / 4];
		H3Exchange *exchange = h3_client_ask (
			client, "POST", (i & 1) ? "/pool/upload" : "/h3/upload", served_big, size, (i & 2) ? (long) size : -1
		);
		h3_client_wait (client);

		unsigned long sum = 0;
		for (size_t j = 0; j < size; j++) sum += (unsigned char) served_big[j];
		char text[SERVED_TEXT_SIZE];
		(void) snprintf (text, sizeof (text), "%zu %lu", size, sum);
		served_check_text (exchange, text);
	}

	// one that says more than what it sends, and one that goes to a route that does not take it
	H3Exchange *longer = h3_client_ask (client, "POST", "/h3/upload", served_big, 10, 11);
	H3Exchange *early = h3_client_ask (client, "POST", "/nothing", served_big, SERVED_UPLOAD_SIZE, SERVED_UPLOAD_SIZE);
	h3_client_wait (client);
	test_check_true (longer->cancelled);
	test_check_unsigned_eq (longer->error, HTTP3_ERROR_MESSAGE_ERROR, NULL);
	test_check_unsigned_eq (early->status, 404, NULL);

	h3_client_delete (client);
	served_stop (&test);

}

// the memory of a connection has a limit, and all of its uploads end
static void test_served_buffered (void) {

	Http3Settings settings;
	cerver_http_http3_settings_init (&settings);
	settings.max_buffered_size = SERVED_UPLOAD_SIZE + 1000;
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.settings = &settings;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	for (size_t i = 0; i < 12; i++) (void) h3_client_ask (client, "POST", "/pool/upload", served_big, SERVED_UPLOAD_SIZE, -1);
	h3_client_wait (client);
	for (size_t i = 0; i < 12; i++) test_check_unsigned_eq (client->exchanges[i].status, 200, NULL);

	H3Exchange *large = h3_client_ask (client, "POST", "/h3/upload", served_big, SERVED_BIG_SIZE, SERVED_BIG_SIZE);
	h3_client_wait (client);
	test_check_unsigned_eq (large->status, 413, NULL);

	h3_client_delete (client);
	served_stop (&test);

}

static void served_steps (H3Client *client, const unsigned int count) {

	for (unsigned int i = 0; i < count; i++) {
		(void) usleep (1000);
		h3_client_step (client);
	}

}

static void served_memory (H3Client *client, unsigned long *buffered, unsigned int *held) {

	H3Exchange *exchange = served_get (client, "/h3/memory");
	while (!exchange->ended) h3_client_step (client);

	char text[SERVED_TEXT_SIZE] = { 0 };
	test_check_true (exchange->length < sizeof (text));
	(void) memcpy (text, exchange->received, exchange->length);
	test_check_int_eq (sscanf (text, "%lu %u", buffered, held), 2, NULL);

}

static void served_idle_routes (CerverHttp *http_cerver) {

	cerver_http_set_idle_timeout_milliseconds (http_cerver, test_milliseconds (SERVED_IDLE_MILLISECONDS));

}

// over the limit of memory only the oldest body goes on, the others are not late meanwhile, and what they had goes back
static void test_served_held (void) {

	Http3Settings settings;
	cerver_http_http3_settings_init (&settings);
	settings.max_buffered_size = SERVED_PART_SIZE + (SERVED_PART_SIZE / 2);
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.settings = &settings;
	options.routes = served_idle_routes;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	H3Exchange *exchanges[SERVED_PARTS];
	unsigned long buffered = 0;
	unsigned int held = 0;
	for (size_t i = 0; i < SERVED_PARTS; i++) {
		exchanges[i] = h3_client_ask (client, "POST", "/h3/upload", served_big, SERVED_PART_SIZE, -1);
		exchanges[i]->keeps = true;
		served_memory (client, &buffered, &held);
	}
	while (!held) served_memory (client, &buffered, &held);
	test_check_true (buffered >= settings.max_buffered_size);

	// the oldest one is slow, but it moves
	for (unsigned int i = 0; i < 10; i++) {
		h3_client_say (client, exchanges[0], "a", 1);
		for (unsigned int j = 0; j < (SERVED_IDLE_MILLISECONDS / 5); j += 5) {
			(void) usleep (test_milliseconds (5) * 1000);
			h3_client_step (client);
		}
	}

	for (size_t i = 0; i < SERVED_PARTS; i++) {
		exchanges[i]->keeps = false;
		test_check_true (exchanges[i]->ended || !quic_stream_write (exchanges[i]->stream, NULL, 0, true));
	}
	h3_client_wait (client);
	for (size_t i = 0; i < SERVED_PARTS; i++) test_check_unsigned_eq (exchanges[i]->status, 200, NULL);

	served_memory (client, &buffered, &held);
	test_check_unsigned_eq (held, 0, NULL);
	test_check_true (buffered < SERVED_PART_SIZE);

	h3_client_delete (client);
	served_stop (&test);

}

// what a client is told of the limits, and one that says nothing leaves by itself
static void served_quiet_routes (CerverHttp *http_cerver) {

	cerver_http_set_keep_alive_timeout_milliseconds (http_cerver, test_milliseconds (SERVED_IDLE_MILLISECONDS));

}

// it says nothing for much longer than the time of a connection that is idle
static void served_late_handler (CerverHttpContext *context) {

	(void) usleep (test_milliseconds (SERVED_IDLE_MILLISECONDS) * 1000 * SERVED_IDLE_TIMES);
	served_text_handler (context);

}

// the same between two pieces of a stream
static void served_silent_handler (CerverHttpContext *context) {

	u8 failed = cerver_http_response_stream_begin (context) || cerver_http_response_stream_write (context, "one ", 4);
	(void) usleep (test_milliseconds (SERVED_IDLE_MILLISECONDS) * 1000 * SERVED_IDLE_TIMES);
	failed = failed || cerver_http_response_stream_write (context, "two", 3);
	if (!failed) (void) cerver_http_response_stream_end (context);

}

static void served_late_routes (CerverHttp *http_cerver) {

	served_quiet_routes (http_cerver);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "quiet");
	test_check_ptr (group);
	served_route (group, "late", served_late_handler);
	served_route (group, "silent", served_silent_handler);
	cerver_http_group_set_pool (group, HTTP_POOL_DEFAULT_NAME);

}

// a connection is not idle while a request waits for its response, also when nobody says anything
static void test_served_late_route (void) {

	static const char *const paths[] = { "/quiet/late", "/quiet/silent" };
	static const char *const texts[] = { "hello from cerver", "one two" };

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.routes = served_late_routes;

	ServedTest test;
	served_start (&test, &options);

	for (size_t i = 0; i < 2; i++) {
		H3Client *client = h3_client_create (test.port);
		const H3Exchange *exchange = served_get (client, paths[i]);
		h3_client_wait (client);
		served_check_text (exchange, texts[i]);

		// without requests it leaves as always
		served_until (!served_active (&test), "an idle connection is still there");
		h3_client_delete (client);
	}

	served_stop (&test);

}

// the value of a setting of a server, 0 without it
u64 served_setting (const H3Client *client, const u64 id) {

	u64 found = 0;

	QuicReader reader;
	quic_reader_init (&reader, client->settings, client->settings_length);
	u64 name = 0;
	u64 value = 0;
	while (!quic_varint_read (&reader, &name) && !quic_varint_read (&reader, &value)) {
		if (name == id) found = value;
	}

	return found;

}

static void test_served_parameters (void) {

	Http3Settings settings;
	cerver_http_http3_settings_init (&settings);
	settings.max_concurrent_streams = SERVED_LIMIT_STREAMS;
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.settings = &settings;
	options.routes = served_quiet_routes;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);
	test_check_true (client->connection->peer_parameters.streams_bidi == SERVED_LIMIT_STREAMS);
	test_check_true (client->connection->peer_parameters.idle_timeout == test_milliseconds (SERVED_IDLE_MILLISECONDS));

	while (!client->settings_length || client->skip) h3_client_step (client);
	TlsStats tls;
	test_check_unsigned_eq (cerver_tls_get_stats (test.cerver, &tls), 0, NULL);
	test_check_unsigned_eq (tls.handshakes, 1, NULL);

	// it does not even answer
	served_until (served_active (&test) == 1, "the connection is not there");
	served_until (!served_active (&test), "an idle connection is still there");

	h3_client_delete (client);
	served_stop (&test);

}

static void served_fields_routes (CerverHttp *http_cerver) {

	cerver_http_set_max_headers (http_cerver, 8);
	cerver_http_set_max_header_size (http_cerver, 2048);
	cerver_http_set_max_url_size (http_cerver, 64);

}

// the limits of the fields of a request are the ones of its cerver
static void test_served_fields (void) {

	static const struct { size_t extra; size_t size; unsigned int status; } cases[] = {
		{ 4, 16, 200 }, { 20, 16, 431 }, { 4, 200, 200 }, { 4, 900, 431 }
	};

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.routes = served_fields_routes;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);
	for (size_t i = 0; i < (sizeof (cases) / sizeof (cases[0])); i++) {
		client->extra = cases[i].extra;
		client->extra_size = cases[i].size;
		const H3Exchange *exchange = served_get (client, "/h3/text");
		h3_client_wait (client);
		test_check_unsigned_eq (exchange->status, cases[i].status, NULL);
	}

	client->extra = 0;
	const H3Exchange *target = served_get (client, "/h3/text?a-target-that-is-longer-than-what-its-cerver-takes-in-a-request");
	h3_client_wait (client);
	test_check_unsigned_eq (target->status, 414, NULL);

	h3_client_delete (client);
	served_stop (&test);

}

static CerverHttpContext *served_verdict = NULL;

static unsigned int served_verdict_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_authentication_defer (context), 0, NULL);
	__atomic_store_n (&served_verdict, context, __ATOMIC_SEQ_CST);

	return 0;

}

static void served_verdict_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "verdict");
	test_check_ptr (group);
	CerverHttpEndpoint *endpoint = cerver_http_group_post (group, "upload", served_upload_handler);
	test_check_ptr (endpoint);
	cerver_http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (endpoint, served_verdict_handler);

}

// the end of a request that comes while its authentication is decided is not lost
static void test_served_verdict (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.routes = served_verdict_routes;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);
	H3Exchange *exchange = h3_client_ask (client, "POST", "/verdict/upload", served_big, 1, -1);
	exchange->keeps = true;
	exchange->body_left = 0;
	while (!__atomic_load_n (&served_verdict, __ATOMIC_SEQ_CST)) h3_client_step (client);

	// its byte and its end come before the verdict
	exchange->body_left = 1;
	exchange->keeps = false;
	served_steps (client, SERVED_WAIT_STEPS);
	CerverHttpContext *context = __atomic_exchange_n (&served_verdict, NULL, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (cerver_http_context_authentication_complete (context, true), 0, NULL);
	h3_client_wait (client);
	test_check_unsigned_eq (exchange->status, 200, NULL);

	// one without a body, whose end comes alone
	exchange = h3_client_ask (client, "POST", "/verdict/upload", NULL, 0, -2);
	while (!__atomic_load_n (&served_verdict, __ATOMIC_SEQ_CST)) h3_client_step (client);
	(void) quic_stream_write (exchange->stream, NULL, 0, true);
	served_steps (client, SERVED_WAIT_STEPS);
	context = __atomic_exchange_n (&served_verdict, NULL, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (cerver_http_context_authentication_complete (context, true), 0, NULL);
	h3_client_wait (client);
	test_check_unsigned_eq (exchange->status, 200, NULL);

	h3_client_delete (client);
	served_stop (&test);

}

// a client that has many requests in a pool leaves a part of it for the other ones
static void test_served_share (void) {

	// the two of them in the same loop
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.loops = 1;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);
	H3Client *other = h3_client_create (test.port);

	for (size_t i = 0; i < SERVED_SHARE_REQUESTS; i++) (void) served_get (client, "/pool/slow");
	Http3Stats stats;
	(void) memset (&stats, 0, sizeof (Http3Stats));
	while (stats.n_streams < SERVED_SHARE_REQUESTS) {
		h3_client_step (client);
		served_stats (&test, &stats);
	}

	const H3Exchange *one = served_get (other, "/pool/slow");
	while (!one->ended) {
		h3_client_step (client);
		h3_client_step (other);
	}
	size_t ended = 0;
	for (size_t i = 0; i < client->count; i++) ended += client->exchanges[i].ended;
	test_check_true (ended < (SERVED_SHARE_REQUESTS / 2));

	h3_client_wait (client);
	h3_client_delete (client);
	h3_client_delete (other);
	served_stop (&test);

}

// a file that ends before what its response said can not complete it
static void test_served_short (void) {

	const int fd = mkstemp (served_short);
	test_check_true (fd > -1);
	test_check_true (write (fd, served_big, SERVED_BIG_SIZE) == SERVED_BIG_SIZE);

	ServedTest test;
	served_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);
	client->stopped = true;
	const H3Exchange *exchange = served_get (client, "/h3/short");

	Http3Stats stats;
	(void) memset (&stats, 0, sizeof (Http3Stats));
	while (!stats.n_streams) {
		h3_client_step (client);
		served_stats (&test, &stats);
	}
	test_check_int_eq (ftruncate (fd, SERVED_BIG_SIZE / 2), 0, NULL);
	(void) close (fd);

	client->stopped = false;
	h3_client_wait (client);
	test_check_true (exchange->cancelled);
	test_check_true (exchange->length < SERVED_BIG_SIZE);

	h3_client_delete (client);
	served_stop (&test);
	(void) unlink (served_short);

}

static void test_served_many (void) {

	static const char *const paths[] = { "/pool/slow", "/h3/text", "/pool/text", "/h3/stream" };

	ServedTest test;
	served_start (&test, NULL);

	H3Client *clients[4];
	for (size_t i = 0; i < 4; i++) clients[i] = h3_client_create (test.port);
	for (size_t i = 0; i < 4; i++) for (size_t j = 0; j < 40; j++) (void) served_get (clients[i], paths[j % 4]);
	for (size_t i = 0; i < 4; i++) {
		h3_client_wait (clients[i]);
		for (size_t j = 0; j < 40; j++) {
			test_check_unsigned_eq (clients[i]->exchanges[j].status, 200, NULL);
			test_check_false (clients[i]->exchanges[j].cancelled);
		}
	}
	for (size_t i = 0; i < 4; i++) h3_client_delete (clients[i]);

	Http3Stats stats;
	served_stats (&test, &stats);
	test_check_unsigned_eq (stats.n_connections, 4, NULL);
	test_check_unsigned_eq (stats.n_streams, 160, NULL);
	test_check_unsigned_eq (stats.n_connection_errors, 0, NULL);

	served_stop (&test);

}

static void test_served_deferred (void) {

	ServedTest test;
	served_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);

	for (unsigned int i = 0; i < 2; i++) {
		H3Exchange *exchange = served_get (client, "/h3/deferred");
		while (!__atomic_load_n (&served_deferred, __ATOMIC_SEQ_CST)) h3_client_step (client);
		CerverHttpContext *context = __atomic_exchange_n (&served_deferred, NULL, __ATOMIC_SEQ_CST);

		// the second one leaves before it is completed
		if (i) {
			h3_client_leave (exchange);
			while (!cerver_http_context_client_is_gone (context)) h3_client_step (client);
		}

		(void) cerver_http_response_send_text (context, "later", 5);
		test_check_unsigned_eq (cerver_http_context_complete (context), i, NULL);
		h3_client_wait (client);
		if (!i) served_check_text (exchange, "later");
	}

	h3_client_delete (client);
	served_stop (&test);

}

// the priority of an endpoint is the one of its responses, the others have the default one and take turns
static void test_served_priority (void) {

	ServedTest test;
	served_start (&test, NULL);

	H3Client *client = h3_client_create (test.port);
	const H3Exchange *none = served_get (client, "/h3/default");
	const H3Exchange *first = served_get (client, "/h3/first");
	h3_client_wait (client);
	served_check_text (none, "4 0");
	served_check_text (first, "2 1");

	h3_client_delete (client);
	served_stop (&test);

}

// clients that go while their requests are in every place
static void test_served_leaves (void) {

	static const char *const paths[] = { "/pool/gate", "/pool/big", "/h3/file", "/pool/stream", "/h3/big" };

	ServedTest test;
	served_start (&test, NULL);

	H3Client *client = h3_client_create (test.port);
	for (size_t i = 0; i < 20; i++) (void) served_get (client, paths[i % 5]);
	for (unsigned int i = 0; i < 4; i++) h3_client_step (client);
	for (size_t i = 0; i < 20; i++) h3_client_leave (&client->exchanges[i]);
	__atomic_store_n (&served_open, true, __ATOMIC_SEQ_CST);

	H3Exchange *after = served_get (client, "/h3/text");
	h3_client_wait (client);
	served_check_text (after, "hello from cerver");

	// the whole connection, with requests in the pool and that wait for it
	__atomic_store_n (&served_open, false, __ATOMIC_SEQ_CST);
	for (size_t i = 0; i < 20; i++) (void) served_get (client, paths[i % 5]);
	while (__atomic_load_n (&served_waiting, __ATOMIC_SEQ_CST) < 2) h3_client_step (client);
	h3_client_delete (client);
	__atomic_store_n (&served_open, true, __ATOMIC_SEQ_CST);
	served_until (!served_active (&test), "the connection is still there");

	served_stop (&test);

}

// the certificate of a client that left is still the one of its request
static void test_served_certificate (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.client_verify = true;

	ServedTest test;
	served_start (&test, &options);

	h3_client_context_delete ();
	h3_client_context_create (served_certificates, true);

	H3Client *client = h3_client_create (test.port);
	H3Exchange *tls = served_get (client, "/h3/tls");
	h3_client_wait (client);
	served_check_text (tls, "1 localhost certificate");

	(void) served_get (client, "/pool/gate");
	while (!__atomic_load_n (&served_waiting, __ATOMIC_SEQ_CST)) h3_client_step (client);
	h3_client_delete (client);
	(void) usleep (SERVED_WAIT_MILLISECONDS * 5000);
	__atomic_store_n (&served_open, true, __ATOMIC_SEQ_CST);
	served_until (!served_active (&test), "the connection is still there");
	test_check_true (__atomic_load_n (&served_certified, __ATOMIC_SEQ_CST));

	h3_client_context_delete ();
	h3_client_context_create (served_certificates, false);

	served_stop (&test);

}

static void served_named_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "named");
	test_check_ptr (group);
	served_route (group, "expire", served_expire_handler);
	CerverHttpEndpoint *endpoint = cerver_http_group_get (group, "text", served_text_handler);
	test_check_ptr (endpoint);
	cerver_http_endpoint_set_client_certificate (endpoint, HTTP_CLIENT_CERTIFICATE_REQUIRED);

}

// a client whose certificate expired needs another connection to show another one
static void test_served_expired (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.client_verify = true;
	options.routes = served_named_routes;

	ServedTest test;
	served_start (&test, &options);
	h3_client_context_delete ();
	h3_client_context_create (served_certificates, true);

	H3Client *client = h3_client_create (test.port);
	H3Exchange *before = served_get (client, "/named/text");
	h3_client_wait (client);
	served_check_text (before, "hello from cerver");

	(void) served_get (client, "/named/expire");
	h3_client_wait (client);
	const H3Exchange *after = served_get (client, "/named/text");
	h3_client_wait (client);
	test_check_unsigned_eq (after->status, 403, NULL);
	h3_client_wait_end (client);
	test_check_true (client->goaway);
	test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_NO_ERROR, NULL);
	h3_client_delete (client);

	h3_client_context_delete ();
	h3_client_context_create (served_certificates, false);
	served_stop (&test);

}

// the requests that were left long ago are not counted
static void test_served_abuse_window (void) {

	Http3Settings settings;
	cerver_http_http3_settings_init (&settings);
	settings.max_resets = 30;
	settings.abuse_window = 1;
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.settings = &settings;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	for (unsigned int round = 0; round < 3; round++) {
		for (size_t i = 0; i < 20; i++) {
			H3Exchange *exchange = served_get (client, "/pool/slow");
			h3_client_step (client);
			h3_client_leave (exchange);
			h3_client_step (client);
		}
		for (unsigned int i = 0; i < 120; i++) {
			(void) usleep (10000);
			h3_client_step (client);
		}
	}
	test_check_true (quic_connection_is_open (client->connection));

	Http3Stats stats;
	served_stats (&test, &stats);
	test_check_unsigned_eq (stats.n_abuse_connections, 0, NULL);
	test_check_unsigned_eq (stats.n_reset_streams, 60, NULL);

	h3_client_delete (client);
	served_stop (&test);

}

static void test_served_abuse (void) {

	Http3Settings settings;
	cerver_http_http3_settings_init (&settings);
	settings.max_resets = 30;
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.settings = &settings;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	for (size_t i = 0; (i < 60) && quic_connection_is_open (client->connection); i++) {
		H3Exchange *exchange = served_get (client, "/pool/slow");
		h3_client_step (client);
		h3_client_leave (exchange);
		h3_client_step (client);
	}
	h3_client_wait_end (client);
	test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_EXCESSIVE_LOAD, NULL);
	h3_client_delete (client);

	Http3Stats stats;
	served_stats (&test, &stats);
	test_check_unsigned_eq (stats.n_abuse_connections, 1, NULL);
	test_check_unsigned_eq (stats.n_connection_errors, 1, NULL);

	served_stop (&test);

}

// a client that does not read its response loses it, and not its connection
static void test_served_late (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = 300;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	client->stopped = true;
	H3Exchange *loop = served_get (client, "/h3/big");
	H3Exchange *pool = served_get (client, "/pool/stream");
	H3Exchange *thread = served_get (client, "/pool/big");

	Http3Stats stats;
	(void) memset (&stats, 0, sizeof (Http3Stats));
	while (stats.n_timeout_streams < 3) {
		h3_client_step (client);
		served_stats (&test, &stats);
	}
	// a client that waits does not spin: its deadlines of QUIC are not left behind
	test_check_true (client->n_expired <= (client->n_steps / 2));

	client->stopped = false;
	h3_client_wait (client);
	test_check_true (loop->cancelled);
	test_check_true (pool->cancelled);
	test_check_true (thread->cancelled);

	H3Exchange *after = served_get (client, "/h3/text");
	h3_client_wait (client);
	served_check_text (after, "hello from cerver");

	h3_client_delete (client);
	served_stop (&test);

}

// a cerver that stops ends what it has, and tells it to its clients
static void test_served_end (void) {

	ServedTest test;
	served_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);
	H3Client *idle = h3_client_create (test.port);

	H3Exchange *first = served_get (client, "/h3/text");
	h3_client_wait (client);
	served_check_text (first, "hello from cerver");

	H3Exchange *exchange = served_get (client, "/pool/gate");
	H3Exchange *large = served_get (client, "/h3/file");
	while (!__atomic_load_n (&served_waiting, __ATOMIC_SEQ_CST)) h3_client_step (client);

	test_check_unsigned_eq (cerver_shutdown (test.cerver), 0, NULL);
	while (!client->goaway) h3_client_step (client);
	test_check_true (quic_connection_is_open (client->connection));

	h3_client_wait_end (idle);
	test_check_unsigned_eq (idle->connection->error, HTTP3_ERROR_NO_ERROR, NULL);

	__atomic_store_n (&served_open, true, __ATOMIC_SEQ_CST);
	h3_client_wait (client);
	served_check_text (exchange, "no");
	served_check (large, 200, served_big, SERVED_BIG_SIZE);
	h3_client_wait_end (client);
	test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_NO_ERROR, NULL);

	h3_client_delete (client);
	h3_client_delete (idle);
	served_join (&test);

}

static u16 served_origin_port = 0;

// its client can not find the end of the response
static void served_abort_handler (CerverHttpContext *context) {

	if (!cerver_http_response_stream_begin (context)) {
		(void) cerver_http_response_stream_write (context, served_big, SERVED_PART_SIZE);
		(void) cerver_http_response_stream_abort (context);
	}

}

static void served_origin_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "behind");
	test_check_ptr (group);
	cerver_http_group_set_pool (group, HTTP_POOL_DEFAULT_NAME);
	served_route (group, "text", served_text_handler);
	served_route (group, "big", served_big_handler);
	served_route (group, "stream", served_stream_handler);
	served_route (group, "abort", served_abort_handler);
	CerverHttpEndpoint *upload = cerver_http_group_post (group, "upload", served_upload_handler);
	test_check_ptr (upload);
	cerver_http_endpoint_set_max_body_size (upload, SERVED_BIG_SIZE);

}

static void served_gateway_routes (CerverHttp *http_cerver) {

	char url[SERVED_TEXT_SIZE];
	(void) snprintf (url, sizeof (url), "http://127.0.0.1:%u", (unsigned int) served_origin_port);

	CerverHttpGateway *gateway = cerver_http_gateway_create (http_cerver, "/behind");
	test_check_ptr (gateway);
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, url, 1), 0, NULL);
	cerver_http_group_set_max_body_size (cerver_http_gateway_get_group (gateway), SERVED_BIG_SIZE);

}

static void served_origin_start (ServedTest *origin) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.clear = true;
	options.without = true;
	options.routes = served_origin_routes;

	served_start (origin, &options);
	served_until (cerver_is_running (origin->cerver), "the server of the gateway did not start");
	served_origin_port = origin->port;

}

// a gateway takes the bodies by pieces and is told when the output of its client has room: its clients of HTTP/3 get
// what its servers of HTTP/1.1 say, also that a response was cut
static void test_served_gateway (void) {

	ServedTest origin;
	served_origin_start (&origin);

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.routes = served_gateway_routes;
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	const H3Exchange *text = served_get (client, "/behind/text");
	const H3Exchange *big = served_get (client, "/behind/big");
	const H3Exchange *stream = served_get (client, "/behind/stream");
	const H3Exchange *upload = h3_client_ask (client, "POST", "/behind/upload", served_big, SERVED_BIG_SIZE, SERVED_BIG_SIZE);
	const H3Exchange *chunked = h3_client_ask (client, "POST", "/behind/upload", served_big, SERVED_UPLOAD_SIZE, -1);
	h3_client_wait (client);
	served_check_text (text, "hello from cerver");
	served_check (big, 200, served_big, SERVED_BIG_SIZE);
	served_check (stream, 200, served_big, SERVED_STREAM_PIECES * SERVED_STREAM_PIECE_SIZE);

	unsigned long sum = 0;
	char expected[SERVED_TEXT_SIZE];
	for (size_t i = 0; i < SERVED_BIG_SIZE; i++) {
		sum += (unsigned char) served_big[i];
		if (i == (SERVED_UPLOAD_SIZE - 1)) {
			(void) snprintf (expected, sizeof (expected), "%lu %lu", (unsigned long) SERVED_UPLOAD_SIZE, sum);
			served_check_text (chunked, expected);
		}
	}
	(void) snprintf (expected, sizeof (expected), "%lu %lu", (unsigned long) SERVED_BIG_SIZE, sum);
	served_check_text (upload, expected);

	const H3Exchange *aborted = served_get (client, "/behind/abort");
	h3_client_wait (client);
	test_check (aborted->cancelled, "a response that was cut ended as a whole one");

	// its client leaves in the middle
	H3Exchange *left = served_get (client, "/behind/big");
	while (!left->length) h3_client_step (client);
	h3_client_leave (left);
	const H3Exchange *after = served_get (client, "/behind/text");
	h3_client_wait (client);
	served_check_text (after, "hello from cerver");

	h3_client_delete (client);
	served_stop (&test);
	served_stop (&origin);

}

static u64 served_failures (const ServedTest *test, const TlsFailure failure) {

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (test->cerver, &stats), 0, NULL);

	return stats.failures[failure];

}

// the handshakes of QUIC that fail are in the stats of TLS, each one once and with its reason
static void test_served_failures (void) {

	ServedTest test;
	served_start (&test, NULL);

	// its client leaves
	H3Client *client = h3_client_begin (test.port);
	h3_client_send_only (client);
	(void) usleep (SERVED_END_PAUSE);
	h3_client_delete (client);
	served_until (served_failures (&test, TLS_FAILURE_CLOSED), "a handshake that its client left was not counted");

	// its client does not know who signed the certificate
	TestCertificates others = *served_certificates;
	(void) memcpy (others.authority, served_certificates->stranger_chain, sizeof (others.authority));
	h3_client_context_delete ();
	h3_client_context_create (&others, false);
	client = h3_client_begin (test.port);
	h3_client_wait_end (client);
	h3_client_delete (client);
	served_until (served_failures (&test, TLS_FAILURE_CERTIFICATE), "a certificate that was not verified was not counted");
	h3_client_context_delete ();
	h3_client_context_create (served_certificates, false);

	// one that ends is not a failure
	client = h3_client_create (test.port);
	(void) served_get (client, "/h3/text");
	h3_client_wait (client);
	h3_client_delete (client);

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (test.cerver, &stats), 0, NULL);
	test_check_unsigned_eq (stats.handshakes, 1, NULL);
	u64 failures = 0;
	for (unsigned int i = 0; i < TLS_FAILURE_COUNT; i++) failures += stats.failures[i];
	test_check_unsigned_eq (failures, 2, NULL);

	served_stop (&test);

}

// takes a response slowly, without stopping, and it is whole
static void served_slowly (H3Client *client, const char *path) {

	H3Exchange *exchange = served_get (client, path);
	while (!exchange->ended && !exchange->cancelled) {
		client->stopped = true;
		served_steps (client, SERVED_PACE_STEPS);
		client->stopped = false;
		h3_client_step (client);
	}
	served_check (exchange, 200, served_big, SERVED_BIG_SIZE);

}

// a client that takes a response slowly, but that never stops, is not cut
static void test_served_slow (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = 300;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);
	served_slowly (client, "/h3/big");

	h3_client_delete (client);
	served_stop (&test);

}

// the same with the response of a gateway, that its loop writes by pieces: they share its send timeout
static void test_served_slow_gateway (void) {

	ServedTest origin;
	served_origin_start (&origin);

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = 300;
	options.routes = served_gateway_routes;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);
	served_slowly (client, "/behind/big");

	h3_client_delete (client);
	served_stop (&test);
	served_stop (&origin);

}

// one that takes much less than what counts as progress in each send timeout loses its stream, although it always takes
// something, and its connection goes on
static void test_served_drip_gateway (void) {

	ServedTest origin;
	served_origin_start (&origin);

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_SIP_TIMEOUT;
	options.routes = served_gateway_routes;

	ServedTest test;
	served_start (&test, &options);

	// its window opens again each time that it reads half of it
	H3Client *client = h3_client_create_window (test.port, SERVED_SIP_WINDOW);
	client->paced = true;
	client->budget = 0;

	H3Exchange *exchange = served_get (client, "/behind/big");
	double next = test_wait_now ();
	const double deadline = next + TEST_WAIT_SECONDS;
	while (!exchange->ended && !exchange->cancelled && (next < deadline)) {
		if (test_wait_now () >= next) {
			client->budget = SERVED_SIP_WINDOW / 2;
			next += SERVED_SIP_SECONDS;
		}

		served_steps (client, 1);
	}

	test_check (exchange->cancelled, "a client that takes almost nothing keeps its stream");

	// it was taking it, and it was not ended as one that stopped
	test_check_true (exchange->length > SERVED_SIP_WINDOW);

	client->paced = false;
	const H3Exchange *text = served_get (client, "/h3/text");
	h3_client_wait (client);
	served_check_text (text, "hello from cerver");

	h3_client_delete (client);
	served_stop (&test);
	served_stop (&origin);

}

// a deadline is given again to a response whose client took enough of it since its whole send timeout started, also in
// the waits before. A thread that waits never gets it by that, only once by the turns of the others
static void test_served_deadlines (void) {

	Http3Session session;
	Http3Stream stream;
	Http3Request request;
	(void) memset (&session, 0, sizeof (Http3Session));
	(void) memset (&stream, 0, sizeof (Http3Stream));
	(void) memset (&request, 0, sizeof (Http3Request));
	request.session = &session;
	request.stream = &stream;

	http3_request_deadline_armed (&request, true);
	test_check_false (http3_request_deadline_rearms (&request, false));

	request.sent += HTTP2_OUTPUT_PROGRESS_BYTES - 1;
	session.sent = request.sent;
	http3_request_deadline_armed (&request, false);
	test_check_false (http3_request_deadline_rearms (&request, false));

	request.sent += 1;
	session.sent = request.sent;
	test_check_true (http3_request_deadline_rearms (&request, false));
	test_check_false (http3_request_deadline_rearms (&request, true));

	// what it took does not count for the next one
	http3_request_deadline_armed (&request, true);
	test_check_false (http3_request_deadline_rearms (&request, false));

	// the turns of the others, and not the bytes of its waits before
	request.ready = true;
	test_check_false (http3_request_deadline_rearms (&request, true));
	session.sent += HTTP2_OUTPUT_PROGRESS_BYTES;
	test_check_true (http3_request_deadline_rearms (&request, true));
	test_check_false (http3_request_deadline_rearms (&request, true));

	// one whose stream ended gets nothing
	request.sent += HTTP2_OUTPUT_PROGRESS_BYTES;
	request.stream = NULL;
	test_check_false (http3_request_deadline_rearms (&request, false));

}

static u64 served_completed (const ServedTest *test) {

	ThpoolStats stats;
	thpool_get_stats (test->cerver->thpool, &stats);

	return (u64) stats.completed_jobs;

}

// a client asks for a large response and reads nothing of it, until a thread of the pool wrote it
static H3Exchange *served_unread (const ServedTest *test, H3Client *client, const char *path) {

	const u64 completed = served_completed (test);

	client->stopped = true;
	H3Exchange *exchange = served_get (client, path);
	h3_client_send_only (client);
	served_until (served_completed (test) > completed, "the thread waits for a client that does not read");

	return exchange;

}

// more clients than threads do not read a response that is whole: the pool answers the other ones, and each one gets
// all of its response when it reads
static void test_served_readers (void) {

	static const char *const paths[] = { "/pool/big", "/pool/file" };

	// far more than the waits of the test: only a thread that does not wait for its client ends before that
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);

	H3Client *clients[SERVED_READERS];
	for (size_t i = 0; i < SERVED_READERS; i++) {
		clients[i] = h3_client_create (test.port);
		(void) served_unread (&test, clients[i], paths[i & 1]);
	}

	H3Client *other = h3_client_create (test.port);
	const H3Exchange *exchange = served_get (other, "/pool/text");
	h3_client_wait (other);
	served_check_text (exchange, "hello from cerver");
	h3_client_delete (other);

	for (size_t i = 0; i < SERVED_READERS; i++) {
		clients[i]->stopped = false;
		h3_client_wait (clients[i]);
		served_check (&clients[i]->exchanges[0], 200, served_big, SERVED_BIG_SIZE);
		h3_client_delete (clients[i]);
	}

	served_until (!__atomic_load_n (&test.http_cerver->output.memory, __ATOMIC_SEQ_CST), "the memory of the responses is not back");
	served_until (!__atomic_load_n (&test.http_cerver->output.files, __ATOMIC_SEQ_CST), "the files of the responses are open");

	served_stop (&test);

}

// the responses of one connection keep a part of the memory: over it, the thread of the next one waits for its client
static void test_served_readers_connection (void) {

	// far more than the waits of the test: only a thread that does not wait for its client ends before that
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);

	H3Client *client = h3_client_create (test.port);
	const H3Exchange *first = served_unread (&test, client, "/pool/big");
	const u64 completed = served_completed (&test);

	const H3Exchange *second = served_get (client, "/pool/big");
	h3_client_send_only (client);
	served_until (thpool_get_num_threads_working (test.cerver->thpool) == 1, "the second request has no thread");
	(void) usleep (SERVED_SLOW_MICROSECONDS);
	test_check_unsigned_eq (served_completed (&test), completed, "the thread did not wait");

	client->stopped = false;
	h3_client_wait (client);
	served_check (first, 200, served_big, SERVED_BIG_SIZE);
	served_check (second, 200, served_big, SERVED_BIG_SIZE);

	h3_client_delete (client);
	served_stop (&test);

}

// the files that one connection keeps open have a limit of their own: over it they are opened each time that some of
// them is sent, and no thread waits
static void test_served_readers_files (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);

	H3Client *client = h3_client_create (test.port);
	for (size_t i = 0; i < (HTTP_CONNECTION_OUTPUT_CARRIER_FILES + SERVED_READERS); i++) {
		(void) served_unread (&test, client, "/pool/file");
	}
	test_check_unsigned_eq (
		__atomic_load_n (&test.http_cerver->output.files, __ATOMIC_SEQ_CST), HTTP_CONNECTION_OUTPUT_CARRIER_FILES, NULL
	);

	// it leaves without them, and no file stays open
	h3_client_delete (client);
	served_until (!__atomic_load_n (&test.http_cerver->output.files, __ATOMIC_SEQ_CST), "the files of the responses are open");

	served_stop (&test);

}

// more videos than threads, over the files that can stay open: the thread of each one ends before its client reads any
// of it, and all of them are whole when it does
static void test_served_videos (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);
	__atomic_store_n (&test.http_cerver->output.max_files, 1, __ATOMIC_SEQ_CST);

	H3Client *client = h3_client_create (test.port);
	const H3Exchange *exchanges[SERVED_READERS];
	for (size_t i = 0; i < SERVED_READERS; i++) exchanges[i] = served_unread (&test, client, "/pool/video");
	test_check_unsigned_eq (__atomic_load_n (&test.http_cerver->output.files, __ATOMIC_SEQ_CST), 1, NULL);

	client->stopped = false;
	h3_client_wait (client);
	for (size_t i = 0; i < SERVED_READERS; i++) served_check (exchanges[i], 200, served_big, SERVED_BIG_SIZE);

	h3_client_delete (client);
	served_stop (&test);

}

// a file that does not stay open is whole while it is the same one; when another one takes its name its stream ends, and
// its connection goes on
static void test_served_files_closed (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);
	__atomic_store_n (&test.http_cerver->output.max_files, 0, __ATOMIC_SEQ_CST);

	H3Client *client = h3_client_create (test.port);
	const H3Exchange *whole = served_get (client, "/h3/file");
	const H3Exchange *pool = served_get (client, "/pool/file");
	h3_client_wait (client);
	served_check (whole, 200, served_big, SERVED_BIG_SIZE);
	served_check (pool, 200, served_big, SERVED_BIG_SIZE);

	h3_client_delete (client);

	// its thread can end after its client has all of it, and it would be taken for the one of the next request
	served_until (served_completed (&test) == 1, "the thread of the first file did not end");

	// a new connection has a small window: the one that sent the other ones would read all of the file at once
	client = h3_client_create (test.port);

	const H3Exchange *replaced = served_unread (&test, client, "/pool/file");
	test_check_unsigned_eq (__atomic_load_n (&test.http_cerver->output.files, __ATOMIC_SEQ_CST), 0, NULL);

	// the same bytes: only the file is another one
	char other[] = "/tmp/cerver-http3-other-XXXXXX";
	const int fd = mkstemp (other);
	test_check_true (fd > -1);
	test_check_true (write (fd, served_big, SERVED_BIG_SIZE) == SERVED_BIG_SIZE);
	(void) close (fd);
	test_check_int_eq (rename (other, served_file), 0, NULL);

	client->stopped = false;
	h3_client_wait (client);
	test_check_true (replaced->cancelled);
	test_check_true (replaced->length < SERVED_BIG_SIZE);

	const H3Exchange *text = served_get (client, "/h3/text");
	h3_client_wait (client);
	served_check_text (text, "hello from cerver");

	h3_client_delete (client);
	served_stop (&test);

}

// a client that reads keeps all its streams in a pool without threads, also the one that has no turn: it is judged by
// what it takes of all of them
static void test_served_pressure_priority (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);
	cerver_http_set_send_pressure_relief (test.http_cerver, true);
	__atomic_store_n (&served_open, false, __ATOMIC_SEQ_CST);

	// a thread is in a gate, the other ones wait for the reader, and a request waits for one: the pool is under pressure
	H3Client *gate = h3_client_create (test.port);
	(void) served_get (gate, "/pool/gate");
	h3_client_send_only (gate);
	served_until (__atomic_load_n (&served_waiting, __ATOMIC_SEQ_CST) == 1, "the gate has no thread");

	H3Client *reader = h3_client_create (test.port);
	for (unsigned int i = 0; i < (SERVED_THREADS - 2); i++) (void) served_get (reader, "/pool/endless");
	const H3Exchange *urgent = served_get (reader, "/pool/urgent");
	h3_client_send_only (reader);
	served_until (thpool_get_num_threads_working (test.cerver->thpool) == SERVED_THREADS, "the streams have no threads");

	const H3Exchange *text = served_get (gate, "/pool/text");
	h3_client_send_only (gate);
	served_until (thpool_get_queued (test.cerver->thpool) == 1, "the request does not wait for a thread");

	// long enough for the last windows of the relief to have nothing of the streams without a turn
	const size_t before = urgent->length;
	const time_t end = time (NULL) + SERVED_ENDLESS_SECONDS;
	while (time (NULL) < end) {
		h3_client_step (reader);
		(void) usleep (SERVED_ENDLESS_PAUSE);
	}

	test_check_unsigned_gt (urgent->length, before);
	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (test.http_cerver), 0, "a client that reads lost a response");
	for (size_t i = 0; i < reader->count; i++) test_check_false (reader->exchanges[i].cancelled || reader->exchanges[i].ended);

	h3_client_delete (reader);
	__atomic_store_n (&served_open, true, __ATOMIC_SEQ_CST);
	h3_client_wait (gate);
	served_check_text (text, "hello from cerver");

	h3_client_delete (gate);
	served_stop (&test);

}

// the secs that the client of a pressure test reads before it stops, and the ones that it stops for
#define SERVED_PRESSURE_READS		1
#define SERVED_PRESSURE_STOPS		2

static void served_pressure_read (H3Client *client) {

	const time_t end = time (NULL) + SERVED_PRESSURE_READS + 1;
	while (time (NULL) < end) {
		h3_client_step (client);
		(void) usleep (SERVED_ENDLESS_PAUSE / 10);
	}

}

// a client keeps all the threads of a pool with its streams, and a request waits for one: no stream ends while it reads,
// also when it stops for a moment, and only one does when it does not read
static void served_pressure_check (const bool reads) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);
	cerver_http_set_send_pressure_relief (test.http_cerver, true);

	H3Client *client = h3_client_create (test.port);
	for (unsigned int i = 0; i < SERVED_THREADS; i++) (void) served_get (client, "/pool/endless");
	h3_client_send_only (client);
	served_until (thpool_get_num_threads_working (test.cerver->thpool) == SERVED_THREADS, "the streams have no threads");

	H3Client *other = h3_client_create (test.port);
	const H3Exchange *text = served_get (other, "/pool/text");
	h3_client_send_only (other);
	served_until (thpool_get_queued (test.cerver->thpool) == 1, "the request does not wait for a thread");

	if (reads) {
		served_pressure_read (client);
		(void) sleep (SERVED_PRESSURE_STOPS);
		served_pressure_read (client);

		test_check_unsigned_eq (
			cerver_http_get_send_pressure_cuts (test.http_cerver), 0, "a client that reads lost a response"
		);
	}

	else {
		h3_client_wait (other);
		served_check_text (text, "hello from cerver");
		test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (test.http_cerver), 1, NULL);
	}

	h3_client_delete (client);
	h3_client_delete (other);
	served_stop (&test);

}

static void test_served_pressure_silent (void) { served_pressure_check (false); }

static void test_served_pressure_healthy (void) { served_pressure_check (true); }

// the round trip of a client that is far away, in microseconds; the window of its responses, that closes at once; and the
// secs before which none of them ends, more than for one that is near, and in which one does, less than for one whose
// distance is not known
#define SERVED_FAR_ROUND_TRIP		500000
#define SERVED_FAR_WINDOW			1024
#define SERVED_FAR_LEAST			3.0
#define SERVED_FAR_MOST				4.2

static void test_served_pressure_far (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);
	cerver_http_set_send_pressure_relief (test.http_cerver, true);

	H3Client *client = h3_client_create_far (test.port, SERVED_FAR_WINDOW, SERVED_FAR_ROUND_TRIP);
	H3Client *other = h3_client_create (test.port);

	for (unsigned int i = 0; i < SERVED_THREADS; i++) (void) served_get (client, "/pool/endless");
	h3_client_send_only (client);
	served_until (thpool_get_num_threads_working (test.cerver->thpool) == SERVED_THREADS, "the streams have no threads");

	const double start = test_wait_now ();
	const H3Exchange *text = served_get (other, "/pool/text");
	h3_client_wait (other);
	served_check_text (text, "hello from cerver");

	const double took = test_wait_now () - start;
	test_check (took >= SERVED_FAR_LEAST, "a client that is far away was judged as one that is near");
	test_check (took < (SERVED_FAR_MOST * test_time_scale ()), "the distance of a client was not known");
	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (test.http_cerver), 1, NULL);

	h3_client_delete (client);
	h3_client_delete (other);
	served_stop (&test);

}

// the secs in which a response ends for a client that confirms nothing, far less than what its other ones would pay
#define SERVED_UNCONFIRMED_SECONDS	10

// the responses of a client that were given whole to its connection, and that it never confirmed, give no time to the ones
// that keep the threads
static void test_served_pressure_unconfirmed (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);
	cerver_http_set_send_pressure_relief (test.http_cerver, true);

	H3Client *client = h3_client_create (test.port);
	for (unsigned int i = 0; i < SERVED_THREADS; i++) (void) served_get (client, "/pool/endless");
	for (unsigned int i = 0; i < SERVED_WHOLE_REQUESTS; i++) (void) served_get (client, "/h3/whole");
	h3_client_send_only (client);
	served_until (thpool_get_num_threads_working (test.cerver->thpool) == SERVED_THREADS, "the streams have no threads");

	H3Client *other = h3_client_create (test.port);
	const H3Exchange *text = served_get (other, "/pool/text");

	const double start = test_wait_now ();
	h3_client_wait (other);
	served_check_text (text, "hello from cerver");
	test_check (
		(test_wait_now () - start) < (SERVED_UNCONFIRMED_SECONDS * test_time_scale ()),
		"what a client did not confirm gave it more time"
	);
	test_check_unsigned_eq (cerver_http_get_send_pressure_cuts (test.http_cerver), 1, NULL);

	h3_client_delete (client);
	h3_client_delete (other);
	served_stop (&test);

}

// the window of a client that reads a little at a time, the bytes per second of one that takes less than the least and of
// one that takes more, and the secs in which a response ends, in which none does, and before the request
#define SERVED_DRIP_WINDOW			4096
#define SERVED_DRIP_SLOW			3072
#define SERVED_DRIP_ENOUGH			32768
#define SERVED_DRIP_SECONDS			10
#define SERVED_DRIP_HEALTHY			6
#define SERVED_DRIP_BEFORE			1
#define SERVED_DRIP_PACE			25

// each thread waits for a client that reads its response a little at a time, so its window opens again and again: the first
// ones take less than the least that is asked, and one of them ends for the request that waits, never one of the others
static void served_pressure_drip (const unsigned int n_slow) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);
	cerver_http_set_send_pressure_relief (test.http_cerver, true);

	H3Client *other = h3_client_create (test.port);
	const H3Exchange *text = NULL;

	H3Client *clients[SERVED_THREADS];
	for (unsigned int i = 0; i < SERVED_THREADS; i++) {
		clients[i] = h3_client_create_window (test.port, SERVED_DRIP_WINDOW);
		clients[i]->paced = true;

		(void) served_get (clients[i], "/pool/endless");
		h3_client_send_only (clients[i]);
	}
	served_until (thpool_get_num_threads_working (test.cerver->thpool) == SERVED_THREADS, "the streams have no threads");

	const double asks = test_wait_now () + SERVED_DRIP_BEFORE;
	const double end = asks + (n_slow ? (SERVED_DRIP_SECONDS * test_time_scale ()) : SERVED_DRIP_HEALTHY);

	double last = test_wait_now ();
	while (!(text && text->ended) && (test_wait_now () < end)) {
		(void) usleep (SERVED_DRIP_PACE * 1000);

		const double now = test_wait_now ();
		for (unsigned int i = 0; i < SERVED_THREADS; i++) {
			clients[i]->budget += (size_t) ((now - last) * ((i < n_slow) ? SERVED_DRIP_SLOW : SERVED_DRIP_ENOUGH));
			h3_client_step (clients[i]);
		}
		last = now;

		if (!text && (now >= asks)) {
			test_check_unsigned_eq (
				cerver_http_get_send_pressure_cuts (test.http_cerver), 0, "a response ended without a request that waits"
			);

			text = served_get (other, "/pool/text");
		}

		h3_client_step (other);
	}

	const u64 cuts = cerver_http_get_send_pressure_cuts (test.http_cerver);
	if (n_slow) {
		test_check (text && text->ended, "a request waited for the clients that read a little at a time");
		served_check_text (text, "hello from cerver");
		test_check_unsigned_eq (cuts, 1, NULL);
	}

	else {
		test_check_false (text && text->ended);
		test_check_unsigned_eq (cuts, 0, "a client that takes more than the least lost its response");
	}

	for (unsigned int i = n_slow; i < SERVED_THREADS; i++) test_check_false (clients[i]->exchanges[0].ended);

	for (unsigned int i = 0; i < SERVED_THREADS; i++) h3_client_delete (clients[i]);
	h3_client_delete (other);
	served_stop (&test);

}

static void test_served_pressure_drip (void) { served_pressure_drip (SERVED_THREADS); }

static void test_served_pressure_drip_enough (void) { served_pressure_drip (0); }

static void test_served_pressure_drip_one (void) { served_pressure_drip (1); }

// the window of a client that takes more than the least that is asked, its bytes in each send timeout, the ms between two
// of its reads, and the send timeouts that it is watched for
#define SERVED_RENEW_WINDOW			65536
#define SERVED_RENEW_SPEED			(1 << 18)
#define SERVED_RENEW_PACE			20
#define SERVED_RENEW_TIMES			4.5

// a thread sends a stream to a client that reads it slowly: it goes on for several send timeouts with the relief, and
// without it does not
static void served_renew (const bool relief) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.default_send_timeout = (u32) test_time_scale ();

	ServedTest test;
	served_start (&test, &options);
	cerver_http_set_send_pressure_relief (test.http_cerver, relief);

	H3Client *client = h3_client_create_window (test.port, SERVED_RENEW_WINDOW);
	client->paced = true;
	(void) served_get (client, "/pool/endless");
	h3_client_send_only (client);
	served_until (thpool_get_num_threads_working (test.cerver->thpool) == 1, "the stream has no thread");

	const double scale = (double) test_time_scale ();
	const double start = test_wait_now ();

	size_t given = 0;
	bool works = true;
	while (works && ((test_wait_now () - start) < (SERVED_RENEW_TIMES * scale))) {
		(void) usleep (SERVED_RENEW_PACE * 1000);

		const size_t due = (size_t) (((test_wait_now () - start) / scale) * SERVED_RENEW_SPEED) - given;
		client->budget += due;
		given += due;
		h3_client_step (client);

		works = thpool_get_num_threads_working (test.cerver->thpool) > 0;
	}

	test_check_bool_eq (works, relief, "the response went on");

	h3_client_delete (client);
	served_stop (&test);

}

static void test_served_renew (void) { served_renew (true); }

static void test_served_renew_off (void) { served_renew (false); }

// the window of a client that takes a little over the least that is asked, and less than what gives more time to a stream
// without the relief, and its bytes in each send timeout
#define SERVED_RENEW_LITTLE_WINDOW	4096
#define SERVED_RENEW_LITTLE			12000

// a response whose handler ended has its time again with the relief for what its client takes, and without it does not
static void served_renew_whole (const bool relief) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.default_send_timeout = (u32) test_time_scale ();

	ServedTest test;
	served_start (&test, &options);
	cerver_http_set_send_pressure_relief (test.http_cerver, relief);
	// the least speed is of real seconds, and the client takes less in each one when the tests have more time
	cerver_http_set_send_pressure_min_rate (
		test.http_cerver, cerver_http_get_send_pressure_min_rate (test.http_cerver) / (u64) test_time_scale ()
	);

	H3Client *client = h3_client_create_window (test.port, SERVED_RENEW_LITTLE_WINDOW);
	client->paced = true;
	const H3Exchange *exchange = served_get (client, "/h3/whole");

	const double scale = (double) test_time_scale ();
	const double start = test_wait_now ();

	size_t given = 0;
	while (!exchange->ended && ((test_wait_now () - start) < (SERVED_RENEW_TIMES * scale))) {
		(void) usleep (SERVED_RENEW_PACE * 1000);

		const size_t due = (size_t) (((test_wait_now () - start) / scale) * SERVED_RENEW_LITTLE) - given;
		client->budget += due;
		given += due;
		h3_client_step (client);
	}

	test_check_bool_eq (exchange->ended, !relief, "the response ended");

	h3_client_delete (client);
	served_stop (&test);

}

static void test_served_renew_whole (void) { served_renew_whole (true); }

static void test_served_renew_whole_off (void) { served_renew_whole (false); }

// the window of a client that opens it in large steps, half of it at a time, the bytes per second that it reads, that leave
// more than three secs between two of them, and the secs that the request waits
#define SERVED_STEPS_WINDOW			(1 << 20)
#define SERVED_STEPS_SPEED			(1 << 17)
#define SERVED_STEPS_SECONDS		13
// the window of one that fills it and never reads, and the secs that it pays for at least, of the four of all of it
#define SERVED_STEPS_STOPPED		(1 << 18)
#define SERVED_STEPS_PAID			3

// each thread waits for a client that took a window of its response. One that reads at an even speed says it only when it
// read half of the window, and keeps its response between two of those times. One that never reads keeps it for as long as
// what it took pays for, and then a response ends for the request that waits
static void served_pressure_steps (const bool reads) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);
	cerver_http_set_send_pressure_relief (test.http_cerver, true);

	H3Client *clients[SERVED_THREADS];
	for (unsigned int i = 0; i < SERVED_THREADS; i++) {
		clients[i] = h3_client_create_window (test.port, reads ? SERVED_STEPS_WINDOW : SERVED_STEPS_STOPPED);
		clients[i]->paced = true;

		(void) served_get (clients[i], "/pool/endless");
		h3_client_send_only (clients[i]);
	}
	served_until (thpool_get_num_threads_working (test.cerver->thpool) == SERVED_THREADS, "the streams have no threads");

	H3Client *other = h3_client_create (test.port);
	const H3Exchange *text = served_get (other, "/pool/text");

	const double start = test_wait_now ();
	const double end = start + (reads ? SERVED_STEPS_SECONDS : (SERVED_DRIP_SECONDS * test_time_scale ()));

	double last = start;
	while (!text->ended && (test_wait_now () < end)) {
		(void) usleep (1000);

		const double now = test_wait_now ();
		const size_t due = (size_t) ((now - last) * SERVED_STEPS_SPEED);
		if (due) last = now;

		for (unsigned int i = 0; i < SERVED_THREADS; i++) {
			if (reads) clients[i]->budget += due;
			h3_client_step (clients[i]);
		}

		h3_client_step (other);
	}

	const double took = test_wait_now () - start;
	const u64 cuts = cerver_http_get_send_pressure_cuts (test.http_cerver);

	if (reads) {
		test_check_unsigned_eq (cuts, 0, "a client that opens its window in large steps lost its response");
		test_check_false (text->ended);
		for (unsigned int i = 0; i < SERVED_THREADS; i++) {
			test_check_false (clients[i]->exchanges[0].ended || clients[i]->exchanges[0].cancelled);
			test_check_unsigned_gt (clients[i]->exchanges[0].length, SERVED_STEPS_WINDOW);
		}
	}

	else {
		served_check_text (text, "hello from cerver");
		test_check_unsigned_eq (cuts, 1, NULL);
		test_check (took >= SERVED_STEPS_PAID, "what a client took did not pay for its silence");
	}

	for (unsigned int i = 0; i < SERVED_THREADS; i++) h3_client_delete (clients[i]);
	h3_client_delete (other);
	served_stop (&test);

}

static void test_served_pressure_steps (void) { served_pressure_steps (true); }

static void test_served_pressure_steps_stopped (void) { served_pressure_steps (false); }

// the requests that wait, more than twice the threads, and the ms after its first wait in which no response ends
#define SERVED_LATE_WAITING			((2 * SERVED_THREADS) + 1)
#define SERVED_LATE_WATCHED			1500

// the clients confirm what comes, and never read it: they give no more window
static void served_late_steps (H3Client **clients, const unsigned int milliseconds) {

	const double end = test_wait_now () + ((double) milliseconds / 1000);
	while (test_wait_now () < end) {
		for (unsigned int i = 0; i < SERVED_THREADS; i++) h3_client_step (clients[i]);
		(void) usleep (1000);
	}

}

// the first wait of each thread comes when its client had no room for a while, as its handler took a moment to write
// more: the clients are watched for two seconds all the same, however many requests wait, and one of the responses ends
// after them
static void test_served_pressure_late (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = SERVED_READERS_TIMEOUT;

	ServedTest test;
	served_start (&test, &options);
	cerver_http_set_send_pressure_relief (test.http_cerver, true);
	__atomic_store_n (&served_late_resumed, 0, __ATOMIC_SEQ_CST);

	// a connection has only a part of a pool for its streams, so each request that waits has its own
	H3Client *waiting[SERVED_LATE_WAITING];
	for (unsigned int i = 0; i < SERVED_LATE_WAITING; i++) waiting[i] = h3_client_create (test.port);

	H3Client *clients[SERVED_THREADS];
	for (unsigned int i = 0; i < SERVED_THREADS; i++) {
		clients[i] = h3_client_create (test.port);
		(void) served_get (clients[i], "/pool/late");
		h3_client_send_only (clients[i]);
		clients[i]->stopped = true;
	}
	served_until (thpool_get_num_threads_working (test.cerver->thpool) == SERVED_THREADS, "the streams have no threads");

	for (unsigned int i = 0; i < SERVED_LATE_WAITING; i++) {
		(void) served_get (waiting[i], "/pool/text");
		h3_client_send_only (waiting[i]);
	}
	served_until (thpool_get_queued (test.cerver->thpool) >= (2 * SERVED_THREADS), "the requests do not wait for a thread");

	double end = test_wait_now () + (SERVED_DRIP_SECONDS * test_time_scale ());
	while (!__atomic_load_n (&served_late_resumed, __ATOMIC_SEQ_CST)) {
		test_check (test_wait_now () < end, "no handler went on");
		served_late_steps (clients, 1);
	}

	served_late_steps (clients, SERVED_LATE_WATCHED);
	test_check_unsigned_eq (
		cerver_http_get_send_pressure_cuts (test.http_cerver), 0, "a response ended before its client was watched"
	);

	end = test_wait_now () + (SERVED_DRIP_SECONDS * test_time_scale ());
	while (!cerver_http_get_send_pressure_cuts (test.http_cerver)) {
		test_check (test_wait_now () < end, "no response ended for the requests that wait");
		served_late_steps (clients, SERVED_DRIP_PACE);
	}

	for (unsigned int i = 0; i < SERVED_THREADS; i++) h3_client_delete (clients[i]);
	for (unsigned int i = 0; i < SERVED_LATE_WAITING; i++) h3_client_delete (waiting[i]);
	served_stop (&test);

}

// the responses that their streams took complete are cut too when nobody takes them: the requests ended before
static void test_served_late_whole (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.send_timeout = 300;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	client->stopped = true;
	for (size_t i = 0; i < SERVED_WHOLE_REQUESTS; i++) (void) served_get (client, "/h3/whole");

	// they take turns, and the window of the connection of the client has no place for all of them
	const size_t late = SERVED_WHOLE_REQUESTS / 2;
	Http3Stats stats;
	(void) memset (&stats, 0, sizeof (Http3Stats));
	while (stats.n_timeout_streams < late) {
		h3_client_step (client);
		served_stats (&test, &stats);
	}

	client->stopped = false;
	h3_client_wait (client);
	size_t cancelled = 0;
	for (size_t i = 0; i < client->count; i++) cancelled += client->exchanges[i].cancelled;
	test_check_true (cancelled >= late);

	H3Exchange *after = served_get (client, "/h3/text");
	h3_client_wait (client);
	served_check_text (after, "hello from cerver");

	h3_client_delete (client);
	served_stop (&test);

}

// a request whose head never ends has the time of the headers, and its connection goes on
static void test_served_late_head (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.headers_timeout = 300;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	QuicStream *stream = quic_streams_open (&client->connection->streams, true);
	test_check_ptr (stream);
	u8 bytes[HTTP3_FRAME_HEADER_MAX];
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));
	test_check_unsigned_eq (http3_frame_header_write (&writer, HTTP3_FRAME_TYPE_HEADERS, 1000), 0, NULL);
	test_check_true (quic_stream_write (stream, bytes, writer.length, false) == writer.length);

	while (!stream->cancelled) h3_client_step (client);
	test_check_unsigned_eq (stream->cancel_error, HTTP3_ERROR_REQUEST_CANCELLED, NULL);

	Http3Stats stats;
	served_stats (&test, &stats);
	test_check_unsigned_eq (stats.n_timeout_streams, 1, NULL);

	H3Exchange *after = served_get (client, "/h3/text");
	h3_client_wait (client);
	served_check_text (after, "hello from cerver");

	h3_client_delete (client);
	served_stop (&test);

}

// a client can not keep its cerver busy with the frames of its stream of control
static void test_served_control (void) {

	Http3Settings settings;
	cerver_http_http3_settings_init (&settings);
	settings.max_control_frames = SERVED_CONTROL_FRAMES;
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.settings = &settings;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	// a frame of a type that is reserved, without a payload
	static const u8 frame[] = { 0x21, 0x00 };
	for (size_t i = 0; i < (SERVED_CONTROL_FRAMES / 2); i++) {
		test_check_true (quic_stream_write (client->control, frame, sizeof (frame), false) == sizeof (frame));
	}
	H3Exchange *exchange = served_get (client, "/h3/text");
	h3_client_wait (client);
	served_check_text (exchange, "hello from cerver");

	for (size_t i = 0; i < SERVED_CONTROL_FRAMES; i++) {
		test_check_true (quic_stream_write (client->control, frame, sizeof (frame), false) == sizeof (frame));
	}
	h3_client_wait_end (client);
	test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_EXCESSIVE_LOAD, NULL);
	h3_client_delete (client);

	Http3Stats stats;
	served_stats (&test, &stats);
	test_check_unsigned_eq (stats.n_abuse_connections, 1, NULL);

	served_stop (&test);

}

// the streams of a type that is not known are closed, and so are the ones that end without their type (a length of 0): a
// client has as many as frames of control
static void served_unknown_streams (const size_t length) {

	Http3Settings settings;
	cerver_http_http3_settings_init (&settings);
	settings.max_control_frames = SERVED_CONTROL_FRAMES;
	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.settings = &settings;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	static const u8 type[] = { 0x21 };
	unsigned int opened = 0;
	while (quic_connection_is_open (client->connection) && (opened < (SERVED_CONTROL_FRAMES * 4))) {
		QuicStream *stream = quic_streams_open (&client->connection->streams, false);
		if (stream) {
			test_check_true (quic_stream_write (stream, type, length, true) == length);
			quic_stream_release (stream);
			opened += 1;
		}
		h3_client_step (client);

		// some of them are not an abuse
		if (opened == (SERVED_CONTROL_FRAMES / 2)) {
			const H3Exchange *exchange = served_get (client, "/h3/text");
			h3_client_wait (client);
			served_check_text (exchange, "hello from cerver");
		}
	}
	h3_client_wait_end (client);
	test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_EXCESSIVE_LOAD, NULL);
	h3_client_delete (client);

	served_stop (&test);

}

static void test_served_unknown_streams (void) {

	served_unknown_streams (1);

	served_unknown_streams (0);

}

static void *served_stop_thread (void *test_ptr) {

	served_stop ((ServedTest *) test_ptr);

	return NULL;

}

static u64 served_time (void) {

	struct timespec now;
	test_check_int_eq (clock_gettime (CLOCK_MONOTONIC, &now), 0, NULL);

	return ((u64) now.tv_sec * 1000) + ((u64) now.tv_nsec / 1000000);

}

static u64 served_processor_time (void) {

	struct timespec used;
	test_check_int_eq (clock_gettime (CLOCK_PROCESS_CPUTIME_ID, &used), 0, NULL);

	return ((u64) used.tv_sec * 1000) + ((u64) used.tv_nsec / 1000000);

}

// a cerver that waits for a request to end uses no processor meanwhile
static void test_served_end_rests (void) {

	ServedTest test;
	served_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);
	H3Exchange *exchange = served_get (client, "/h3/deferred");
	while (!__atomic_load_n (&served_deferred, __ATOMIC_SEQ_CST)) h3_client_step (client);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, served_stop_thread, &test), 0, NULL);
	while (!client->goaway) h3_client_step (client);

	// one that comes after that is not taken
	const H3Exchange *late = served_get (client, "/h3/text");
	while (!late->ended) h3_client_step (client);
	test_check_true (late->cancelled);
	test_check_unsigned_eq (late->error, HTTP3_ERROR_REQUEST_REJECTED, NULL);

	const u64 used = served_processor_time ();
	(void) usleep (SERVED_REST_MILLISECONDS * 1000);
	test_check_true ((served_processor_time () - used) < (SERVED_REST_MILLISECONDS / 4));

	CerverHttpContext *context = __atomic_exchange_n (&served_deferred, NULL, __ATOMIC_SEQ_CST);
	(void) cerver_http_response_send_text (context, "later", 5);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);
	h3_client_wait (client);
	served_check_text (exchange, "later");

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	h3_client_delete (client);

}

// neither does one whose drain ended, with a request that nobody completes and a client that stops to read for a while
static void test_served_end_late_rests (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.drain = 1;
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	const H3Exchange *big = served_get (client, "/h3/big");
	while (!big->length) h3_client_step (client);
	client->stopped = true;
	(void) served_get (client, "/h3/deferred");
	while (!__atomic_load_n (&served_deferred, __ATOMIC_SEQ_CST)) h3_client_step (client);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, served_stop_thread, &test), 0, NULL);
	for (const u64 end = served_time () + SERVED_LATE_MILLISECONDS; served_time () < end;) h3_client_step (client);

	const u64 used = served_processor_time ();
	(void) usleep (SERVED_REST_MILLISECONDS * 1000);
	const u64 spent = served_processor_time () - used;
	test_check (spent < (SERVED_REST_MILLISECONDS / 4), "a loop that waits does not sleep");

	client->stopped = false;
	h3_client_wait (client);
	served_check (big, 200, served_big, SERVED_BIG_SIZE);

	CerverHttpContext *context = __atomic_exchange_n (&served_deferred, NULL, __ATOMIC_SEQ_CST);
	(void) cerver_http_context_complete (context);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	h3_client_delete (client);

}

// a cerver whose drain ends with a client that has a request and says nothing: its client is answered
static void test_served_end_waits (void) {

	ServedTest test;
	served_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);
	const H3Exchange *exchange = served_get (client, "/h3/deferred");
	while (!__atomic_load_n (&served_deferred, __ATOMIC_SEQ_CST)) h3_client_step (client);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, served_stop_thread, &test), 0, NULL);
	while (!exchange->ended) h3_client_step (client);
	test_check_unsigned_eq (exchange->status, 503, NULL);

	// with everything confirmed nothing else is waited for
	const u64 answered = served_time ();
	h3_client_wait_end (client);
	test_check_true ((served_time () - answered) < SERVED_LINGER_HALF);

	CerverHttpContext *context = __atomic_exchange_n (&served_deferred, NULL, __ATOMIC_SEQ_CST);
	(void) cerver_http_response_send_text (context, "late", 4);
	test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	h3_client_delete (client);

}

// a request whose thread ends a little after the drain is still answered
static void test_served_end_answers (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.drain = SERVED_DRAIN_SHORT;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);
	const H3Exchange *exchange = served_get (client, "/pool/gate");
	while (!__atomic_load_n (&served_waiting, __ATOMIC_SEQ_CST)) h3_client_step (client);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, served_stop_thread, &test), 0, NULL);
	const u64 end = served_time () + (SERVED_DRAIN_SHORT * 1000) + (SERVED_LINGER_HALF / 2);
	while (served_time () < end) h3_client_step (client);
	__atomic_store_n (&served_open, true, __ATOMIC_SEQ_CST);

	h3_client_wait_end (client);
	served_check_text (exchange, "no");
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	h3_client_delete (client);

}

// a client that confirms nothing while its cerver ends: it gets its response and the end of HTTP/3 when it is back, and
// one that never is does not hold back the cerver
static void test_served_end_confirms (void) {

	for (unsigned int i = 0; i < 2; i++) {
		ServedTest test;
		served_start (&test, NULL);
		H3Client *client = h3_client_create (test.port);
		H3Exchange *first = served_get (client, "/h3/text");
		h3_client_wait (client);
		served_check_text (first, "hello from cerver");

		Http3Stats stats;
		const H3Exchange *exchange = served_get (client, "/h3/text");
		h3_client_send_only (client);
		do {
			(void) usleep (1000);
			(void) cerver_http_get_http3_stats (test.http_cerver, &stats);
		} while (stats.n_streams < 2);
		(void) usleep (SERVED_END_PAUSE);

		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, served_stop_thread, &test), 0, NULL);
		(void) usleep (SERVED_END_PAUSE);

		if (!i) {
			h3_client_wait_end (client);
			served_check_text (exchange, "hello from cerver");
			test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_NO_ERROR, NULL);
			test_check_true (client->connection->error_application);
		}

		const u64 waited = served_time ();
		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
		test_check_true ((served_time () - waited) < (SERVED_LINGER_MOST * test_time_scale ()));
		h3_client_delete (client);
	}

}

static void test_served_limit (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.max_connections = 2;

	ServedTest test;
	served_start (&test, &options);
	H3Client *first = h3_client_create (test.port);
	H3Client *second = h3_client_create (test.port);
	(void) served_get (first, "/h3/text");
	(void) served_get (second, "/h3/text");
	h3_client_wait (first);
	h3_client_wait (second);

	H3Client *third = h3_client_begin (test.port);
	h3_client_wait_end (third);
	h3_client_delete (third);
	test_check_unsigned_eq (served_active (&test), 2, NULL);

	// a place that is free is taken again
	h3_client_delete (first);
	served_until (served_active (&test) == 1, "the connection is still there");
	H3Client *fourth = h3_client_create (test.port);
	H3Exchange *exchange = served_get (fourth, "/h3/text");
	h3_client_wait (fourth);
	served_check_text (exchange, "hello from cerver");

	h3_client_delete (second);
	h3_client_delete (fourth);
	served_stop (&test);

}

// the next connection has the new certificates
static void test_served_reload (void) {

	char chain[SERVED_TEXT_SIZE * 2];
	char key[SERVED_TEXT_SIZE * 2];
	(void) snprintf (chain, sizeof (chain), "%s/http3-chain.pem", served_certificates->directory);
	(void) snprintf (key, sizeof (key), "%s/http3-key.pem", served_certificates->directory);
	test_certificates_replace (served_certificates->server_chain, chain);
	test_certificates_replace (served_certificates->server_key, key);

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.chain = chain;
	options.key = key;

	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	// one that the client does not know
	test_certificates_replace (served_certificates->stranger_chain, chain);
	test_certificates_replace (served_certificates->stranger_key, key);
	test_check_unsigned_eq (cerver_tls_reload (test.cerver), 0, NULL);

	H3Client *other = h3_client_begin (test.port);
	h3_client_wait_end (other);
	const u64 error = other->connection->error;
	test_check ((error > QUIC_ERROR_CRYPTO) && (error < (QUIC_ERROR_CRYPTO + 0x100)), "it did not end for its certificate");
	h3_client_delete (other);

	H3Exchange *exchange = served_get (client, "/h3/text");
	h3_client_wait (client);
	served_check_text (exchange, "hello from cerver");

	h3_client_delete (client);
	served_stop (&test);
	(void) unlink (chain);
	(void) unlink (key);

}

// the answer of a request of HTTP/1.1 over TLS
static void served_tcp_get (const u16 port, char *text, const size_t size) {

	static const char request[] = "GET /h3/text HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	address.sin_port = htons (port);
	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_eq (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);

	SSL_CTX *context = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (context);
	SSL *ssl = SSL_new (context);
	test_check_ptr (ssl);
	test_check_int_eq (SSL_set_fd (ssl, fd), 1, NULL);
	test_check_int_eq (SSL_connect (ssl), 1, NULL);
	test_check_int_eq (SSL_write (ssl, request, (int) (sizeof (request) - 1)), (int) (sizeof (request) - 1), NULL);

	size_t length = 0;
	int received = 1;
	while (received > 0) {
		received = SSL_read (ssl, text + length, (int) (size - 1 - length));
		if (received > 0) length += (size_t) received;
	}
	text[length] = '\0';

	SSL_free (ssl);
	SSL_CTX_free (context);
	(void) close (fd);

}

// the answers of TCP tell their clients about HTTP/3, as the application wants
static void test_served_alt_svc (void) {

	for (unsigned int i = 0; i < 3; i++) {
		Http3Settings settings;
		cerver_http_http3_settings_init (&settings);
		if (i == 1) {
			settings.alt_svc_port = 443;
			settings.alt_svc_max_age = 60;
		}
		settings.alt_svc = (i != 2);

		ServedOptions options;
		(void) memset (&options, 0, sizeof (ServedOptions));
		options.settings = &settings;

		ServedTest test;
		served_start (&test, &options);

		char text[4096];
		served_tcp_get (test.port, text, sizeof (text));
		test_check_ptr (strstr (text, "hello from cerver"));

		char expected[SERVED_TEXT_SIZE];
		(void) snprintf (
			expected, sizeof (expected), "\r\nalt-svc: h3=\":%u\"; ma=%u\r\n",
			(unsigned int) (i ? 443 : test.port), i ? 60u : (unsigned int) HTTP3_DEFAULT_ALT_SVC_MAX_AGE
		);
		if (i == 2) test_check_null_ptr (strcasestr (text, "alt-svc"));
		else test_check_ptr (strcasestr (text, expected));

		served_stop (&test);
	}

}

// each listener says its own port
static void test_served_second (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.second = true;

	ServedTest test;
	served_start (&test, &options);
	for (unsigned int i = 0; i < 2; i++) {
		const u16 port = (u16) (test.port + i);
		char text[4096];
		served_tcp_get (port, text, sizeof (text));
		char expected[SERVED_TEXT_SIZE];
		(void) snprintf (expected, sizeof (expected), "\r\nalt-svc: h3=\":%u\";", (unsigned int) port);
		test_check_ptr (strcasestr (text, expected));

		H3Client *client = h3_client_create (port);
		H3Exchange *exchange = served_get (client, "/h3/text");
		h3_client_wait (client);
		served_check_text (exchange, "hello from cerver");
		h3_client_delete (client);
	}
	served_stop (&test);

}

// without TLS, or with its port taken, the cerver goes on with its other protocols
static void test_served_without (void) {

	for (unsigned int i = 0; i < 2; i++) {
		int taken = -1;
		if (i) {
			taken = socket (AF_INET, SOCK_DGRAM, 0);
			struct sockaddr_in address;
			(void) memset (&address, 0, sizeof (struct sockaddr_in));
			address.sin_family = AF_INET;
			address.sin_addr.s_addr = htonl (INADDR_ANY);
			address.sin_port = htons (served_port);
			test_check_int_eq (bind (taken, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);
		}

		ServedOptions options;
		(void) memset (&options, 0, sizeof (ServedOptions));
		options.clear = !i;
		options.without = true;

		ServedTest test;
		served_start (&test, &options);

		int fd = -1;
		int connected = -1;
		for (unsigned int round = 0; (round < SERVED_WAIT_ROUNDS) && connected; round++) {
			if (fd > -1) (void) close (fd);
			fd = socket (AF_INET, SOCK_STREAM, 0);
			struct sockaddr_in address;
			(void) memset (&address, 0, sizeof (struct sockaddr_in));
			address.sin_family = AF_INET;
			address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
			address.sin_port = htons (test.port);
			connected = connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in));
			if (connected) (void) usleep (SERVED_WAIT_MILLISECONDS * 1000);
		}
		test_check_int_eq (connected, 0, NULL);

		// the answers of TCP do not say that it has HTTP/3
		if (!i) {
			static const char request[] = "GET /h3/text HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
			char text[4096] = { 0 };
			size_t length = 0;
			ssize_t received = 1;
			test_check_true (send (fd, request, sizeof (request) - 1, MSG_NOSIGNAL) == (ssize_t) (sizeof (request) - 1));
			while (received > 0) {
				received = recv (fd, text + length, sizeof (text) - 1 - length, 0);
				if (received > 0) length += (size_t) received;
			}
			test_check_ptr (strstr (text, "hello from cerver"));
			test_check_null_ptr (strcasestr (text, "alt-svc"));
		}

		(void) close (fd);
		if (taken > -1) (void) close (taken);
		served_stop (&test);
	}

}

void http3_tests_served (const TestCertificates *certificates) {

	(void) printf ("Testing HTTP/3 in a cerver...\n");

	served_certificates = certificates;
	served_data ();
	h3_client_context_create (certificates, false);

	test_run (test_served_settings);
	test_run (test_served_responses);
	test_run (test_served_uploads);
	test_run (test_served_buffered);
	test_run (test_served_held);
	test_run (test_served_parameters);
	test_run (test_served_late_route);
	test_run (test_served_fields);
	test_run (test_served_verdict);
	test_run (test_served_share);
	test_run (test_served_short);
	test_run (test_served_many);
	test_run (test_served_deferred);
	test_run (test_served_priority);
	test_run (test_served_leaves);
	test_run (test_served_certificate);
	test_run (test_served_expired);
	test_run (test_served_abuse);
	test_run (test_served_abuse_window);
	test_run (test_served_control);
	test_run (test_served_unknown_streams);
	test_run (test_served_late);
	test_run (test_served_slow);
	test_run (test_served_slow_gateway);
	test_run (test_served_drip_gateway);
	test_run (test_served_deadlines);
	test_run (test_served_readers);
	test_run (test_served_readers_connection);
	test_run (test_served_readers_files);
	test_run (test_served_videos);
	test_run (test_served_files_closed);
	test_run (test_served_pressure_priority);
	test_run (test_served_pressure_silent);
	test_run (test_served_pressure_healthy);
	test_run (test_served_pressure_far);
	test_run (test_served_pressure_unconfirmed);
	test_run (test_served_pressure_drip);
	test_run (test_served_pressure_drip_enough);
	test_run (test_served_pressure_drip_one);
	test_run (test_served_renew);
	test_run (test_served_renew_off);
	test_run (test_served_renew_whole);
	test_run (test_served_renew_whole_off);
	test_run (test_served_pressure_steps);
	test_run (test_served_pressure_steps_stopped);
	test_run (test_served_pressure_late);
	test_run (test_served_late_whole);
	test_run (test_served_late_head);
	test_run (test_served_gateway);
	test_run (test_served_failures);
	test_run (test_served_end);
	test_run (test_served_end_rests);
	test_run (test_served_end_late_rests);
	test_run (test_served_end_waits);
	test_run (test_served_end_answers);
	test_run (test_served_end_confirms);
	test_run (test_served_limit);
	test_run (test_served_reload);
	test_run (test_served_alt_svc);
	test_run (test_served_second);
	test_run (test_served_without);

	http3_tests_tunnel ();
	http3_tests_body ();

	h3_client_context_delete ();
	served_data_end ();

}

#pragma endregion
