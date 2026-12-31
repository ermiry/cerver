#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/compression/deflate.h>
#include <cerver/compression/gzip.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/events/events.h>

#include <cerver/http/clients/client.h>
#include "cerver/http/clients/internal.h"
#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/method.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "../../handler.h"
#include "../../test.h"
#include "../../tls/tls.h"
#include "../http.h"

// the client that follows redirections and decompresses gzip, against cervers that answer what each test says, in
// HTTP/1.1 and in HTTP/2, in clear text and with TLS

#define FOLLOW_PORT_BASE					7480
#define FOLLOW_THREADS						4
#define FOLLOW_QUEUE_SIZE					64
#define FOLLOW_DRAIN_TIMEOUT				1

#define FOLLOW_WAIT							20
#define FOLLOW_POLL							20
#define FOLLOW_URL_SIZE						256
#define FOLLOW_ECHO_SIZE					512

#define FOLLOW_MOVES						4
#define FOLLOW_REDIRECTS					3

#define FOLLOW_CONTENT_SIZE					((size_t) 300 * 1024 + 11)
#define FOLLOW_BOMB_SIZE					((size_t) 8 * 1024 * 1024)
#define FOLLOW_BOMB_LIMIT					((size_t) 1024 * 1024)
#define FOLLOW_GZIP_END						8
#define FOLLOW_GZIP_PIECE					((size_t) 16 * 1024)
#define FOLLOW_SMALL						"some content, some content, some content"

#define FOLLOW_STATUS_OK					200
#define FOLLOW_STATUS_MOVED					301
#define FOLLOW_STATUS_FOUND					302
#define FOLLOW_STATUS_SEE_OTHER				303
#define FOLLOW_STATUS_TEMPORARY				307
#define FOLLOW_STATUS_PERMANENT				308

#define FOLLOW_ECHO							"/follow/echo"
#define FOLLOW_HOST							"other.cerver.test"

// a request that never gets anywhere, and the times that it is stopped
#define FOLLOW_ENDLESS						1000000
#define FOLLOW_STOPS						200
#define FOLLOW_STOP_STEP					37
#define FOLLOW_TIMEOUT						60

// more bytes than what the sockets of a server that does not read hold
#define FOLLOW_STUCK_SIZE					((size_t) 16 * 1024 * 1024)
#define FOLLOW_PIECE_SIZE					((size_t) 16 * 1024)

typedef struct FollowServer {

	Cerver *cerver;
	u16 port;

	pthread_t thread;

} FollowServer;

// where /follow/move/:id goes, set by a test before its requests
typedef struct FollowMove {

	unsigned int status;
	char location[FOLLOW_URL_SIZE];

} FollowMove;

// what the tests set and the handlers read, in other threads
static pthread_mutex_t follow_mutex = PTHREAD_MUTEX_INITIALIZER;

static FollowMove follow_moves[FOLLOW_MOVES];

static unsigned int follow_n_moves = 0;

// the body of /follow/packed and its coding
static u8 *follow_packed = NULL;
static size_t follow_packed_length = 0;
static const char *follow_coding = NULL;

static unsigned int follow_port = FOLLOW_PORT_BASE;

static CerverEventsBackend follow_backend = CERVER_EVENTS_BACKEND_EPOLL;

static TestCertificates follow_certificates;

static bool follow_secure = false;
static bool follow_http2 = false;

static const char *follow_body_headers[] = {
	"Content-Digest", "Content-Location", "Content-MD5", "Digest", "Last-Modified", "Repr-Digest"
};

#define FOLLOW_BODY_HEADERS					(sizeof (follow_body_headers) / sizeof (const char *))

#pragma region server

static const char *follow_text (const CerverHttpView view) {

	return view.length ? view.data : "-";

}

static int follow_length (const CerverHttpView view) {

	return view.length ? (int) view.length : 1;

}

// what arrived: its method, the headers that a redirection can change and its body
static void follow_echo_handler (CerverHttpContext *context) {

	const CerverHttpView authorization = cerver_http_request_header_with_name (context, "Authorization");
	const CerverHttpView cookie = cerver_http_request_header_with_name (context, "Cookie");
	const CerverHttpView other = cerver_http_request_header_with_name (context, "X-Other");
	const CerverHttpView type = cerver_http_request_header_with_name (context, "Content-Type");
	const CerverHttpView language = cerver_http_request_header_with_name (context, "Content-Language");
	const CerverHttpView accepts = cerver_http_request_header_with_name (context, "Accept-Encoding");
	const CerverHttpView body = cerver_http_request_body (context);

	// what says something of a body does not go on without it
	for (size_t idx = 0; !body.length && (idx < FOLLOW_BODY_HEADERS); idx++) {
		test_check_null_ptr (cerver_http_request_header_with_name (context, follow_body_headers[idx]).data);
	}

	char echo[FOLLOW_ECHO_SIZE] = { 0 };
	const int length = snprintf (
		echo, sizeof (echo), "%s|%.*s|%.*s|%.*s|%.*s|%.*s|%.*s|%.*s",
		cerver_http_method_to_string (cerver_http_request_method (context)),
		follow_length (authorization), follow_text (authorization),
		follow_length (cookie), follow_text (cookie),
		follow_length (other), follow_text (other),
		follow_length (type), follow_text (type),
		follow_length (language), follow_text (language),
		follow_length (accepts), follow_text (accepts),
		follow_length (body), follow_text (body)
	);

	(void) cerver_http_response_send (context, echo, (size_t) length);

}

static void follow_host_handler (CerverHttpContext *context) {

	const CerverHttpView host = cerver_http_request_header_with_name (context, "Host");

	(void) cerver_http_response_send (context, follow_text (host), (size_t) follow_length (host));

}

static void follow_move_handler (CerverHttpContext *context) {

	const CerverHttpView id = cerver_http_request_param (context, "id");

	(void) pthread_mutex_lock (&follow_mutex);
	const FollowMove move = follow_moves[(unsigned int) (id.data[0] - '0') % FOLLOW_MOVES];
	(void) pthread_mutex_unlock (&follow_mutex);

	test_counter_add (&follow_n_moves);

	cerver_http_response_set_status (context, (CerverHttpStatus) move.status);

	if (move.location[0]) {
		test_check_unsigned_eq (cerver_http_response_set_header_with_name (context, "Location", move.location), 0, NULL);
	}

	(void) cerver_http_response_send (context, "moved", strlen ("moved"));

}

static void follow_packed_handler (CerverHttpContext *context) {

	(void) pthread_mutex_lock (&follow_mutex);

	if (follow_coding) {
		test_check_unsigned_eq (
			cerver_http_response_set_header_with_name (context, "Content-Encoding", follow_coding), 0, NULL
		);
	}

	(void) cerver_http_response_send (context, follow_packed, follow_packed_length);

	(void) pthread_mutex_unlock (&follow_mutex);

}

static void *follow_server_thread (void *server_ptr) {

	FollowServer *server = (FollowServer *) server_ptr;

	test_check_start (cerver_start (server->cerver));

	return NULL;

}

static void follow_server_wait (const FollowServer *server) {

	bool listening = false;

	const double deadline = test_wait_now () + (FOLLOW_WAIT * test_time_scale ());
	while (!listening && (test_wait_now () < deadline)) {
		const int fd = socket (AF_INET, SOCK_STREAM, 0);

		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (address));
		address.sin_family = AF_INET;
		address.sin_port = htons (server->port);
		address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

		listening = !connect (fd, (const struct sockaddr *) &address, sizeof (address));

		(void) close (fd);

		if (!listening) (void) usleep (FOLLOW_POLL * 1000);
	}

	test_check_true (listening);

}

static FollowServer *follow_server_start (const bool secure) {

	FollowServer *server = (FollowServer *) calloc (1, sizeof (FollowServer));
	test_check_ptr (server);

	server->port = (u16) follow_port++;

	Cerver *cerver = cerver_create_web ("client-follow-cerver", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);

	cerver_set_thpool_n_threads (cerver, FOLLOW_THREADS);
	cerver_set_thpool_queue_size (cerver, FOLLOW_QUEUE_SIZE);
	cerver_set_drain_timeout (cerver, FOLLOW_DRAIN_TIMEOUT);

	if (secure) {
		TlsSettings *settings = tls_settings_create ();
		test_check_ptr (settings);

		test_check_unsigned_eq (
			tls_settings_add_certificate (settings, follow_certificates.server_chain, follow_certificates.server_key), 0, NULL
		);

		test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);
	}

	CerverHttp *http_cerver = cerver_http_get (cerver);

	if (follow_http2) test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "follow");
	test_check_ptr (group);

	static const CerverHttpMethod methods[] = { REQUEST_METHOD_GET, REQUEST_METHOD_POST, REQUEST_METHOD_PUT };

	for (size_t idx = 0; idx < (sizeof (methods) / sizeof (methods[0])); idx++) {
		test_check_ptr (cerver_http_group_route_add (group, methods[idx], "echo", follow_echo_handler));
		test_check_ptr (cerver_http_group_route_add (group, methods[idx], "move/:id", follow_move_handler));
	}

	test_check_ptr (cerver_http_group_get (group, "packed", follow_packed_handler));
	test_check_ptr (cerver_http_group_get (group, "host", follow_host_handler));

	server->cerver = cerver;

	test_check_int_eq (pthread_create (&server->thread, NULL, follow_server_thread, server), 0, NULL);

	follow_server_wait (server);

	return server;

}

static void follow_server_stop (FollowServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	(void) pthread_join (server->thread, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

static void follow_move (const unsigned int id, const unsigned int status, const char *location) {

	(void) pthread_mutex_lock (&follow_mutex);

	follow_moves[id].status = status;
	(void) snprintf (follow_moves[id].location, FOLLOW_URL_SIZE, "%s", location);

	(void) pthread_mutex_unlock (&follow_mutex);

}

// what /follow/packed answers is a copy of some bytes
static void follow_pack (const void *data, const size_t length, const char *coding) {

	(void) pthread_mutex_lock (&follow_mutex);

	free (follow_packed);

	follow_packed = (u8 *) malloc (length ? length : 1);
	test_check_ptr (follow_packed);

	(void) memcpy (follow_packed, data, length);
	follow_packed_length = length;
	follow_coding = coding;

	(void) pthread_mutex_unlock (&follow_mutex);

}

// a gzip member of some content, released by its caller
static u8 *follow_gzip (const void *content, const size_t length, size_t *packed_length) {

	const size_t size = cerver_gzip_bound (length);

	u8 *packed = (u8 *) malloc (size);
	test_check_ptr (packed);

	test_check_true (cerver_gzip_compress (content, length, CERVER_DEFLATE_MAX_LEVEL, packed, size, packed_length));

	return packed;

}

// text that compresses, but not to nothing
static char *follow_content (const size_t length) {

	char *content = (char *) malloc (length);
	test_check_ptr (content);

	for (size_t idx = 0; idx < length; idx++) content[idx] = (char) ('a' + (((idx * idx) / 7) % 23));

	return content;

}

#pragma endregion

#pragma region client

// what the handlers of a request saw
typedef struct FollowRun {

	unsigned int heads;
	unsigned int pieces;
	unsigned int done;

	unsigned int status;
	char *content;
	size_t length;
	size_t size;

	CerverHttpClientError error;

} FollowRun;

static CerverHttpClient *follow_client (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (follow_backend);
	test_check_ptr (client);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_set_ca (settings, follow_certificates.authority, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_set_tls (client, settings), 0, NULL);
	tls_settings_delete (settings);

	if (follow_http2 && !follow_secure) {
		cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	}

	return client;

}

static const char *follow_url (const bool secure, const u16 port, const char *path) {

	static __thread char url[FOLLOW_URL_SIZE];

	(void) snprintf (url, sizeof (url), "%s://127.0.0.1:%u%s", secure ? "https" : "http", (unsigned int) port, path);

	return url;

}

static CerverHttpClientRequest *follow_request (
	CerverHttpClient *client, const FollowServer *server, const CerverHttpMethod method, const char *path
) {

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, method, follow_url (follow_secure, server->port, path)
	);
	test_check_ptr (request);

	return request;

}

static const CerverHttpClientResponse *follow_perform (
	CerverHttpClientRequest *request, const CerverHttpClientError error, const unsigned int status
) {

	test_check_unsigned_eq (cerver_http_client_request_perform (request), 0, NULL);

	const CerverHttpClientResponse *response = cerver_http_client_request_response (request);
	test_check_ptr (response);

	test_check_str_eq (
		cerver_http_client_error_to_string (cerver_http_client_response_error (response)),
		cerver_http_client_error_to_string (error), NULL
	);

	if (status) test_check_unsigned_eq (cerver_http_client_response_status (response), status, NULL);

	const CerverHttpClientProtocol protocol = follow_http2 ?
		CERVER_HTTP_CLIENT_PROTOCOL_HTTP2 : CERVER_HTTP_CLIENT_PROTOCOL_HTTP1;
	test_check_unsigned_eq (cerver_http_client_response_protocol (response), protocol, NULL);

	return response;

}

static void follow_body_is (const CerverHttpClientResponse *response, const void *content, const size_t length) {

	const CerverHttpView body = cerver_http_client_response_body (response);

	test_check_unsigned_eq (body.length, length, NULL);
	test_check (!length || !memcmp (body.data, content, length), "the body is other one");

}

static void follow_echo_is (CerverHttpClientRequest *request, const char *expected) {

	const CerverHttpClientResponse *response = follow_perform (
		request, CERVER_HTTP_CLIENT_ERROR_NONE, FOLLOW_STATUS_OK
	);

	test_check_str_eq (cerver_http_client_response_body (response).data, expected, NULL);

	cerver_http_client_request_delete (request);

}

static bool follow_on_head (const CerverHttpClientResponse *response, void *run_ptr) {

	FollowRun *run = (FollowRun *) run_ptr;

	run->status = cerver_http_client_response_status (response);

	test_counter_add (&run->heads);

	return true;

}

static bool follow_on_body (
	const CerverHttpClientResponse *response, const void *piece, const size_t length, void *run_ptr
) {

	FollowRun *run = (FollowRun *) run_ptr;

	(void) response;

	test_check (length && (length <= (run->size - run->length)), "there are too many bytes");

	(void) memcpy (run->content + run->length, piece, length);
	run->length += length;

	test_counter_add (&run->pieces);

	return true;

}

static void follow_on_done (const CerverHttpClientResponse *response, void *run_ptr) {

	FollowRun *run = (FollowRun *) run_ptr;

	run->error = cerver_http_client_response_error (response);

	test_counter_add (&run->done);

}

static void follow_run (CerverHttpClientRequest *request, FollowRun *run, const CerverHttpClientError error) {

	cerver_http_client_request_set_head_handler (request, follow_on_head);
	cerver_http_client_request_set_body_handler (request, follow_on_body);

	test_check_unsigned_eq (cerver_http_client_request_send (request, follow_on_done, run), 0, NULL);

	test_check_unsigned_eq (test_wait_counter (&run->done, 1, FOLLOW_WAIT * test_time_scale ()), 1, "it did not end");

	test_check_str_eq (
		cerver_http_client_error_to_string (run->error), cerver_http_client_error_to_string (error), NULL
	);

}

#pragma endregion

#pragma region redirections

// nothing is followed by a client that was not told to, and what can not be followed is a response
static void test_follow_given (void) {

	FollowServer *server = follow_server_start (follow_secure);
	CerverHttpClient *client = follow_client ();

	cerver_http_client_set_max_redirects (NULL, FOLLOW_REDIRECTS);
	cerver_http_client_set_gzip (NULL, true);

	follow_move (0, FOLLOW_STATUS_FOUND, FOLLOW_ECHO);

	CerverHttpClientRequest *request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0");
	follow_body_is (follow_perform (request, CERVER_HTTP_CLIENT_ERROR_NONE, FOLLOW_STATUS_FOUND), "moved", strlen ("moved"));
	cerver_http_client_request_delete (request);

	cerver_http_client_delete (client);

	client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	// one of https never goes on in clear text
	char clear[FOLLOW_URL_SIZE] = { 0 };
	(void) snprintf (clear, sizeof (clear), "%s", follow_url (false, server->port, FOLLOW_ECHO));

	const char *places[] = {
		"", "ftp://127.0.0.1/file", "mailto:someone", "http://", "https://user@127.0.0.1/", "http://user:key@127.0.0.1/",
		follow_secure ? clear : ""
	};

	for (size_t idx = 0; idx < (sizeof (places) / sizeof (places[0])); idx++) {
		follow_move (0, FOLLOW_STATUS_FOUND, places[idx]);

		request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0");
		follow_body_is (
			follow_perform (request, CERVER_HTTP_CLIENT_ERROR_NONE, FOLLOW_STATUS_FOUND), "moved", strlen ("moved")
		);
		cerver_http_client_request_delete (request);
	}

	// other status with a Location is not a redirection
	follow_move (0, FOLLOW_STATUS_OK, FOLLOW_ECHO);
	request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0");
	follow_body_is (follow_perform (request, CERVER_HTTP_CLIENT_ERROR_NONE, FOLLOW_STATUS_OK), "moved", strlen ("moved"));
	cerver_http_client_request_delete (request);

	cerver_http_client_delete (client);
	follow_server_stop (server);

}

static void test_follow_methods (void) {

	static const struct {
		CerverHttpMethod method; unsigned int status; const char *expected;
	} cases[] = {
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_FOUND, "GET|-|-|-|text/plain|es|-|the body" },
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_SEE_OTHER, "GET|-|-|-|-|-|-|-" },
		{ REQUEST_METHOD_POST, FOLLOW_STATUS_MOVED, "GET|-|-|-|-|-|-|-" },
		{ REQUEST_METHOD_POST, FOLLOW_STATUS_FOUND, "GET|-|-|-|-|-|-|-" },
		{ REQUEST_METHOD_POST, FOLLOW_STATUS_SEE_OTHER, "GET|-|-|-|-|-|-|-" },
		{ REQUEST_METHOD_POST, FOLLOW_STATUS_TEMPORARY, "POST|-|-|-|text/plain|es|-|the body" },
		{ REQUEST_METHOD_POST, FOLLOW_STATUS_PERMANENT, "POST|-|-|-|text/plain|es|-|the body" },
		{ REQUEST_METHOD_PUT, FOLLOW_STATUS_FOUND, "PUT|-|-|-|text/plain|es|-|the body" },
		{ REQUEST_METHOD_PUT, FOLLOW_STATUS_SEE_OTHER, "GET|-|-|-|-|-|-|-" }
	};

	FollowServer *server = follow_server_start (follow_secure);
	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	for (size_t idx = 0; idx < (sizeof (cases) / sizeof (cases[0])); idx++) {
		follow_move (0, cases[idx].status, FOLLOW_ECHO);

		CerverHttpClientRequest *request = follow_request (client, server, cases[idx].method, "/follow/move/0");

		test_check_unsigned_eq (
			cerver_http_client_request_set_body (request, "text/plain", "the body", strlen ("the body")), 0, NULL
		);
		test_check_unsigned_eq (cerver_http_client_request_add_header (request, "Content-Language", "es"), 0, NULL);

		for (size_t header = 0; header < FOLLOW_BODY_HEADERS; header++) {
			test_check_unsigned_eq (
				cerver_http_client_request_add_header (request, follow_body_headers[header], "value"), 0, NULL
			);
		}

		follow_echo_is (request, cases[idx].expected);
	}

	follow_move (0, FOLLOW_STATUS_MOVED, FOLLOW_ECHO);
	follow_echo_is (follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0"), "GET|-|-|-|-|-|-|-");

	// all of them went by the same connection
	test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);

	cerver_http_client_delete (client);
	follow_server_stop (server);

}

// the places of a Location that are not a whole url, from /follow/move/0
static void test_follow_places (void) {

	static const char *places[] = {
		"/follow/echo", "/follow/echo#part", "/follow/echo?a=1", "../echo", "../../follow/./echo", "./../echo",
		"/../../follow/x/../echo", "../echo?to=/../a", "../move/../echo"
	};

	FollowServer *server = follow_server_start (follow_secure);
	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	for (size_t idx = 0; idx < (sizeof (places) / sizeof (places[0])); idx++) {
		follow_move (0, FOLLOW_STATUS_FOUND, places[idx]);

		follow_echo_is (
			follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0?q=/a/b"), "GET|-|-|-|-|-|-|-"
		);
	}

	// the same server without its scheme, and a relative one that stays in its directory
	char place[FOLLOW_URL_SIZE] = { 0 };
	(void) snprintf (place, sizeof (place), "//127.0.0.1:%u%s", (unsigned int) server->port, FOLLOW_ECHO);
	follow_move (1, FOLLOW_STATUS_FOUND, place);
	follow_move (0, FOLLOW_STATUS_FOUND, "1");

	follow_echo_is (follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0"), "GET|-|-|-|-|-|-|-");

	// only the query or the fragment changes: it is the same place, until its client has enough
	static const char *same[] = { "?again", "#part" };

	for (size_t idx = 0; idx < (sizeof (same) / sizeof (same[0])); idx++) {
		follow_move (0, FOLLOW_STATUS_FOUND, same[idx]);

		CerverHttpClientRequest *request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0?q=/a/b");
		(void) follow_perform (request, CERVER_HTTP_CLIENT_ERROR_REDIRECTS, FOLLOW_STATUS_FOUND);
		cerver_http_client_request_delete (request);
	}

	cerver_http_client_delete (client);
	follow_server_stop (server);

}

static void test_follow_limit (void) {

	FollowServer *server = follow_server_start (follow_secure);
	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	follow_move (0, FOLLOW_STATUS_FOUND, "/follow/move/1");
	follow_move (1, FOLLOW_STATUS_FOUND, "/follow/move/2");
	follow_move (2, FOLLOW_STATUS_FOUND, FOLLOW_ECHO);

	follow_echo_is (follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0"), "GET|-|-|-|-|-|-|-");

	follow_move (2, FOLLOW_STATUS_FOUND, "/follow/move/3");
	follow_move (3, FOLLOW_STATUS_FOUND, FOLLOW_ECHO);

	const unsigned int before = __atomic_load_n (&follow_n_moves, __ATOMIC_SEQ_CST);

	// its handlers are not told of any of them
	char content[1] = { 0 };
	FollowRun run;
	(void) memset (&run, 0, sizeof (run));
	run.content = content;

	follow_run (
		follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0"), &run, CERVER_HTTP_CLIENT_ERROR_REDIRECTS
	);

	test_check_unsigned_eq (run.heads, 0, NULL);
	test_check_unsigned_eq (run.pieces, 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&follow_n_moves, __ATOMIC_SEQ_CST), before + FOLLOW_REDIRECTS + 1, NULL);

	cerver_http_client_delete (client);
	follow_server_stop (server);

}

// the head and the body of the last response are the only ones that the handlers see
static void test_follow_handlers (void) {

	FollowServer *server = follow_server_start (follow_secure);
	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	follow_move (0, FOLLOW_STATUS_FOUND, FOLLOW_ECHO);

	char content[FOLLOW_ECHO_SIZE] = { 0 };
	FollowRun run;
	(void) memset (&run, 0, sizeof (run));
	run.content = content;
	run.size = sizeof (content) - 1;

	follow_run (follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0"), &run, CERVER_HTTP_CLIENT_ERROR_NONE);

	test_check_unsigned_eq (run.heads, 1, NULL);
	test_check_unsigned_eq (run.status, FOLLOW_STATUS_OK, NULL);
	test_check_str_eq (content, "GET|-|-|-|-|-|-|-", NULL);

	cerver_http_client_delete (client);
	follow_server_stop (server);

}

static CerverHttpClientRequest *follow_private_request (CerverHttpClient *client, const FollowServer *server) {

	CerverHttpClientRequest *request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0");

	test_check_unsigned_eq (cerver_http_client_request_add_header (request, "authorization", "Bearer a"), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_add_header (request, "X-Other", "other"), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_add_header (request, "Cookie", "b=c"), 0, NULL);

	return request;

}

// what a request has for a server is not told to other one
static void test_follow_private (void) {

	FollowServer *server = follow_server_start (follow_secure);
	FollowServer *other = follow_server_start (follow_secure);

	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	follow_move (0, FOLLOW_STATUS_FOUND, FOLLOW_ECHO);
	follow_echo_is (follow_private_request (client, server), "GET|Bearer a|b=c|other|-|-|-|-");

	follow_move (0, FOLLOW_STATUS_FOUND, follow_url (follow_secure, other->port, FOLLOW_ECHO));
	follow_echo_is (follow_private_request (client, server), "GET|-|-|other|-|-|-|-");

	// they do not come back with the first server
	follow_move (0, FOLLOW_STATUS_FOUND, follow_url (follow_secure, other->port, "/follow/move/1"));
	follow_move (1, FOLLOW_STATUS_FOUND, follow_url (follow_secure, server->port, FOLLOW_ECHO));
	follow_echo_is (follow_private_request (client, server), "GET|-|-|other|-|-|-|-");

	cerver_http_client_delete (client);
	follow_server_stop (other);
	follow_server_stop (server);

}

// any other header and the body go to other server, with what the application wrote in them
static void test_follow_shared (void) {

	static const unsigned int statuses[] = { FOLLOW_STATUS_TEMPORARY, FOLLOW_STATUS_PERMANENT };

	FollowServer *server = follow_server_start (follow_secure);
	FollowServer *other = follow_server_start (follow_secure);

	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	for (size_t idx = 0; idx < (sizeof (statuses) / sizeof (unsigned int)); idx++) {
		CerverHttpClientRequest *request = follow_request (client, server, REQUEST_METHOD_POST, "/follow/move/0");

		test_check_unsigned_eq (cerver_http_client_request_add_header (request, "Authorization", "Bearer a"), 0, NULL);
		test_check_unsigned_eq (cerver_http_client_request_add_header (request, "X-Other", "key"), 0, NULL);
		test_check_unsigned_eq (
			cerver_http_client_request_set_body (request, "text/plain", "the body", strlen ("the body")), 0, NULL
		);

		follow_move (0, statuses[idx], follow_url (follow_secure, other->port, FOLLOW_ECHO));
		follow_echo_is (request, "POST|-|-|key|text/plain|-|-|the body");
	}

	cerver_http_client_delete (client);
	follow_server_stop (other);
	follow_server_stop (server);

}

static CerverHttpClientRequest *follow_host_request (CerverHttpClient *client, const FollowServer *server) {

	CerverHttpClientRequest *request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0");

	test_check_true (http_client_request_set_host (request, FOLLOW_HOST, strlen (FOLLOW_HOST)));

	return request;

}

// a Host that was set is what a server is told, not where it is: a place without a server is in the one that answered,
// and other server gets its own
static void test_follow_host (void) {

	FollowServer *server = follow_server_start (follow_secure);
	FollowServer *other = follow_server_start (follow_secure);

	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	follow_move (0, FOLLOW_STATUS_FOUND, "/follow/host");
	follow_echo_is (follow_host_request (client, server), FOLLOW_HOST);

	char expected[FOLLOW_URL_SIZE] = { 0 };
	(void) snprintf (expected, sizeof (expected), "127.0.0.1:%u", (unsigned int) other->port);

	follow_move (0, FOLLOW_STATUS_FOUND, follow_url (follow_secure, other->port, "/follow/host"));
	follow_echo_is (follow_host_request (client, server), expected);

	cerver_http_client_delete (client);
	follow_server_stop (other);
	follow_server_stop (server);

}

// a request in clear text goes on with TLS
static void test_follow_secure (void) {

	FollowServer *server = follow_server_start (false);
	FollowServer *other = follow_server_start (true);

	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	follow_move (0, FOLLOW_STATUS_PERMANENT, follow_url (true, other->port, FOLLOW_ECHO));
	follow_echo_is (follow_private_request (client, server), "GET|-|-|other|-|-|-|-");

	// its server is not there: the error is the one of the last place
	follow_server_stop (other);

	CerverHttpClientRequest *request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0");
	(void) follow_perform (request, CERVER_HTTP_CLIENT_ERROR_CONNECT, 0);
	cerver_http_client_request_delete (request);

	cerver_http_client_delete (client);
	follow_server_stop (server);

}

// the bytes of a body in pieces are not kept: only a redirection that does not need them is followed
static void test_follow_stream (void) {

	FollowServer *server = follow_server_start (follow_secure);
	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	static const struct { CerverHttpMethod method; unsigned int status; } cases[] = {
		{ REQUEST_METHOD_POST, FOLLOW_STATUS_SEE_OTHER },
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_SEE_OTHER },
		{ REQUEST_METHOD_POST, FOLLOW_STATUS_TEMPORARY }
	};

	for (size_t idx = 0; idx < (sizeof (cases) / sizeof (cases[0])); idx++) {
		follow_move (0, cases[idx].status, FOLLOW_ECHO);

		CerverHttpClientRequest *request = follow_request (client, server, cases[idx].method, "/follow/move/0");

		test_check_unsigned_eq (
			cerver_http_client_request_set_body_stream (request, "text/plain", strlen ("the body"), NULL), 0, NULL
		);
		test_check_unsigned_eq (
			cerver_http_client_request_write (request, "the body", strlen ("the body")), CERVER_HTTP_CLIENT_WRITE_DONE, NULL
		);
		test_check_unsigned_eq (cerver_http_client_request_write_end (request), 0, NULL);

		if (cases[idx].status == FOLLOW_STATUS_SEE_OTHER) {
			follow_echo_is (request, "GET|-|-|-|-|-|-|-");
		}

		else {
			(void) follow_perform (request, CERVER_HTTP_CLIENT_ERROR_NONE, FOLLOW_STATUS_TEMPORARY);
			cerver_http_client_request_delete (request);
		}
	}

	cerver_http_client_delete (client);
	follow_server_stop (server);

}

// a request that goes from a place to other one is cancelled in any moment, runs out of time, and loses its client
static void test_follow_stop (void) {

	FollowServer *server = follow_server_start (follow_secure);
	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_ENDLESS);

	follow_move (0, FOLLOW_STATUS_FOUND, "/follow/move/1");
	follow_move (1, FOLLOW_STATUS_FOUND, "/follow/move/0");

	FollowRun *runs = (FollowRun *) calloc (FOLLOW_STOPS, sizeof (FollowRun));
	test_check_ptr (runs);

	for (unsigned int idx = 0; idx < FOLLOW_STOPS; idx++) {
		CerverHttpClientRequest *request = cerver_http_client_request_reference (
			follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0")
		);

		test_check_unsigned_eq (cerver_http_client_request_send (request, follow_on_done, &runs[idx]), 0, NULL);

		(void) usleep (idx * FOLLOW_STOP_STEP);

		cerver_http_client_request_cancel (request);

		test_check_unsigned_eq (
			test_wait_counter (&runs[idx].done, 1, FOLLOW_WAIT * test_time_scale ()), 1, "it was not cancelled"
		);
		test_check_unsigned_eq (runs[idx].error, CERVER_HTTP_CLIENT_ERROR_CANCELLED, NULL);

		cerver_http_client_request_release (request);
	}

	CerverHttpClientRequest *request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0");
	cerver_http_client_request_set_timeout (request, FOLLOW_TIMEOUT);
	(void) follow_perform (request, CERVER_HTTP_CLIENT_ERROR_TIMEOUT, 0);
	cerver_http_client_request_delete (request);

	FollowRun last;
	(void) memset (&last, 0, sizeof (last));
	request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0");
	test_check_unsigned_eq (cerver_http_client_request_send (request, follow_on_done, &last), 0, NULL);
	(void) usleep (FOLLOW_TIMEOUT * 1000);

	cerver_http_client_delete (client);

	test_check_unsigned_eq (__atomic_load_n (&last.done, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (last.error, CERVER_HTTP_CLIENT_ERROR_STOPPED, NULL);

	for (unsigned int idx = 0; idx < FOLLOW_STOPS; idx++) test_check_unsigned_eq (runs[idx].done, 1, NULL);

	free (runs);

	follow_server_stop (server);

}

#pragma endregion

#pragma region script

// a server of HTTP/1.1 that answers the head of its first connection without its body, that it never reads, and the
// one of the second with a body that ends with it
typedef struct FollowScript {

	int listen_fd;
	u16 port;
	pthread_t thread;

	const u8 *packed;
	size_t length;

} FollowScript;

static void follow_script_head (const int fd) {

	char head[FOLLOW_ECHO_SIZE] = { 0 };
	size_t length = 0;

	// the body can come with it
	while (!memmem (head, length, "\r\n\r\n", 4)) {
		const ssize_t read = recv (fd, head + length, sizeof (head) - length, 0);
		test_check_true (read > 0);

		length += (size_t) read;
	}

}

static void *follow_script_thread (void *script_ptr) {

	const FollowScript *script = (const FollowScript *) script_ptr;

	static const char moved[] = "HTTP/1.1 303 See Other\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n";
	static const char packed[] = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nConnection: close\r\n\r\n";

	const int first = accept (script->listen_fd, NULL, NULL);
	test_check_true (first > -1);
	follow_script_head (first);

	// its client has the sockets full by now
	(void) usleep (FOLLOW_TIMEOUT * 1000);
	test_check_int_eq (send (first, moved, sizeof (moved) - 1, MSG_NOSIGNAL), (ssize_t) sizeof (moved) - 1, NULL);

	const int second = accept (script->listen_fd, NULL, NULL);
	test_check_true (second > -1);
	follow_script_head (second);

	test_check_int_eq (send (second, packed, sizeof (packed) - 1, MSG_NOSIGNAL), (ssize_t) sizeof (packed) - 1, NULL);
	test_check_int_eq (send (second, script->packed, script->length, MSG_NOSIGNAL), (ssize_t) script->length, NULL);

	(void) close (second);
	(void) close (first);

	return NULL;

}

static void follow_script_start (FollowScript *script, const u8 *packed, const size_t length) {

	script->packed = packed;
	script->length = length;

	script->listen_fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_true (script->listen_fd > -1);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	socklen_t size = sizeof (address);
	test_check_int_eq (bind (script->listen_fd, (const struct sockaddr *) &address, sizeof (address)), 0, NULL);
	test_check_int_eq (listen (script->listen_fd, FOLLOW_MOVES), 0, NULL);
	test_check_int_eq (getsockname (script->listen_fd, (struct sockaddr *) &address, &size), 0, NULL);

	script->port = ntohs (address.sin_port);

	test_check_int_eq (pthread_create (&script->thread, NULL, follow_script_thread, script), 0, NULL);

}

static unsigned int follow_n_drained = 0;

static void follow_on_drained (void *data) {

	(void) data;

	test_counter_add (&follow_n_drained);

}

// a request is redirected while its body is being sent, whole or in pieces, to a body with gzip that ends with its
// connection, complete or cut
static void test_follow_early (void) {

	size_t length = 0;
	u8 *packed = follow_gzip (FOLLOW_SMALL, strlen (FOLLOW_SMALL), &length);

	char *body = (char *) calloc (FOLLOW_STUCK_SIZE, 1);
	test_check_ptr (body);

	for (unsigned int idx = 0; idx < 4; idx++) {
		const bool streamed = idx & 1;
		const bool cut = idx & 2;

		FollowScript script;
		follow_script_start (&script, packed, cut ? (length - 1) : length);

		CerverHttpClient *client = follow_client ();
		cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);
		cerver_http_client_set_gzip (client, true);

		CerverHttpClientRequest *request = cerver_http_client_request_create (
			client, REQUEST_METHOD_POST, follow_url (false, script.port, "/first")
		);
		test_check_ptr (request);
		(void) cerver_http_client_request_reference (request);

		char content[FOLLOW_ECHO_SIZE] = { 0 };
		FollowRun run;
		(void) memset (&run, 0, sizeof (run));
		run.content = content;
		run.size = sizeof (content) - 1;

		cerver_http_client_request_set_body_handler (request, follow_on_body);

		if (streamed) {
			test_check_unsigned_eq (
				cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, follow_on_drained), 0, NULL
			);
		}

		else {
			test_check_unsigned_eq (
				cerver_http_client_request_set_body (request, "text/plain", body, FOLLOW_STUCK_SIZE), 0, NULL
			);
		}

		test_check_unsigned_eq (cerver_http_client_request_send (request, follow_on_done, &run), 0, NULL);

		__atomic_store_n (&follow_n_drained, 0, __ATOMIC_SEQ_CST);

		// a first piece that never goes out whole, or many that do
		const size_t piece = cut ? FOLLOW_STUCK_SIZE : FOLLOW_PIECE_SIZE;

		// it writes until nobody takes it: the redirection does not need it
		const double deadline = test_wait_now () + (FOLLOW_WAIT * test_time_scale ());
		while (
			streamed && (test_wait_now () < deadline)
			&& (cerver_http_client_request_write (request, body, piece) != CERVER_HTTP_CLIENT_WRITE_FAILED)
		) (void) usleep (FOLLOW_STOP_STEP);

		test_check_unsigned_eq (test_wait_counter (&run.done, 1, FOLLOW_WAIT * test_time_scale ()), 1, "it did not end");

		test_check_unsigned_eq (
			run.error, cut ? CERVER_HTTP_CLIENT_ERROR_ENCODING : CERVER_HTTP_CLIENT_ERROR_NONE,
			cerver_http_client_error_to_string (run.error)
		);
		if (!cut) test_check_str_eq (content, FOLLOW_SMALL, NULL);
		else test_check_unsigned_eq (__atomic_load_n (&follow_n_drained, __ATOMIC_SEQ_CST), 0, "a body that was dropped drained");

		(void) pthread_join (script.thread, NULL);
		(void) close (script.listen_fd);

		cerver_http_client_request_release (request);
		cerver_http_client_delete (client);
	}

	free (body);
	free (packed);

}

#pragma endregion

#pragma region gzip

static void test_follow_gzip (void) {

	FollowServer *server = follow_server_start (follow_secure);

	char *content = follow_content (FOLLOW_CONTENT_SIZE);

	size_t length = 0;
	u8 *packed = follow_gzip (content, FOLLOW_CONTENT_SIZE, &length);

	// a client that did not ask for it gets the bytes of its server
	CerverHttpClient *client = follow_client ();

	follow_echo_is (follow_request (client, server, REQUEST_METHOD_GET, FOLLOW_ECHO), "GET|-|-|-|-|-|-|-");

	follow_pack (packed, length, "gzip");
	CerverHttpClientRequest *request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/packed");
	follow_body_is (follow_perform (request, CERVER_HTTP_CLIENT_ERROR_NONE, FOLLOW_STATUS_OK), packed, length);
	cerver_http_client_request_delete (request);

	cerver_http_client_delete (client);

	client = follow_client ();
	cerver_http_client_set_gzip (client, true);
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	follow_echo_is (follow_request (client, server, REQUEST_METHOD_GET, FOLLOW_ECHO), "GET|-|-|-|-|-|gzip|-");

	static const char *codings[] = { "gzip", "GZIP", "x-gzip" };

	for (size_t idx = 0; idx < (sizeof (codings) / sizeof (codings[0])); idx++) {
		follow_pack (packed, length, codings[idx]);

		request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/packed");
		follow_body_is (
			follow_perform (request, CERVER_HTTP_CLIENT_ERROR_NONE, FOLLOW_STATUS_OK), content, FOLLOW_CONTENT_SIZE
		);
		cerver_http_client_request_delete (request);
	}

	// after a redirection, and in pieces
	follow_move (0, FOLLOW_STATUS_FOUND, "/follow/packed");

	FollowRun run;
	(void) memset (&run, 0, sizeof (run));
	run.size = FOLLOW_CONTENT_SIZE;
	run.content = (char *) malloc (run.size);
	test_check_ptr (run.content);

	follow_run (follow_request (client, server, REQUEST_METHOD_GET, "/follow/move/0"), &run, CERVER_HTTP_CLIENT_ERROR_NONE);
	test_check_unsigned_eq (run.heads, 1, NULL);
	test_check_unsigned_eq (run.length, FOLLOW_CONTENT_SIZE, NULL);
	test_check (!memcmp (run.content, content, FOLLOW_CONTENT_SIZE), "the pieces are other ones");
	free (run.content);

	// one that says what it takes, or that asks for a part, gets what its server sent
	static const char *names[] = { "Accept-Encoding", "Range" };
	static const char *values[] = { "gzip", "bytes=0-" };

	for (size_t idx = 0; idx < (sizeof (names) / sizeof (names[0])); idx++) {
		request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/packed");
		test_check_unsigned_eq (cerver_http_client_request_add_header (request, names[idx], values[idx]), 0, NULL);
		follow_body_is (follow_perform (request, CERVER_HTTP_CLIENT_ERROR_NONE, 0), packed, length);
		cerver_http_client_request_delete (request);
	}

	// other codings are given as they are
	follow_pack ("plain", strlen ("plain"), "br");
	request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/packed");
	follow_body_is (follow_perform (request, CERVER_HTTP_CLIENT_ERROR_NONE, FOLLOW_STATUS_OK), "plain", strlen ("plain"));
	cerver_http_client_request_delete (request);

	free (packed);
	free (content);

	cerver_http_client_delete (client);
	follow_server_stop (server);

}

static void follow_packed_fails (
	CerverHttpClient *client, const FollowServer *server, const CerverHttpClientError error
) {

	CerverHttpClientRequest *request = follow_request (client, server, REQUEST_METHOD_GET, "/follow/packed");
	(void) follow_perform (request, error, FOLLOW_STATUS_OK);
	cerver_http_client_request_delete (request);

}

// a body that is not valid, one that is cut and one with a content that is too big
static void test_follow_gzip_broken (void) {

	FollowServer *server = follow_server_start (follow_secure);

	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_gzip (client, true);
	cerver_http_client_set_max_response_size (client, FOLLOW_BOMB_LIMIT);

	follow_pack ("this is not gzip", strlen ("this is not gzip"), "gzip");
	follow_packed_fails (client, server, CERVER_HTTP_CLIENT_ERROR_ENCODING);

	size_t length = 0;
	u8 *packed = follow_gzip (FOLLOW_SMALL, strlen (FOLLOW_SMALL), &length);

	follow_pack (packed, length - 1, "gzip");
	follow_packed_fails (client, server, CERVER_HTTP_CLIENT_ERROR_ENCODING);

	// its CRC-32 is other one
	packed[length - 5] ^= 1;
	follow_pack (packed, length, "gzip");
	follow_packed_fails (client, server, CERVER_HTTP_CLIENT_ERROR_ENCODING);
	free (packed);

	char *bomb = (char *) calloc (FOLLOW_BOMB_SIZE, 1);
	test_check_ptr (bomb);

	packed = follow_gzip (bomb, FOLLOW_BOMB_SIZE, &length);
	test_check_true (length < FOLLOW_BOMB_LIMIT);
	follow_pack (packed, length, "gzip");
	follow_packed_fails (client, server, CERVER_HTTP_CLIENT_ERROR_SIZE);
	free (packed);

	// the most that fits
	packed = follow_gzip (bomb, FOLLOW_BOMB_LIMIT, &length);
	follow_pack (packed, length, "gzip");
	follow_packed_fails (client, server, CERVER_HTTP_CLIENT_ERROR_NONE);
	free (packed);

	free (bomb);

	cerver_http_client_delete (client);
	follow_server_stop (server);

}

// reads a response in two parts, without a server, and returns the result of the last one
static unsigned int follow_read (
	CerverHttpClient *client, CerverHttpClientRequest **request, const char *data, const size_t length, const size_t cut
) {

	*request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, "http://127.0.0.1/");
	test_check_ptr (*request);

	(*request)->gzip = true;
	http_client_response_start (*request);

	unsigned int result = cut ? http_client_response_read (*request, data, cut) : HTTP_CLIENT_READ_MORE;

	if ((result == HTTP_CLIENT_READ_MORE) && (cut < length)) {
		result = http_client_response_read (*request, data + cut, length - cut);
	}

	return result;

}

// the target and the method of where a response sends a request, without a server
static void test_follow_next (void) {

	static const struct {
		CerverHttpMethod method; unsigned int status; const char *target; const char *location;
		CerverHttpMethod expected; const char *place;
	} cases[] = {
		{ REQUEST_METHOD_HEAD, FOLLOW_STATUS_SEE_OTHER, "/a", "/b", REQUEST_METHOD_HEAD, "/b" },
		{ REQUEST_METHOD_HEAD, FOLLOW_STATUS_FOUND, "/a", "/b", REQUEST_METHOD_HEAD, "/b" },
		{ REQUEST_METHOD_DELETE, FOLLOW_STATUS_SEE_OTHER, "/a", "/b", REQUEST_METHOD_GET, "/b" },
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_FOUND, "/a/b?q=1", "#end", REQUEST_METHOD_GET, "/a/b?q=1" },
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_FOUND, "/a/b?q=1", "?r=2#end", REQUEST_METHOD_GET, "/a/b?r=2" },
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_FOUND, "/a/b?q=/1/2", "c", REQUEST_METHOD_GET, "/a/c" },
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_FOUND, "/a/b", ".", REQUEST_METHOD_GET, "/a/" },
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_FOUND, "/a/b", "/c/.", REQUEST_METHOD_GET, "/c/" },
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_FOUND, "/a/b/c", "..", REQUEST_METHOD_GET, "/a/" },
		{ REQUEST_METHOD_GET, FOLLOW_STATUS_FOUND, "/a/b", "../../../c?d=/../e", REQUEST_METHOD_GET, "/c?d=/../e" }
	};

	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	for (size_t idx = 0; idx < (sizeof (cases) / sizeof (cases[0])); idx++) {
		CerverHttpClientRequest *request = cerver_http_client_request_create (
			client, cases[idx].method, follow_url (false, FOLLOW_PORT_BASE, cases[idx].target)
		);
		test_check_ptr (request);

		char response[FOLLOW_ECHO_SIZE] = { 0 };
		const int length = snprintf (
			response, sizeof (response), "HTTP/1.1 %u Moved\r\nLocation: %s\r\nContent-Length: 0\r\n\r\n",
			cases[idx].status, cases[idx].location
		);

		// a connection that was found closed is a thing of the server that is left
		request->retried = true;

		http_client_response_start (request);
		test_check_unsigned_eq (
			http_client_response_read (request, response, (size_t) length), HTTP_CLIENT_READ_COMPLETE, NULL
		);
		test_check_ptr (request->next);
		test_check_unsigned_eq (http_client_redirect_follow (request), 0, NULL);

		test_check_str_eq (request->target, cases[idx].place, NULL);
		test_check_unsigned_eq (request->method, cases[idx].expected, NULL);
		test_check_false (request->retried);

		cerver_http_client_request_delete (request);
	}

	cerver_http_client_delete (client);

}

// the bytes that are thrown away have the limit of a response, and each response has its own
static void test_follow_skipped (void) {

	static const char *head = "HTTP/1.1 302 Found\r\nLocation: /a\r\nContent-Length: 6\r\n\r\n";

	CerverHttpClient *client = follow_client ();
	cerver_http_client_set_max_redirects (client, FOLLOW_REDIRECTS);

	for (size_t limit = 5; limit < 7; limit++) {
		cerver_http_client_set_max_response_size (client, limit);

		CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, "http://127.0.0.1/");
		test_check_ptr (request);
		http_client_response_start (request);

		const unsigned int expected = (limit < 6) ? HTTP_CLIENT_READ_FAILED : HTTP_CLIENT_READ_COMPLETE;

		for (unsigned int idx = 0; (idx < 2) && !request->response.error; idx++) {
			test_check_unsigned_eq (http_client_response_read (request, head, strlen (head)), HTTP_CLIENT_READ_MORE, NULL);
			test_check_unsigned_eq (http_client_response_read (request, "123", 3), HTTP_CLIENT_READ_MORE, NULL);
			test_check_unsigned_eq (http_client_response_read (request, "456", 3), expected, NULL);

			if (expected == HTTP_CLIENT_READ_COMPLETE) {
				test_check_unsigned_eq (http_client_redirect_follow (request), 0, NULL);
			}
		}

		test_check_unsigned_eq (
			request->response.error,
			(limit < 6) ? CERVER_HTTP_CLIENT_ERROR_SIZE : CERVER_HTTP_CLIENT_ERROR_NONE, NULL
		);

		cerver_http_client_request_delete (request);
	}

	cerver_http_client_delete (client);

}

// what some compressed bytes have is given with them, it does not wait for the next ones
static void follow_gzip_given (CerverHttpClient *client, char *content, const size_t size) {

	size_t length = 0;
	u8 *packed = follow_gzip (content, size, &length);

	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, "http://127.0.0.1/");
	test_check_ptr (request);

	FollowRun run;
	(void) memset (&run, 0, sizeof (run));
	run.content = content;
	run.size = size;
	request->gzip = true;
	request->data = &run;
	cerver_http_client_request_set_head_handler (request, follow_on_head);
	cerver_http_client_request_set_body_handler (request, follow_on_body);
	http_client_response_start (request);

	char head[FOLLOW_ECHO_SIZE] = { 0 };
	const int head_length = snprintf (
		head, sizeof (head), "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: %zu\r\n\r\n", length
	);
	test_check_unsigned_eq (
		http_client_response_read (request, head, (size_t) head_length), HTTP_CLIENT_READ_MORE, NULL
	);

	// all of it but the check of its end
	test_check_unsigned_eq (
		http_client_response_read (request, (const char *) packed, length - FOLLOW_GZIP_END), HTTP_CLIENT_READ_MORE, NULL
	);
	test_check (run.length == size, "a part of the content waits");

	test_check_unsigned_eq (
		http_client_response_read (request, (const char *) packed + length - FOLLOW_GZIP_END, FOLLOW_GZIP_END),
		HTTP_CLIENT_READ_COMPLETE, NULL
	);

	cerver_http_client_request_delete (request);

	free (packed);

}

static void test_follow_gzip_given (void) {

	// some bytes more than the ones that are decompressed at once
	static const size_t sizes[] = { 1, 100, 1000, FOLLOW_GZIP_PIECE - 1, FOLLOW_GZIP_PIECE };

	CerverHttpClient *client = follow_client ();

	char *content = (char *) calloc (1, FOLLOW_CONTENT_SIZE);
	test_check_ptr (content);

	for (size_t idx = 0; idx < (sizeof (sizes) / sizeof (sizes[0])); idx++) {
		follow_gzip_given (client, content, (FOLLOW_GZIP_PIECE * 4) + sizes[idx]);
	}

	free (content);

	cerver_http_client_delete (client);

}

// a response of two members that is cut in each of its bytes, and one that ends in each of them
static void test_follow_gzip_cuts (void) {

	CerverHttpClient *client = follow_client ();

	size_t length = 0;
	u8 *packed = follow_gzip (FOLLOW_SMALL, strlen (FOLLOW_SMALL), &length);

	char data[FOLLOW_ECHO_SIZE] = { 0 };

	const size_t head = (size_t) snprintf (
		data, sizeof (data), "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: %zu\r\n\r\n", length * 2
	);
	(void) memcpy (data + head, packed, length);
	(void) memcpy (data + head + length, packed, length);

	const size_t total = head + (length * 2);
	CerverHttpClientRequest *request = NULL;

	for (size_t cut = 0; cut <= total; cut++) {
		test_check_unsigned_eq (follow_read (client, &request, data, total, cut), HTTP_CLIENT_READ_COMPLETE, NULL);
		follow_body_is (&request->response, FOLLOW_SMALL FOLLOW_SMALL, strlen (FOLLOW_SMALL) * 2);
		cerver_http_client_request_delete (request);
	}

	// the body ends before its member does: only an empty one, that has nothing to decompress, is complete
	for (size_t end = 0; end < length; end++) {
		const size_t start = (size_t) snprintf (
			data, sizeof (data), "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: %zu\r\n\r\n", end
		);
		(void) memcpy (data + start, packed, end);

		const unsigned int result = follow_read (client, &request, data, start + end, start);

		test_check_unsigned_eq (result, end ? HTTP_CLIENT_READ_FAILED : HTTP_CLIENT_READ_COMPLETE, NULL);
		test_check_unsigned_eq (
			request->response.error, end ? CERVER_HTTP_CLIENT_ERROR_ENCODING : CERVER_HTTP_CLIENT_ERROR_NONE, NULL
		);

		cerver_http_client_request_delete (request);
	}

	free (packed);

	cerver_http_client_delete (client);

}

#pragma endregion

static void follow_tests_run (void) {

	static const struct { bool secure; bool http2; const char *name; } runs[] = {
		{ false, false, "HTTP/1.1" }, { false, true, "HTTP/2" },
		{ true, false, "HTTP/1.1 with TLS" }, { true, true, "HTTP/2 with TLS" }
	};

	test_run (test_follow_next);
	test_run (test_follow_skipped);
	test_run (test_follow_gzip_given);
	test_run (test_follow_gzip_cuts);

	for (size_t idx = 0; idx < (sizeof (runs) / sizeof (runs[0])); idx++) {
		follow_secure = runs[idx].secure;
		follow_http2 = runs[idx].http2;

		(void) printf ("%s\n", runs[idx].name);

		test_run (test_follow_given);
		test_run (test_follow_methods);
		test_run (test_follow_places);
		test_run (test_follow_limit);
		test_run (test_follow_handlers);
		test_run (test_follow_private);
		test_run (test_follow_shared);
		test_run (test_follow_host);
		if (!follow_secure) test_run (test_follow_secure);
		if (!follow_secure && !follow_http2) test_run (test_follow_early);
		test_run (test_follow_stop);
		test_run (test_follow_stream);
		test_run (test_follow_gzip);
		test_run (test_follow_gzip_broken);
	}

}

static bool follow_uring_available (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_URING);

	const bool available = (client != NULL);

	if (available) cerver_http_client_delete (client);
	else (void) printf ("\nio_uring is not available, the tests of the HTTP client that follows and it are skipped\n");

	return available;

}

void http_tests_client_follow (void) {

	(void) printf ("\nTesting the HTTP client that follows and decompresses...\n");

	test_certificates_create (&follow_certificates);

	if (!test_backend_is (TEST_BACKEND_URING)) {
		follow_backend = CERVER_EVENTS_BACKEND_EPOLL;

		(void) printf ("\nepoll\n");

		follow_tests_run ();
	}

	if (!test_backend_is (TEST_BACKEND_EPOLL) && (test_backend_is (TEST_BACKEND_URING) || follow_uring_available ())) {
		follow_backend = CERVER_EVENTS_BACKEND_URING;

		(void) printf ("\nio_uring\n");

		follow_tests_run ();
	}

	free (follow_packed);
	follow_packed = NULL;

	test_certificates_delete (&follow_certificates);

	(void) printf ("Done!\n");

}
