#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <cerver/connection/connection.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>
#include <cerver/network/socket.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/frame.h>
#include <cerver/http/websockets/registry.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"
#include "cerver/events/internal.h"
#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

#define SERVER_THREADS						4

// one event loop, so a client that blocked it would block every other one
#define SERVER_IO_THREADS					1

// the requests that a client writes one after the other, each one in its own record, before it reads
#define SERVER_BURST_REQUESTS				(1 << 3)
#define SERVER_BURST_BUFFER_SIZE			(1 << 14)

// the send buffer of the socket of the tracked response, far smaller than the response
#define SERVER_TRACKED_SEND_BUFFER			(1 << 14)
// the looks at what waits while the client does not read
#define SERVER_MARK_SAMPLES					(1 << 6)
// the mark and two records with their overhead
#define SERVER_MARK_LIMIT					(TLS_OUTPUT_FLUSH_MARK + (2 * (TLS_RECORD_PLAINTEXT_SIZE + (1 << 9))))

// records without data, more than a read of the socket takes (TLS_INPUT_SIZE) and less than what a socket keeps
#define SERVER_RECORDS_MANY					(3 << 9)
#define SERVER_RECORDS_FEW					(1 << 2)
#define SERVER_RECORDS_BUFFER_SIZE			(1 << 6)

// the sends of SERVER_RECORDS_MANY records that ask for an answer: with their answers read, more than the limit of the
// ones that wait
#define SERVER_ANSWERS_READ					(1 << 3)
// the records whose answers are not read, more than the limit, and the buffer where all of them fit
#define SERVER_ANSWERS_UNREAD				(5 << 10)
#define SERVER_ANSWERS_RECEIVE_SIZE			(1 << 18)
// the milliseconds that the socket of the cerver stays full
#define SERVER_ANSWERS_FULL					(1 << 7)
#define SERVER_ANSWERS_BUFFER_SIZE			(1 << 12)

// the records without data between two bytes of a body or of a frame, the frame always has a length of 16 bits
#define SERVER_FLOOD_BUFFER_SIZE			(1 << 12)
#define SERVER_FLOOD_BODY_REQUEST			"POST /echo HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Type: text/plain\r\nContent-Length: %u\r\n\r\n"
// what a client that sends its records without a pause has sent before another one comes
#define SERVER_FLOOD_STARTED				(1 << 16)
#define SERVER_FLOOD_ANSWERS_SIZE			(1 << 22)

// the milliseconds of the deadline that a slow client passes, the ones between its bytes, and the deadlines that it goes
// on for when the cerver does not close it
#define SERVER_SLOW_TIMEOUT					(1 << 9)
#define SERVER_SLOW_PAUSE					(1 << 5)
#define SERVER_SLOW_DEADLINES				8
// the bytes of a record that never ends
#define SERVER_SLOW_RECORD_SIZE				(1 << 13)

// a body in one record that arrives in parts, for longer than the idle timeout
#define SERVER_SLOW_BODY_SIZE				(1U << 13)
#define SERVER_SLOW_BODY_PARTS				(1 << 5)
#define SERVER_SLOW_IDLE_TIMEOUT			(1 << 9)

// where the log of the start of a cerver is read
#define SERVER_LOG_PIN					"73519"
#define SERVER_LOG_TEMPLATE					"/tmp/cerver-tls-log-XXXXXX"
#define SERVER_LOG_SIZE						(1 << 14)

#define SERVER_SECONDS_PER_DAY				(60L * 60L * 24L)
#define SERVER_EXPIRY_WARNING_SECONDS		(TLS_CERTIFICATE_EXPIRY_WARNING_DAYS * SERVER_SECONDS_PER_DAY)

// the bytes of a response that the sockets do not take, the ones of each piece of it, the milliseconds of its sends, and
// the seconds of the drain of its cerver and of the client that reads after it
#define SERVER_UNREAD_SIZE					(1 << 24)
#define SERVER_UNREAD_SIZE_VALGRIND			(1 << 22)
#define SERVER_UNREAD_PIECE					(1 << 16)
#define SERVER_UNREAD_SEND_TIMEOUT			(1 << 15)
#define SERVER_UNREAD_DRAIN_TIMEOUT			1
#define SERVER_UNREAD_READ_SLEEP			2
#define SERVER_UNREAD_PAUSE					(1 << 9)
#define SERVER_UNREAD_SHORT_TIMEOUT			(1 << 10)
#define SERVER_UNREAD_LATE_PAUSE			(3 << 10)
#define SERVER_UNREAD_FILE					"/tmp/cerver-tls-unread-XXXXXX"
#define SERVER_UNREAD_REQUEST				"GET /unread/%s HTTP/1.1\r\nHost: localhost\r\n\r\n"

// a client that takes a response in as many parts, one each time, for more than four of its send timeouts; its receive
// buffer is small, so what it did not take waits in the cerver
#define SERVER_RENEW_TIMEOUT				(1 << 10)
#define SERVER_RENEW_PARTS					90
#define SERVER_RENEW_PAUSE					50
#define SERVER_RENEW_RECEIVE_BUFFER			(1 << 18)
#define SERVER_RENEW_REQUEST				"GET /unread/%s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"

// a full cerver: one thread for a handshake and one place in its queue, and the pause between its connections
#define SERVER_FULL_THREADS					1
#define SERVER_FULL_QUEUE					1
#define SERVER_FULL_PAUSE_MILLISECONDS		(1 << 6)

// the bytes of the large response, more than a few records and more than the flush mark
#define SERVER_LARGE_SIZE					((1 << 20) + 333)

// the early data that a client sends
#define SERVER_EARLY_DATA_SIZE				(1 << 14)
// the responses to the requests of a flight, the flight, and the bytes of a request that go in it
#define SERVER_EARLY_RESPONSES_SIZE			(1 << 14)
#define SERVER_EARLY_FLIGHT_SIZE			(1 << 10)
#define SERVER_EARLY_STATUSES				(1 << 2)
#define SERVER_EARLY_PIECE					(1 << 5)
// the frames of HTTP/2 that a test writes, and the wait for what they cause
#define SERVER_FRAME_HEADER_SIZE				9
#define SERVER_FRAMES_SIZE					(1 << 10)
#define SERVER_FRAMES_ATTEMPTS				(1 << 11)
#define SERVER_FRAMES_INTERVAL				(1 << 12)

// the deadline of the handshake of the test of the timeout
#define SERVER_SHORT_HANDSHAKE				(1 << 8)

#define SERVER_BODY_SIZE					(1 << 10)
#define SERVER_COUNTED_SIZE					(1 << 12)

// a body of several records of TLS, and what its handler reads each time: not a divisor of a record
#define SERVER_PIECES_SIZE					(1 << 18)

// a body in one record that arrives byte by byte, the milliseconds between them, and the ones of the timeout of its
// request: all the record takes several times that timeout
#define SERVER_DRIP_BODY					"0123456789012345678901234567890123456789012345678901234567890123"
#define SERVER_DRIP_RECORD_SIZE				(1 << 8)
#define SERVER_DRIP_MILLISECONDS			(1 << 6)
#define SERVER_DRIP_TIMEOUT					(1 << 10)
#define SERVER_PIECE_SIZE					1000

// the times that a client sends the large body in a request that was rejected
#define SERVER_REJECTED_PIECES				8

#define SERVER_NAME_SIZE					(1 << 7)

// the folders inside the one of the certificates, and the files of them
#define SERVER_FOLDER_SIZE					(TEST_CERTIFICATE_PATH_SIZE + 16)
#define SERVER_FILE_SIZE					(SERVER_FOLDER_SIZE + 16)

// the reloads that a signal asks for, one after the other
#define SERVER_SIGNAL_RELOADS				(1 << 2)
// the milliseconds that the thread of cerver_start () has to go back to its wait
#define SERVER_SIGNAL_SETTLE				(1 << 6)
// the milliseconds that a reload waits for the files to settle
#define SERVER_WATCH_DEBOUNCE				(1 << 7)
// the key is renamed a quarter of the debounce after its certificate
#define SERVER_WATCH_SPLIT					4
// the debounces that the test waits after the reload, for a reload that should not come
#define SERVER_WATCH_SETTLE					2
#define SERVER_MICROSECONDS_PER_MILLISECOND	1000
#define SERVER_MILLISECONDS_PER_SECOND		1000

// the clients with kTLS whose flight of the handshake does not fit in their sockets, for each unit of the time scale
#define SERVER_STUCK_CLIENTS				(1 << 3)
// the smallest receive buffer and segments of the kernel: the client takes almost nothing of the flight
#define SERVER_STUCK_RECEIVE_BUFFER			(1 << 10)
#define SERVER_STUCK_SEGMENT				(1 << 9)
// the pause after the hellos of the stuck clients, for the loop to take them before the request
#define SERVER_STUCK_PAUSE_MILLISECONDS		(1 << 5)
// the request is answered in less than this part of what the loop would wait for all the stuck clients
#define SERVER_STUCK_WAIT_PART				2
// what a read of the empty memory of a stuck client returns: nothing yet, to be tried again
#define SERVER_STUCK_RETRY					(-1)

static const unsigned char server_alpn_h2[] = { 2, 'h', '2' };
static const unsigned char server_alpn_both[] = { 2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };

// the clients of a loop that does not read all of them in a step, and the looks that fit in a tick of its timers
#define SERVER_BEHIND_CLIENTS				(1 << 3)
#define SERVER_BEHIND_LOOKS					2
#define SERVER_BEHIND_TICKS					(1 << 2)
// the read of the clock of a step of the loop that comes after its wait
#define SERVER_BEHIND_READ					2
#define SERVER_BEHIND_CLOCK					(1 << 20)
// the bytes of a request that come with the end of the handshake
#define SERVER_BEHIND_HALF					10

static const char *server_hello_request = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
static const char *server_close_request = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";

static const char *server_ok_status = "HTTP/1.1 200";

static const char *server_expiry_warning = "expires in";

static const char *server_held_request = "GET /held HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";

static const char *server_tracked_request = "GET /tracked HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";

// a path without a route, the default route of cerver answers it
static const char *server_default_request = "GET /nothing HTTP/1.1\r\nHost: localhost\r\n\r\n";

// the first bytes of the header of a record of a handshake, never the whole header
static const unsigned char server_partial_record[] = { 0x16, 0x03 };

// requests to an endpoint that requires the certificate of its client: with the ones that follow them or that are in
// their bodies, that nobody handles either when they are refused
#define SERVER_COUNTED_OPEN					"GET /endpoints/open HTTP/1.1\r\nHost: localhost\r\n\r\n"
#define SERVER_COUNTED_REQUESTS(group) \
	"GET /" group "/counted HTTP/1.1\r\nHost: localhost\r\n\r\n", \
	"POST /" group "/counted HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody", \
	"POST /" group "/counted HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", \
	"POST /" group "/counted HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nbody\r\n0\r\n\r\n", \
	"POST /" group "/pieces HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody"
#define SERVER_COUNTED_FOLLOWED(group) \
	"GET /" group "/counted HTTP/1.1\r\nHost: localhost\r\n\r\n" SERVER_COUNTED_OPEN, \
	"POST /" group "/counted HTTP/1.1\r\nHost: localhost\r\nContent-Length: 49\r\n\r\n" SERVER_COUNTED_OPEN, \
	"POST /" group "/pieces HTTP/1.1\r\nHost: localhost\r\nContent-Length: 49\r\n\r\n" SERVER_COUNTED_OPEN

static const char *server_counted_requests[] = {
	SERVER_COUNTED_REQUESTS ("mtls"), SERVER_COUNTED_REQUESTS ("endpoints"),
	"GET /mtls/below/counted HTTP/1.1\r\nHost: localhost\r\n\r\n",
	"POST /mtls/under/counted HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody"
};

static const char *server_counted_followed[] = { SERVER_COUNTED_FOLLOWED ("mtls"), SERVER_COUNTED_FOLLOWED ("endpoints") };

static unsigned int server_counted_runs = 0;

static u16 server_port = TLS_TEST_PORT_BASE;

static char *server_large = NULL;

// every test of the server runs with threads and with the event loop
static CerverHandlerType server_handler_type = CERVER_HANDLER_TYPE_THREADS;

// the TLS of the request of the tracked response while its handler sends it
static TlsConnection *server_tracked_tls = NULL;

// the socket of the request whose handler waits, the test reads from it until it releases the handler
static Socket *server_held_socket = NULL;
static bool server_held_released = false;

typedef struct TlsServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} TlsServer;

#pragma region routes

static void server_hello (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;
	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "hello");

}

static void server_pieces (const HttpReceive *receive, const HttpRequest *request);

// tells how many of its requests ran, the status of a response does not
static void server_counted (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;
	(void) __atomic_add_fetch (&server_counted_runs, 1, __ATOMIC_SEQ_CST);
	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "counted");

}

static void server_counted_pieces (const HttpReceive *receive, const HttpRequest *request) {

	(void) __atomic_add_fetch (&server_counted_runs, 1, __ATOMIC_SEQ_CST);
	server_pieces (receive, request);

}

static void server_echo (const HttpReceive *receive, const HttpRequest *request) {

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, request->body ? request->body->str : "");

}

// the name that the client asked for
static void server_name (const HttpReceive *receive, const HttpRequest *request) {

	(void) http_response_json_msg_send (
		receive, HTTP_STATUS_OK, request->tls.server_name ? request->tls.server_name : "none"
	);

}

// the subject of the certificate of the client
static void server_certificate (const HttpReceive *receive, const HttpRequest *request) {

	const TlsCertificate *certificate = http_request_get_client_certificate (request);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, certificate ? certificate->subject : "none");

}

static void server_large_handler (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;
	(void) http_response_render_text (receive, HTTP_STATUS_OK, server_large, SERVER_LARGE_SIZE);

}

// the large response with a small buffer of its socket, so most of it waits: the test reads what its TLS keeps
static void server_tracked_handler (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	Socket *socket = receive->cr->connection->socket;

	const int size = SERVER_TRACKED_SEND_BUFFER;
	(void) setsockopt (socket->sock_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (size));

	__atomic_store_n (&server_tracked_tls, socket->tls, __ATOMIC_SEQ_CST);

	(void) http_response_render_text (receive, HTTP_STATUS_OK, server_large, SERVER_LARGE_SIZE);

	__atomic_store_n (&server_tracked_tls, NULL, __ATOMIC_SEQ_CST);

}

// reads the body of its request by pieces and answers its bytes
static void server_pieces (const HttpReceive *receive, const HttpRequest *request) {

	char piece[SERVER_PIECE_SIZE];
	size_t total = 0;

	ssize_t bytes = 0;
	while ((bytes = http_request_body_read ((HttpRequest *) request, piece, sizeof (piece))) > 0) total += (size_t) bytes;

	char text[SERVER_BODY_SIZE];
	(void) snprintf (text, sizeof (text), "%s %zu", http_request_body_is_streaming (request) ? "pieces" : "whole", total);

	(void) http_response_json_msg_send (receive, bytes ? HTTP_STATUS_BAD_REQUEST : HTTP_STATUS_OK, text);

}

// nobody else reads the connection while its handler runs
static void server_held_handler (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	__atomic_store_n (&server_held_socket, receive->cr->connection->socket, __ATOMIC_SEQ_CST);

	test_wait_until (__atomic_load_n (&server_held_released, __ATOMIC_SEQ_CST));

	__atomic_store_n (&server_held_socket, NULL, __ATOMIC_SEQ_CST);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "held");

}

// the socket can not be reset, like one with the TLS of the kernel
static bool server_reset_fails = false;

// the one of the library too
int connect (int fd, const struct sockaddr *address, socklen_t length) {

	if ((address->sa_family == AF_UNSPEC) && __atomic_load_n (&server_reset_fails, __ATOMIC_SEQ_CST)) {
		errno = EBUSY;
		return -1;
	}

	return (int) syscall (SYS_connect, fd, address, length);

}

static void server_cut_handler (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	test_check_unsigned_eq (http_response_stream_begin (receive, response), 0, NULL);
	(void) http_response_stream_write (receive, "first", strlen ("first"));
	test_check_unsigned_eq (http_response_stream_abort (receive), 0, NULL);

	http_response_return (response);

}

// its handler already returned: the loop has the connection
static void *server_cut_deferred (void *receive_ptr) {

	const HttpReceive *receive = (const HttpReceive *) receive_ptr;

	(void) usleep (1 << 16);

	server_cut_handler (receive, receive->request);
	(void) http_receive_complete (receive);

	return NULL;

}

static void server_cut_deferred_handler (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_cut_deferred, (void *) receive), 0, NULL);
	(void) pthread_detach (thread);

}

static void server_socket_message (
	HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) http_web_socket_send (web_socket, type, data, size);

}

static size_t server_unread_size = SERVER_UNREAD_SIZE;
static char *server_unread_body = NULL;
static char server_unread_file[] = SERVER_UNREAD_FILE;

static unsigned int server_unread_released = 0;

static void server_unread_body_handler (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;
	(void) http_response_render_text (receive, HTTP_STATUS_OK, server_unread_body, server_unread_size);

}

static void server_unread_file_handler (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;
	(void) http_response_send_file (receive, HTTP_STATUS_OK, server_unread_file);

}

static void server_unread_stream_handler (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_ptr (response);

	u8 result = http_response_stream_begin (receive, response);
	for (size_t sent = 0; !result && (sent < server_unread_size); sent += SERVER_UNREAD_PIECE) {
		result = http_response_stream_write (receive, server_unread_body, SERVER_UNREAD_PIECE);
	}

	if (!result) (void) http_response_stream_end (receive);

	http_response_delete (response);

}

static void server_routes (HttpCerver *http_cerver) {

	HttpGroup *unread = http_cerver_group_create (http_cerver, "unread");
	(void) http_group_get (unread, "body", server_unread_body_handler);
	(void) http_group_get (unread, "file", server_unread_file_handler);
	(void) http_group_get (unread, "stream", server_unread_stream_handler);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "hello", server_hello);
	(void) http_group_get (root, "tracked", server_tracked_handler);
	(void) http_group_get (root, "held", server_held_handler);
	(void) http_group_get (root, "cut", server_cut_handler);
	(void) http_group_get (root, "cut/deferred", server_cut_deferred_handler);
	(void) http_group_post (root, "echo", server_echo);
	(void) http_group_post (root, "early", server_counted);
	(void) http_group_get (root, "name", server_name);
	(void) http_group_get (root, "certificate", server_certificate);
	(void) http_group_get (root, "large", server_large_handler);

	HttpEndpoint *pieces = http_group_post (root, "pieces", server_pieces);
	http_endpoint_set_body_streaming (pieces, true);

	HttpWebSocketHandlers socket_handlers;
	(void) memset (&socket_handlers, 0, sizeof (HttpWebSocketHandlers));
	socket_handlers.on_message = server_socket_message;
	test_check_ptr (http_group_web_socket_add (root, "socket", &socket_handlers));

	HttpGroup *mtls = http_cerver_group_create (http_cerver, "mtls");
	http_group_set_client_certificate (mtls, HTTP_CLIENT_CERTIFICATE_REQUIRED);
	(void) http_group_get (mtls, "secret", server_hello);
	(void) http_group_get (mtls, "counted", server_counted);
	(void) http_group_post (mtls, "counted", server_counted);
	http_endpoint_set_body_streaming (http_group_post (mtls, "pieces", server_counted_pieces), true);
	(void) http_group_get (http_group_create (mtls, "below"), "counted", server_counted);
	(void) http_group_post (http_group_create (mtls, "under"), "counted", server_counted);

	HttpGroup *endpoints = http_cerver_group_create (http_cerver, "endpoints");
	(void) http_group_get (endpoints, "open", server_counted);
	http_endpoint_set_client_certificate (http_group_get (endpoints, "counted", server_counted), HTTP_CLIENT_CERTIFICATE_REQUIRED);
	http_endpoint_set_client_certificate (http_group_post (endpoints, "counted", server_counted), HTTP_CLIENT_CERTIFICATE_REQUIRED);

	HttpEndpoint *pieces_endpoint = http_group_post (endpoints, "pieces", server_counted_pieces);
	http_endpoint_set_body_streaming (pieces_endpoint, true);
	http_endpoint_set_client_certificate (pieces_endpoint, HTTP_CLIENT_CERTIFICATE_REQUIRED);

	HttpGroup *auth = http_cerver_group_create (http_cerver, "auth");
	http_group_set_auth (auth, HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);
	(void) http_group_get (auth, "secret", server_certificate);

}

#pragma endregion

#pragma region server

static void *server_thread (void *server_ptr) {

	TlsServer *server = (TlsServer *) server_ptr;
	(void) cerver_start (server->cerver);

	return NULL;

}

static Cerver *server_create (const u16 port, TlsSettings *settings) {

	Cerver *cerver = cerver_create_web ("tls-test", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, server_handler_type);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, SERVER_THREADS);
	cerver_set_io_threads (cerver, SERVER_IO_THREADS);

	http_cerver_set_headers_timeout (
		(HttpCerver *) cerver->cerver_data, HTTP_CERVER_DEFAULT_HEADERS_TIMEOUT * test_time_scale ()
	);

	// with little CPU the records without data of a test take longer than the time that a connection can be idle
	http_cerver_set_idle_timeout_milliseconds (
		(HttpCerver *) cerver->cerver_data, test_milliseconds (HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS)
	);

	server_routes ((HttpCerver *) cerver->cerver_data);

	if (settings) test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);

	return cerver;

}

// the server listens once a TCP connection is accepted
static void server_wait_listen (const u16 port) {

	bool listening = false;
	for (unsigned int attempt = 0; !listening && (attempt < (1 << 9)); attempt++) {
		const int fd = socket (AF_INET, SOCK_STREAM, 0);
		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (address));
		address.sin_family = AF_INET;
		address.sin_port = htons (port);
		address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

		listening = !connect (fd, (struct sockaddr *) &address, sizeof (address));
		(void) close (fd);

		if (!listening) (void) usleep (1 << 12);
	}

	test_check_true (listening);

}

static void server_run (TlsServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, server_thread, server), 0, NULL);
	server_wait_listen (server->port);

}

// a cerver whose connections are kept in the two handler types
static TlsServer *server_start_kept (TlsSettings *settings, const bool keep_alive) {

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);

	server->port = server_port++;
	server->cerver = server_create (server->port, settings);

	if (keep_alive) http_cerver_set_keep_alive ((HttpCerver *) server->cerver->cerver_data, true);

	server_run (server);

	return server;

}

static TlsServer *server_start (TlsSettings *settings) {

	return server_start_kept (settings, false);

}

static void server_stop (TlsServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

static TlsSettings *server_settings (const TestCertificates *certificates) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL);

	return settings;

}

static RawTlsOptions server_options (const TestCertificates *certificates) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));
	options.authority = certificates->authority;

	return options;

}

static TlsStats server_stats (const TlsServer *server) {

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);

	return stats;

}

static u64 server_reloads (const TlsStats *stats) { return stats->reloads; }

static u64 server_timeouts (const TlsStats *stats) { return stats->failures[TLS_FAILURE_TIMEOUT]; }

static u64 server_protocol_failures (const TlsStats *stats) { return stats->failures[TLS_FAILURE_PROTOCOL]; }

static u64 server_alpn_failures (const TlsStats *stats) { return stats->failures[TLS_FAILURE_ALPN]; }

static u64 server_certificate_failures (const TlsStats *stats) { return stats->failures[TLS_FAILURE_CERTIFICATE]; }

// waits until a stat of the cerver reaches the expected value
static u64 server_wait_stat (const TlsServer *server, u64 (*field) (const TlsStats *), const u64 expected) {

	struct timespec deadline;
	(void) clock_gettime (CLOCK_MONOTONIC, &deadline);
	deadline.tv_sec += (time_t) (TEST_WAIT_SECONDS * test_time_scale ());

	TlsStats stats = server_stats (server);
	struct timespec now = deadline;
	while ((field (&stats) < expected) && !clock_gettime (CLOCK_MONOTONIC, &now) && (now.tv_sec < deadline.tv_sec)) {
		(void) usleep (1 << 12);
		stats = server_stats (server);
	}

	return field (&stats);

}

// a request in a new connection, its status
static unsigned int server_status (const TlsServer *server, const RawTlsOptions *options, const char *request, char *body) {

	RawTls *raw = raw_tls_connect (server->port, options);
	const unsigned int status = raw_tls_request (raw, request, body, body ? SERVER_BODY_SIZE : 0);
	raw_tls_close (raw);

	return status;

}

#pragma endregion

#pragma region tests

static void test_server_versions (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	RawTlsOptions options = server_options (certificates);
	test_check_unsigned_eq (server_status (server, &options, server_hello_request, NULL), 200, NULL);

	options.max_version = TLS1_2_VERSION;
	test_check_unsigned_eq (server_status (server, &options, server_hello_request, NULL), 200, NULL);

	// TLS 1.1 is never accepted (RFC 8996)
	options.max_version = TLS1_1_VERSION;
	options.min_version = TLS1_VERSION;
	RawTls *old = raw_tls_connect (server->port, &options);
	test_check_false (old->connected);
	raw_tls_close (old);

	// the cerver counts the failure of the handshake after the client saw it, in its own thread
	test_check_true (server_wait_stat (server, server_protocol_failures, 1) >= 1);

	const TlsStats stats = server_stats (server);
	test_check_true (stats.handshakes >= 2);

	server_stop (server);

	// a cerver of TLS 1.3 only refuses TLS 1.2
	TlsSettings *settings = server_settings (certificates);
	tls_settings_set_min_version (settings, TLS_VERSION_1_3);
	server = server_start (settings);

	options = server_options (certificates);
	options.max_version = TLS1_2_VERSION;
	RawTls *refused = raw_tls_connect (server->port, &options);
	test_check_false (refused->connected);
	raw_tls_close (refused);

	options.max_version = 0;
	test_check_unsigned_eq (server_status (server, &options, server_hello_request, NULL), 200, NULL);

	server_stop (server);

}

static void test_server_ciphers (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	// without forward secrecy and without AEAD
	RawTlsOptions options = server_options (certificates);
	options.max_version = TLS1_2_VERSION;
	options.ciphers12 = "AES128-SHA:AES256-SHA:ECDHE-ECDSA-AES128-SHA";
	RawTls *weak = raw_tls_connect (server->port, &options);
	test_check_false (weak->connected);
	raw_tls_close (weak);

	options.ciphers12 = "ECDHE-ECDSA-CHACHA20-POLY1305";
	test_check_unsigned_eq (server_status (server, &options, server_hello_request, NULL), 200, NULL);

	server_stop (server);

}

static void server_check_name (const TlsServer *server, const TestCertificates *certificates, const char *asked, const char *expected) {

	RawTlsOptions options = server_options (certificates);
	options.authority = NULL;
	options.server_name = asked;

	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);

	char name[SERVER_NAME_SIZE];
	raw_tls_peer_name (raw, name, sizeof (name));
	test_check_str_eq (name, expected, NULL);

	raw_tls_close (raw);

}

static void test_server_sni (const TestCertificates *certificates) {

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, certificates->other_chain, certificates->other_key), 0, NULL);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, certificates->wildcard_chain, certificates->wildcard_key), 0, NULL);

	TlsServer *server = server_start (settings);

	server_check_name (server, certificates, "other.test", "other.test");
	server_check_name (server, certificates, "any.wild.test", "wild.test");
	server_check_name (server, certificates, "unknown.test", "localhost");
	server_check_name (server, certificates, NULL, "localhost");

	// the name is in the request
	RawTlsOptions options = server_options (certificates);
	options.authority = NULL;
	options.server_name = "other.test";
	char body[SERVER_BODY_SIZE];
	test_check_unsigned_eq (server_status (server, &options, "GET /name HTTP/1.1\r\nHost: other.test\r\n\r\n", body), 200, NULL);
	test_check_ptr (strstr (body, "other.test"));

	server_stop (server);

}

static void test_server_alpn (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	RawTlsOptions options = server_options (certificates);

	// a client that offers ALPN without http/1.1 is closed with no_application_protocol
	options.alpn = server_alpn_h2;
	options.alpn_size = sizeof (server_alpn_h2);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_false (raw->connected);
	raw_tls_close (raw);

	options.alpn = server_alpn_both;
	options.alpn_size = sizeof (server_alpn_both);
	raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);

	const unsigned char *selected = NULL;
	unsigned int selected_size = 0;
	SSL_get0_alpn_selected (raw->ssl, &selected, &selected_size);
	test_check_unsigned_eq (selected_size, 8, NULL);
	test_check_int_eq (memcmp (selected, "http/1.1", 8), 0, NULL);

	raw_tls_close (raw);

	test_check_true (server_wait_stat (server, server_alpn_failures, 1) >= 1);

	server_stop (server);

}

static void test_server_mtls_required (const TestCertificates *certificates) {

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_REQUIRED);

	TlsServer *server = server_start (settings);

	// without a certificate the handshake fails
	RawTlsOptions options = server_options (certificates);
	test_check_unsigned_eq (server_status (server, &options, server_hello_request, NULL), 0, NULL);

	// a certificate of another authority fails
	options.client_chain = certificates->stranger_chain;
	options.client_key = certificates->stranger_key;
	test_check_unsigned_eq (server_status (server, &options, server_hello_request, NULL), 0, NULL);

	options.client_chain = certificates->client_chain;
	options.client_key = certificates->client_key;
	char body[SERVER_BODY_SIZE];
	test_check_unsigned_eq (server_status (server, &options, "GET /certificate HTTP/1.1\r\nHost: localhost\r\n\r\n", body), 200, NULL);
	test_check_ptr (strstr (body, "cerver test client"));

	test_check_true (server_wait_stat (server, server_certificate_failures, 2) >= 2);

	server_stop (server);

}

static void test_server_mtls_optional (const TestCertificates *certificates) {

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_OPTIONAL);

	TlsServer *server = server_start (settings);

	RawTlsOptions options = server_options (certificates);
	char body[SERVER_BODY_SIZE];
	test_check_unsigned_eq (server_status (server, &options, "GET /certificate HTTP/1.1\r\nHost: localhost\r\n\r\n", body), 200, NULL);
	test_check_ptr (strstr (body, "none"));

	// an endpoint that requires the certificate answers 403, the authentication by certificate 401
	test_check_unsigned_eq (server_status (server, &options, "GET /mtls/secret HTTP/1.1\r\nHost: localhost\r\n\r\n", NULL), 403, NULL);
	test_check_unsigned_eq (server_status (server, &options, "GET /auth/secret HTTP/1.1\r\nHost: localhost\r\n\r\n", NULL), 401, NULL);

	options.client_chain = certificates->client_chain;
	options.client_key = certificates->client_key;
	test_check_unsigned_eq (server_status (server, &options, "GET /mtls/secret HTTP/1.1\r\nHost: localhost\r\n\r\n", NULL), 200, NULL);
	test_check_unsigned_eq (server_status (server, &options, "GET /auth/secret HTTP/1.1\r\nHost: localhost\r\n\r\n", body), 200, NULL);
	test_check_ptr (strstr (body, "cerver test client"));

	server_stop (server);

}

static TlsServer *server_counted_start (const TestCertificates *certificates) {

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_OPTIONAL);

	__atomic_store_n (&server_counted_runs, 0, __ATOMIC_SEQ_CST);

	return server_start_kept (settings, true);

}

// all that the cerver sends until it closes the connection: only the 403
static void server_counted_refused (const TlsServer *server, const RawTlsOptions *options, const char *request) {

	RawTls *raw = raw_tls_connect (server->port, options);
	test_check_true (raw->connected);

	size_t size = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, request, strlen (request), &size), 1, NULL);

	char received[SERVER_COUNTED_SIZE] = { 0 };
	size_t total = 0;
	while (
		(total < (sizeof (received) - 1))
		&& (SSL_read_ex (raw->ssl, received + total, sizeof (received) - 1 - total, &size) == 1)
	) {
		total += size;
	}

	test_check_ptr_eq (strstr (received, "HTTP/1.1 403"), received);
	test_check_null_ptr (strstr (received + 1, "HTTP/1.1 "));
	test_check_null_ptr (strstr (received, "counted"));

	raw_tls_close (raw);

}

// a request without the certificate that its endpoint requires is refused before its handler, that never runs
static void test_server_mtls_refused (const TestCertificates *certificates) {

	const unsigned int n_requests = sizeof (server_counted_requests) / sizeof (const char *);
	const unsigned int n_followed = sizeof (server_counted_followed) / sizeof (const char *);

	TlsServer *server = server_counted_start (certificates);
	RawTlsOptions options = server_options (certificates);
	for (unsigned int idx = 0; idx < n_requests; idx++) server_counted_refused (server, &options, server_counted_requests[idx]);
	for (unsigned int idx = 0; idx < n_followed; idx++) server_counted_refused (server, &options, server_counted_followed[idx]);

	// the handlers ended with the cerver
	server_stop (server);
	test_check_unsigned_eq (__atomic_load_n (&server_counted_runs, __ATOMIC_SEQ_CST), 0, "the handler of a refused request ran");

	server = server_counted_start (certificates);
	options.client_chain = certificates->client_chain;
	options.client_key = certificates->client_key;
	for (unsigned int idx = 0; idx < n_requests; idx++) {
		test_check_unsigned_eq (server_status (server, &options, server_counted_requests[idx], NULL), 200, NULL);
	}

	server_stop (server);
	test_check_unsigned_eq (__atomic_load_n (&server_counted_runs, __ATOMIC_SEQ_CST), n_requests, NULL);

}

// a session that a first connection got
static SSL_SESSION *server_session (const TlsServer *server, const RawTlsOptions *options) {

	RawTls *raw = raw_tls_connect (server->port, options);
	test_check_true (raw->connected);

	// TLS 1.3 sends its tickets after the handshake: a request reads them
	test_check_unsigned_eq (raw_tls_request (raw, server_hello_request, NULL, 0), 200, NULL);

	SSL_SESSION *session = SSL_get1_session (raw->ssl);
	test_check_ptr (session);

	raw_tls_close (raw);

	return session;

}

static void server_check_resumption (const TlsServer *server, const RawTlsOptions *base) {

	SSL_SESSION *session = server_session (server, base);

	RawTlsOptions options = *base;
	options.session = session;

	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_int_eq (SSL_session_reused (raw->ssl), 1, NULL);
	test_check_unsigned_eq (raw_tls_request (raw, server_hello_request, NULL, 0), 200, NULL);
	raw_tls_close (raw);

	SSL_SESSION_free (session);

}

static void test_server_resumption (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	RawTlsOptions options = server_options (certificates);
	server_check_resumption (server, &options);

	options.max_version = TLS1_2_VERSION;
	server_check_resumption (server, &options);

	test_check_true (server_stats (server).resumed >= 2);

	server_stop (server);

	// without tickets TLS 1.2 resumes from the cache of the cerver
	TlsSettings *settings = server_settings (certificates);
	tls_settings_set_tickets (settings, false);
	server = server_start (settings);

	options.max_version = TLS1_2_VERSION;
	server_check_resumption (server, &options);

	server_stop (server);

}

// a session of a name that is offered with another one is not resumed (RFC 6066 section 3), so the certificate and
// the name of the request are the ones of its own handshake, and it is still good for its own name
static void server_check_session_name (
	const TlsServer *server, const RawTlsOptions *base, const char *first, const char *second, const char *certificate
) {

	static const char *request = "GET /name HTTP/1.1\r\nHost: localhost\r\n\r\n";

	RawTlsOptions options = *base;
	options.server_name = first;
	SSL_SESSION *session = server_session (server, &options);
	SSL_SESSION *again = SSL_SESSION_dup (session);
	test_check_ptr (again);

	options.server_name = second;
	options.session = session;
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_int_eq (SSL_session_reused (raw->ssl), 0, "a session was resumed with another name");

	char value[SERVER_BODY_SIZE] = { 0 };
	raw_tls_peer_name (raw, value, SERVER_NAME_SIZE);
	test_check_str_eq (value, certificate, NULL);
	test_check_unsigned_eq (raw_tls_request (raw, request, value, sizeof (value)), 200, NULL);
	test_check_ptr (strstr (value, second ? second : "none"));
	raw_tls_close (raw);

	options.server_name = first;
	options.session = again;
	raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_int_eq (SSL_session_reused (raw->ssl), 1, "a session was not resumed with its own name");
	test_check_unsigned_eq (raw_tls_request (raw, request, value, sizeof (value)), 200, NULL);
	test_check_ptr (strstr (value, first ? first : "none"));
	raw_tls_close (raw);

	SSL_SESSION_free (again);
	SSL_SESSION_free (session);

}

static void server_check_session_names (const TestCertificates *certificates, const bool tickets, const int version) {

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->other_chain, certificates->other_key), 0, NULL
	);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->wildcard_chain, certificates->wildcard_key), 0, NULL
	);
	tls_settings_set_tickets (settings, tickets);

	TlsServer *server = server_start (settings);

	RawTlsOptions options = server_options (certificates);
	options.authority = NULL;
	options.max_version = version;

	server_check_session_name (server, &options, "other.test", "a.wild.test", "wild.test");
	server_check_session_name (server, &options, "other.test", "unknown.test", "localhost");
	server_check_session_name (server, &options, "a.wild.test", "b.wild.test", "wild.test");
	server_check_session_name (server, &options, "other.test", NULL, "localhost");
	server_check_session_name (server, &options, NULL, "other.test", "other.test");

	server_stop (server);

}

static void test_server_session_names (const TestCertificates *certificates) {

	server_check_session_names (certificates, true, TLS1_2_VERSION);
	server_check_session_names (certificates, false, TLS1_2_VERSION);
	server_check_session_names (certificates, true, TLS1_3_VERSION);

}

// returns whether a connection with the session resumed it
static bool server_resumes (const TlsServer *server, const RawTlsOptions *base, SSL_SESSION *session) {

	RawTlsOptions options = *base;
	options.session = session;

	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);

	const bool resumed = (SSL_session_reused (raw->ssl) == 1);
	test_check_unsigned_eq (raw_tls_request (raw, server_hello_request, NULL, 0), 200, NULL);
	raw_tls_close (raw);

	return resumed;

}

// a ticket of the key before the current one still resumes after a rotation, the cerver keeps two keys: one that
// is two rotations old is not resumed
static void test_server_ticket_rotation (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	// the response of a request orders the start of the cerver (its context) before the read of the test
	RawTlsOptions options = server_options (certificates);
	SSL_SESSION *session = server_session (server, &options);

	CryptoTlsContext *context = ((const CerverTls *) server->cerver->tls)->context;

	cerver_crypto_provider_tls_context_rotate_ticket_keys (context);
	test_check_true (server_resumes (server, &options, session));

	cerver_crypto_provider_tls_context_rotate_ticket_keys (context);
	test_check_false (server_resumes (server, &options, session));

	SSL_SESSION_free (session);

	server_stop (server);

}

static void test_server_early_data (const TestCertificates *certificates) {

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_early_data (settings, SERVER_EARLY_DATA_SIZE), 0, NULL);

	TlsServer *server = server_start (settings);

	RawTlsOptions options = server_options (certificates);
	SSL_SESSION *session = server_session (server, &options);
	test_check_true (SSL_SESSION_get_max_early_data (session) > 0);

	// an idempotent request is answered from the early data
	options.session = session;
	options.early_data = server_hello_request;
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_true (raw->early_accepted);
	test_check_unsigned_eq (raw_tls_response (raw, NULL, 0), 200, NULL);
	raw_tls_close (raw);

	SSL_SESSION_free (session);

	// the session of the second request comes from a full handshake, without the one that was released
	options.session = NULL;
	options.early_data = NULL;

	// any other request is answered with 425
	options.session = server_session (server, &options);
	options.early_data = "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n\r\nhi";
	raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_unsigned_eq (raw_tls_response (raw, NULL, 0), 425, NULL);
	raw_tls_close (raw);

	SSL_SESSION_free (options.session);

	// an idempotent method with a body is not replayable either
	options.session = NULL;
	options.early_data = NULL;

	options.session = server_session (server, &options);
	options.early_data = "GET /hello HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n\r\nhi";
	raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_unsigned_eq (raw_tls_response (raw, NULL, 0), 425, NULL);
	raw_tls_close (raw);

	SSL_SESSION_free (options.session);

	const TlsStats stats = server_stats (server);
	test_check_true (stats.early_data_accepted >= 1);
	test_check_true (stats.early_data_rejected >= 2);

	server_stop (server);

}

// every response that the cerver sends until it closes the connection
static unsigned int server_early_statuses (RawTls *raw, unsigned int *statuses, const unsigned int size) {

	char *responses = (char *) calloc (1, SERVER_EARLY_RESPONSES_SIZE);
	test_check_ptr (responses);

	size_t used = 0;
	size_t read = 0;
	while (
		(used < (SERVER_EARLY_RESPONSES_SIZE - 1))
		&& (SSL_read_ex (raw->ssl, responses + used, SERVER_EARLY_RESPONSES_SIZE - 1 - used, &read) == 1)
	) used += read;

	ERR_clear_error ();

	unsigned int count = 0;
	for (const char *found = strstr (responses, "HTTP/1.1 "); found; found = strstr (found + 1, "HTTP/1.1 ")) {
		if (count < size) statuses[count] = (unsigned int) atoi (found + strlen ("HTTP/1.1 "));

		count += 1;
	}

	free (responses);

	return count;

}

// a connection with early data, and the responses to it and to what its client sends after the handshake
static unsigned int server_early_exchange (
	const TlsServer *server, const TestCertificates *certificates,
	const char *early, const char *later, unsigned int *statuses, const unsigned int size
) {

	RawTlsOptions options = server_options (certificates);
	options.session = server_session (server, &options);
	options.early_data = early;

	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_true (raw->early_accepted);

	size_t written = 0;
	if (later) test_check_true (SSL_write_ex (raw->ssl, later, strlen (later), &written) == 1);

	const unsigned int count = server_early_statuses (raw, statuses, size);

	raw_tls_close (raw);

	SSL_SESSION_free (options.session);

	return count;

}

// every request that has a byte of the early data is one of it, not only the first one of its connection: the ones
// that come behind it in the same flight, and the one that starts in it and ends after the handshake
static void test_server_early_requests (const TestCertificates *certificates) {

	static const char *get = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
	static const char *post = "POST /early HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: 2\r\n\r\nhi";

	char flight[SERVER_EARLY_FLIGHT_SIZE];
	unsigned int statuses[SERVER_EARLY_STATUSES] = { 0 };

	// a cerver that closes each connection after its response never gets to the second request
	if (server_handler_type == CERVER_HANDLER_TYPE_POLL) return;

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_early_data (settings, SERVER_EARLY_DATA_SIZE), 0, NULL);

	TlsServer *server = server_start_kept (settings, true);

	__atomic_store_n (&server_counted_runs, 0, __ATOMIC_SEQ_CST);

	// a request that is not idempotent behind an idempotent one
	(void) snprintf (flight, sizeof (flight), "%s%s", get, post);
	test_check_unsigned_eq (server_early_exchange (server, certificates, flight, NULL, statuses, SERVER_EARLY_STATUSES), 2, NULL);
	test_check_unsigned_eq (statuses[0], 200, NULL);
	test_check_unsigned_eq (statuses[1], 425, NULL);

	// and behind two of them
	(void) snprintf (flight, sizeof (flight), "%s%s%s", get, get, post);
	test_check_unsigned_eq (server_early_exchange (server, certificates, flight, NULL, statuses, SERVER_EARLY_STATUSES), 3, NULL);
	test_check_unsigned_eq (statuses[0], 200, NULL);
	test_check_unsigned_eq (statuses[1], 200, NULL);
	test_check_unsigned_eq (statuses[2], 425, NULL);

	// one that starts in the early data and ends after the handshake
	(void) snprintf (flight, sizeof (flight), "%s%.*s", get, SERVER_EARLY_PIECE, post);
	test_check_unsigned_eq (
		server_early_exchange (server, certificates, flight, post + SERVER_EARLY_PIECE, statuses, SERVER_EARLY_STATUSES), 2, NULL
	);
	test_check_unsigned_eq (statuses[0], 200, NULL);
	test_check_unsigned_eq (statuses[1], 425, NULL);

	test_check_unsigned_eq (__atomic_load_n (&server_counted_runs, __ATOMIC_SEQ_CST), 0, "no handler of them ran");

	// a request that arrives whole after the handshake is not of the early data
	test_check_unsigned_eq (server_early_exchange (server, certificates, get, post, statuses, SERVER_EARLY_STATUSES), 2, NULL);
	test_check_unsigned_eq (statuses[0], 200, NULL);
	test_check_unsigned_eq (statuses[1], 200, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server_counted_runs, __ATOMIC_SEQ_CST), 1, NULL);

	// an idempotent request with a body, with its length or in chunks, is not answered from the early data: nothing of
	// its body is read by its handler, and the request behind it is not handled
	static const char *lengths = "GET /hello HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n\r\nhi";
	static const char *chunks = "GET /unread/body HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nhi\r\n0\r\n\r\n";

	(void) snprintf (flight, sizeof (flight), "%s%s", lengths, post);
	test_check_unsigned_eq (server_early_exchange (server, certificates, flight, NULL, statuses, SERVER_EARLY_STATUSES), 1, NULL);
	test_check_unsigned_eq (statuses[0], 425, NULL);

	(void) snprintf (flight, sizeof (flight), "%s%s", chunks, post);
	test_check_unsigned_eq (server_early_exchange (server, certificates, flight, NULL, statuses, SERVER_EARLY_STATUSES), 1, NULL);
	test_check_unsigned_eq (statuses[0], 425, NULL);

	test_check_unsigned_eq (__atomic_load_n (&server_counted_runs, __ATOMIC_SEQ_CST), 1, NULL);

	// every request that was answered from the early data is counted
	const TlsStats stats = server_stats (server);
	test_check_unsigned_eq ((unsigned int) stats.early_data_accepted, 5, NULL);
	test_check_unsigned_eq ((unsigned int) stats.early_data_rejected, 5, NULL);

	server_stop (server);

}

// the messages of the WebSocket of the tests of the early data
static unsigned int server_early_messages = 0;

static void server_early_message (HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size) {

	(void) web_socket;
	(void) type;
	(void) data;
	(void) size;

	(void) __atomic_add_fetch (&server_early_messages, 1, __ATOMIC_SEQ_CST);

}

// a request that asks for another protocol in the early data is not answered from it: what its client sends behind
// it, in the same flight, would be the first messages of that protocol. After the handshake it is like any other
static void test_server_early_upgrade (const TestCertificates *certificates) {

	// a text message of two bytes, masked
	static const char *upgrade = "GET /early/socket HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
		"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
	static const char message[] = { (char) 0x81, (char) 0x82, 1, 1, 1, 1, 'h' ^ 1, 'i' ^ 1, 0 };

	char flight[SERVER_EARLY_FLIGHT_SIZE];
	unsigned int statuses[SERVER_EARLY_STATUSES] = { 0 };

	if (server_handler_type == CERVER_HANDLER_TYPE_POLL) return;

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_early_data (settings, SERVER_EARLY_DATA_SIZE), 0, NULL);

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);

	server->port = server_port++;
	server->cerver = server_create (server->port, settings);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_keep_alive (http_cerver, true);

	HttpWebSocketHandlers handlers;
	(void) memset (&handlers, 0, sizeof (HttpWebSocketHandlers));
	handlers.on_message = server_early_message;

	HttpGroup *group = http_cerver_group_create (http_cerver, "early");
	test_check_ptr (http_group_web_socket_add (group, "socket", &handlers));

	server_run (server);

	__atomic_store_n (&server_early_messages, 0, __ATOMIC_SEQ_CST);

	// the upgrade and its first message in the early data
	(void) snprintf (flight, sizeof (flight), "%s%s", upgrade, message);
	test_check_unsigned_eq (server_early_exchange (server, certificates, flight, NULL, statuses, SERVER_EARLY_STATUSES), 1, NULL);
	test_check_unsigned_eq (statuses[0], 425, NULL);

	const TlsStats stats = server_stats (server);
	test_check_unsigned_eq ((unsigned int) stats.early_data_rejected, 1, NULL);

	// an idempotent request in the early data, and the upgrade with its message after the handshake
	RawTlsOptions options = server_options (certificates);
	options.session = server_session (server, &options);
	options.early_data = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";

	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_true (raw->early_accepted);
	test_check_unsigned_eq (raw_tls_response (raw, NULL, 0), 200, NULL);

	(void) snprintf (flight, sizeof (flight), "%s%s", upgrade, message);
	test_check_unsigned_eq (raw_tls_request (raw, flight, NULL, 0), 101, NULL);

	for (unsigned int attempt = 0; attempt < SERVER_FRAMES_ATTEMPTS; attempt++) {
		if (__atomic_load_n (&server_early_messages, __ATOMIC_SEQ_CST)) break;

		(void) usleep (SERVER_FRAMES_INTERVAL);
	}

	test_check_unsigned_eq (__atomic_load_n (&server_early_messages, __ATOMIC_SEQ_CST), 1, "only the message after the handshake");

	raw_tls_close (raw);

	SSL_SESSION_free (options.session);

	server_stop (server);

}

// the frames of a client of HTTP/2 that a test writes by itself: the preface and its settings, a request whose fields
// are the ones of the static table of HPACK and literals that are not indexed, and its body
static size_t server_frames_start (unsigned char *frames) {

	static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
	static const unsigned char settings[] = { 0, 0, 0, 4, 0, 0, 0, 0, 0 };

	(void) memcpy (frames, preface, strlen (preface));
	(void) memcpy (frames + strlen (preface), settings, sizeof (settings));

	return strlen (preface) + sizeof (settings);

}

static size_t server_frames_literal (unsigned char *block, const unsigned char name, const char *value) {

	block[0] = name;
	block[1] = (unsigned char) strlen (value);
	(void) memcpy (block + 2, value, strlen (value));

	return 2 + strlen (value);

}

// a GET that ends its stream, or a POST of two bytes without them
static size_t server_frames_request_with (
	unsigned char *frames, const unsigned char stream, const bool post, const bool length, const char *path
) {

	unsigned char *block = frames + SERVER_FRAME_HEADER_SIZE;
	size_t size = 0;

	// :method and :scheme https of the static table, :path and :authority by their index, content-length by its own
	block[size++] = post ? 0x83 : 0x82;
	block[size++] = 0x87;
	size += server_frames_literal (block + size, 0x04, path);
	size += server_frames_literal (block + size, 0x01, "localhost");
	if (post && length) {
		// its name is the entry 28 of the static table: 15 in the 4 bits of the prefix, and 13 more
		block[size++] = 0x0f;
		block[size++] = 0x0d;
		block[size++] = 1;
		block[size++] = '2';
	}

	frames[0] = 0;
	frames[1] = 0;
	frames[2] = (unsigned char) size;
	frames[3] = 1;
	frames[4] = post ? 0x04 : 0x05;
	frames[5] = frames[6] = frames[7] = 0;
	frames[8] = stream;

	return SERVER_FRAME_HEADER_SIZE + size;

}

static size_t server_frames_request (unsigned char *frames, const unsigned char stream, const bool post, const char *path) {

	return server_frames_request_with (frames, stream, post, true, path);

}

static size_t server_frames_body (unsigned char *frames, const unsigned char stream) {

	static const unsigned char data[] = { 0, 0, 2, 0, 1, 0, 0, 0, 0, 'h', 'i' };

	(void) memcpy (frames, data, sizeof (data));
	frames[8] = stream;

	return sizeof (data);

}

// a field whose name is not in the static table
static size_t server_frames_named (unsigned char *block, const char *name, const char *value) {

	block[0] = 0;
	block[1] = (unsigned char) strlen (name);
	(void) memcpy (block + 2, name, strlen (name));

	block[2 + strlen (name)] = (unsigned char) strlen (value);
	(void) memcpy (block + 3 + strlen (name), value, strlen (value));

	return 3 + strlen (name) + strlen (value);

}

// the extended CONNECT of a WebSocket (RFC 8441), and its first message in a frame of data that leaves its stream open
static size_t server_frames_connect (unsigned char *frames, const unsigned char stream, const char *path) {

	static const unsigned char message[] = { 0, 0, 8, 0, 0, 0, 0, 0, 0, 0x81, 0x82, 1, 1, 1, 1, 'h' ^ 1, 'i' ^ 1 };

	unsigned char *block = frames + SERVER_FRAME_HEADER_SIZE;
	size_t size = 0;

	size += server_frames_literal (block + size, 0x02, "CONNECT");
	size += server_frames_named (block + size, ":protocol", "websocket");
	block[size++] = 0x87;
	size += server_frames_literal (block + size, 0x04, path);
	size += server_frames_literal (block + size, 0x01, "localhost");
	size += server_frames_named (block + size, "sec-websocket-version", "13");

	frames[0] = 0;
	frames[1] = 0;
	frames[2] = (unsigned char) size;
	frames[3] = 1;
	frames[4] = 0x04;
	frames[5] = frames[6] = frames[7] = 0;
	frames[8] = stream;

	(void) memcpy (block + size, message, sizeof (message));
	block[size + 8] = stream;

	return SERVER_FRAME_HEADER_SIZE + size + sizeof (message);

}

static RawTlsOptions server_frames_options (const TestCertificates *certificates) {

	RawTlsOptions options = server_options (certificates);
	options.min_version = TLS1_3_VERSION;
	options.alpn = server_alpn_h2;
	options.alpn_size = sizeof (server_alpn_h2);

	return options;

}

// the session of a connection of HTTP/2, that its client gets with the first frames of its cerver
static SSL_SESSION *server_frames_session (const TlsServer *server, const RawTlsOptions *options) {

	unsigned char frames[SERVER_FRAMES_SIZE];
	size_t done = 0;

	RawTls *raw = raw_tls_connect (server->port, options);
	test_check_true (raw->connected);

	test_check_true (SSL_write_ex (raw->ssl, frames, server_frames_start (frames), &done) == 1);
	test_check_true (SSL_read_ex (raw->ssl, frames, sizeof (frames), &done) == 1);

	SSL_SESSION *session = SSL_get1_session (raw->ssl);
	test_check_ptr (session);

	raw_tls_close (raw);

	return session;

}

static unsigned int server_counted_wait (const unsigned int expected) {

	for (unsigned int attempt = 0; attempt < SERVER_FRAMES_ATTEMPTS; attempt++) {
		if (__atomic_load_n (&server_counted_runs, __ATOMIC_SEQ_CST) >= expected) break;

		(void) usleep (SERVER_FRAMES_INTERVAL);
	}

	return __atomic_load_n (&server_counted_runs, __ATOMIC_SEQ_CST);

}

static u64 server_early_rejected (const TlsStats *stats) { return stats->early_data_rejected; }

// the streams of a connection of HTTP/2 whose header block has a byte of the early data are of it, also the one whose
// body comes after the handshake; the ones that its client opens after it are not
static void test_server_early_streams (const TestCertificates *certificates) {

	unsigned char frames[SERVER_FRAMES_SIZE];
	size_t size = 0;
	size_t done = 0;

	if (server_handler_type == CERVER_HANDLER_TYPE_POLL) return;

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_early_data (settings, SERVER_EARLY_DATA_SIZE), 0, NULL);

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);

	server->port = server_port++;
	server->cerver = server_create (server->port, settings);
	test_check_unsigned_eq (http_cerver_set_http2 ((HttpCerver *) server->cerver->cerver_data, true), 0, NULL);

	HttpWebSocketHandlers handlers;
	(void) memset (&handlers, 0, sizeof (HttpWebSocketHandlers));
	handlers.on_message = server_early_message;

	HttpGroup *group = http_cerver_group_create ((HttpCerver *) server->cerver->cerver_data, "early");
	test_check_ptr (http_group_web_socket_add (group, "socket", &handlers));

	server_run (server);

	__atomic_store_n (&server_counted_runs, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_early_messages, 0, __ATOMIC_SEQ_CST);

	RawTlsOptions options = server_frames_options (certificates);

	// an idempotent request and one that is not, with its body, in the early data
	options.session = server_frames_session (server, &options);

	size = server_frames_start (frames);
	size += server_frames_request (frames + size, 1, false, "/hello");
	size += server_frames_request (frames + size, 3, true, "/early");
	size += server_frames_body (frames + size, 3);

	options.early_data = (const char *) frames;
	options.early_size = size;

	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_true (raw->early_accepted);

	test_check_true (server_wait_stat (server, server_early_rejected, 1) == 1);

	// the stream that the same connection opens after its handshake is handled
	size = server_frames_request (frames, 5, true, "/early");
	size += server_frames_body (frames + size, 5);
	test_check_true (SSL_write_ex (raw->ssl, frames, size, &done) == 1);

	test_check_unsigned_eq (server_counted_wait (1), 1, "the stream after the handshake is not of the early data");

	raw_tls_close (raw);

	SSL_SESSION_free (options.session);

	// the header block of a request in the early data, and its body after the handshake
	options.early_data = NULL;
	options.early_size = 0;
	options.session = NULL;
	options.session = server_frames_session (server, &options);

	size = server_frames_start (frames);
	size += server_frames_request (frames + size, 1, true, "/early");

	options.early_data = (const char *) frames;
	options.early_size = size;

	raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_true (raw->early_accepted);

	unsigned char body[SERVER_FRAME_HEADER_SIZE + 2];
	test_check_true (SSL_write_ex (raw->ssl, body, server_frames_body (body, 1), &done) == 1);

	test_check_true (server_wait_stat (server, server_early_rejected, 2) == 2);

	size = server_frames_request (frames, 3, true, "/early");
	size += server_frames_body (frames + size, 3);
	test_check_true (SSL_write_ex (raw->ssl, frames, size, &done) == 1);

	test_check_unsigned_eq (server_counted_wait (2), 2, NULL);

	raw_tls_close (raw);

	SSL_SESSION_free (options.session);

	// one without the length of its body, that its stream leaves open; and the extended CONNECT of a WebSocket with its
	// first message
	for (unsigned int round = 0; round < 2; round++) {
		options.early_data = NULL;
		options.early_size = 0;
		options.session = NULL;
		options.session = server_frames_session (server, &options);

		size = server_frames_start (frames);
		size += round ?
			server_frames_connect (frames + size, 1, "/early/socket") :
			server_frames_request_with (frames + size, 1, true, false, "/early");

		options.early_data = (const char *) frames;
		options.early_size = size;

		raw = raw_tls_connect (server->port, &options);
		test_check_true (raw->connected);
		test_check_true (raw->early_accepted);

		test_check_true (server_wait_stat (server, server_early_rejected, 3 + round) == (3 + round));

		// the connection handles what comes after the handshake
		size = server_frames_request (frames, 3, true, "/early");
		size += server_frames_body (frames + size, 3);
		test_check_true (SSL_write_ex (raw->ssl, frames, size, &done) == 1);

		test_check_unsigned_eq (server_counted_wait (3 + round), 3 + round, NULL);

		raw_tls_close (raw);

		SSL_SESSION_free (options.session);
	}

	// a flight that ends in the middle of a frame: the rest of that frame and a whole stream come together after the
	// handshake, and only the stream of the frame that started in the early data is of it
	options.early_data = NULL;
	options.early_size = 0;
	options.session = NULL;
	options.session = server_frames_session (server, &options);

	unsigned char first[SERVER_FRAMES_SIZE];
	const size_t first_size = server_frames_request (first, 1, true, "/early");

	size = server_frames_start (frames);
	(void) memcpy (frames + size, first, first_size / 2);
	size += first_size / 2;

	options.early_data = (const char *) frames;
	options.early_size = size;

	raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	test_check_true (raw->early_accepted);

	size = first_size - (first_size / 2);
	(void) memcpy (frames, first + (first_size / 2), size);
	size += server_frames_body (frames + size, 1);
	size += server_frames_request (frames + size, 3, true, "/early");
	size += server_frames_body (frames + size, 3);
	test_check_true (SSL_write_ex (raw->ssl, frames, size, &done) == 1);

	test_check_true (server_wait_stat (server, server_early_rejected, 5) == 5);
	test_check_unsigned_eq (server_counted_wait (5), 5, "the stream that came whole after the handshake");

	raw_tls_close (raw);

	SSL_SESSION_free (options.session);

	test_check_unsigned_eq (__atomic_load_n (&server_early_messages, __ATOMIC_SEQ_CST), 0, "no message of the early data");

	// the idempotent request of the first connection is the only one that was answered from the early data
	const TlsStats stats = server_stats (server);
	test_check_unsigned_eq ((unsigned int) stats.early_data_accepted, 1, NULL);

	server_stop (server);

}

static void server_check_default_name (const TlsServer *server, const TestCertificates *certificates, const char *expected) {

	server_check_name (server, certificates, NULL, expected);

}

static void test_server_reload (const TestCertificates *certificates) {

	// the cerver reads copies of the files, that the test replaces like a renewal
	char chain[TEST_CERTIFICATE_PATH_SIZE + 16];
	char key[TEST_CERTIFICATE_PATH_SIZE + 16];
	(void) snprintf (chain, sizeof (chain), "%s/live.pem", certificates->directory);
	(void) snprintf (key, sizeof (key), "%s/live.key", certificates->directory);
	test_certificates_replace (certificates->server_chain, chain);
	test_certificates_replace (certificates->server_key, key);

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, chain, key), 0, NULL);

	TlsServer *server = server_start (settings);
	server_check_default_name (server, certificates, "localhost");

	// a connection that is alive keeps its session while the certificate changes
	RawTlsOptions options = server_options (certificates);
	RawTls *alive = raw_tls_connect (server->port, &options);
	test_check_true (alive->connected);

	test_certificates_replace (certificates->other_chain, chain);
	test_certificates_replace (certificates->other_key, key);
	test_check_unsigned_eq (cerver_tls_reload (server->cerver), 0, NULL);
	server_check_default_name (server, certificates, "other.test");

	test_check_unsigned_eq (raw_tls_request (alive, server_hello_request, NULL, 0), 200, NULL);
	raw_tls_close (alive);

	// a key that does not match keeps the previous certificate
	test_certificates_replace (certificates->mismatch_key, key);
	test_check_unsigned_eq (cerver_tls_reload (server->cerver), 1, NULL);
	server_check_default_name (server, certificates, "other.test");

	TlsStats stats = server_stats (server);
	test_check_unsigned_eq ((unsigned int) stats.reloads, 2, NULL);
	test_check_unsigned_eq ((unsigned int) stats.reload_failures, 1, NULL);
	test_check_true (stats.certificate_expiry_seconds > 0);

	server_stop (server);

	(void) unlink (chain);
	(void) unlink (key);

}

// the name of the default certificate of a new connection
static void server_default_name (const TlsServer *server, char *name, const size_t size) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));

	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	raw_tls_peer_name (raw, name, size);
	raw_tls_close (raw);

}

// waits until the new connections get the certificate of the name
static bool server_wait_name (const TlsServer *server, const TestCertificates *certificates, const char *expected) {

	(void) certificates;

	char name[SERVER_NAME_SIZE] = { 0 };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	server_default_name (server, name, sizeof (name));
	while (strcmp (name, expected) && (test_wait_now () < deadline)) {
		(void) usleep (1 << 14);
		server_default_name (server, name, sizeof (name));
	}

	return !strcmp (name, expected);

}

static void test_server_reload_signal_and_watch (const TestCertificates *certificates) {

	char chain[TEST_CERTIFICATE_PATH_SIZE + 16];
	char key[TEST_CERTIFICATE_PATH_SIZE + 16];
	(void) snprintf (chain, sizeof (chain), "%s/watched.pem", certificates->directory);
	(void) snprintf (key, sizeof (key), "%s/watched.key", certificates->directory);
	test_certificates_replace (certificates->server_chain, chain);
	test_certificates_replace (certificates->server_key, key);

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, chain, key), 0, NULL);

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);
	server->port = server_port++;
	server->cerver = server_create (server->port, settings);
	cerver_tls_set_reload_signal (server->cerver, SIGUSR1);
	cerver_tls_set_reload_watch (server->cerver, true, test_milliseconds (SERVER_WATCH_DEBOUNCE));
	test_check_int_eq (pthread_create (&server->thread, NULL, server_thread, server), 0, NULL);
	server_wait_listen (server->port);

	// the signal reloads in the thread of the TLS of the cerver
	test_check_int_eq (raise (SIGUSR1), 0, NULL);
	test_check_true (server_wait_stat (server, server_reloads, 1) >= 1);

	// a renewal of the files is reloaded once, after the debounce: every change of the folder (the temporary files,
	// the certificate that is renamed before its key) starts the debounce again, so the reload sees both files; a
	// reload at each change would read the new certificate with the old key, and fail
	test_certificates_replace (certificates->other_chain, chain);
	(void) usleep ((useconds_t) (test_milliseconds (SERVER_WATCH_DEBOUNCE) * SERVER_MICROSECONDS_PER_MILLISECOND / SERVER_WATCH_SPLIT));
	test_certificates_replace (certificates->other_key, key);
	test_check_true (server_wait_stat (server, server_reloads, 2) >= 2);
	test_check_true (server_wait_name (server, certificates, "other.test"));

	(void) usleep ((useconds_t) (test_milliseconds (SERVER_WATCH_DEBOUNCE) * SERVER_MICROSECONDS_PER_MILLISECOND * SERVER_WATCH_SETTLE));
	const TlsStats stats = server_stats (server);
	test_check_unsigned_eq ((unsigned int) stats.reloads, 2, NULL);
	test_check_unsigned_eq ((unsigned int) stats.reload_failures, 0, NULL);

	server_stop (server);

	(void) unlink (chain);
	(void) unlink (key);

}

// the handler of an application that only knows about the signal later: the interruption is what stops the cerver
static void server_signal_ignorer (int signal_number) {

	(void) signal_number;

}

// a signal that stops the cerver still does it, also when it comes with the one that reloads
static void server_signal_stop (TlsServer *server, const bool reloads) {

	struct sigaction action;
	struct sigaction previous;
	(void) memset (&action, 0, sizeof (action));
	action.sa_handler = server_signal_ignorer;
	test_check_int_eq (sigaction (SIGTERM, &action, &previous), 0, NULL);

	// the interruption is only seen in the wait, and the thread can be busy with the last connection
	(void) usleep ((useconds_t) (test_milliseconds (SERVER_SIGNAL_SETTLE) * SERVER_MICROSECONDS_PER_MILLISECOND));

	if (reloads) test_check_int_eq (kill (getpid (), SIGUSR1), 0, NULL);
	test_check_int_eq (kill (getpid (), SIGTERM), 0, NULL);

	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_false (cerver_is_running (server->cerver));

	test_check_int_eq (sigaction (SIGTERM, &previous, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);
	free (server);

}

// the signal of an operator, that kill () sends to the process, reloads the certificates in the models whose thread of
// cerver_start () waits in a poll (), that a signal always interrupts: the thread of the test blocks it, so that one
// would take it
static void test_server_reload_signal_kill (
	const TestCertificates *certificates, const CerverHandlerType type, const bool listener, const bool together
) {

	const CerverHandlerType previous_type = server_handler_type;
	server_handler_type = type;

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);
	server->port = server_port++;
	server->cerver = server_create (server->port, server_settings (certificates));
	cerver_tls_set_reload_signal (server->cerver, SIGUSR1);
	if (listener) {
		test_check_unsigned_eq (cerver_listener_add (server->cerver, NULL, server_port++, NULL), 0, NULL);
	}

	test_check_int_eq (pthread_create (&server->thread, NULL, server_thread, server), 0, NULL);
	server_wait_listen (server->port);

	sigset_t blocked;
	sigset_t previous;
	(void) sigemptyset (&blocked);
	(void) sigaddset (&blocked, SIGUSR1);
	(void) sigaddset (&blocked, SIGTERM);
	test_check_int_eq (pthread_sigmask (SIG_BLOCK, &blocked, &previous), 0, NULL);

	for (unsigned int reloads = 1; reloads <= SERVER_SIGNAL_RELOADS; reloads++) {
		test_check_int_eq (kill (getpid (), SIGUSR1), 0, NULL);
		test_check_true (server_wait_stat (server, server_reloads, reloads) >= reloads);
		test_check_true (cerver_is_running (server->cerver));
	}

	// it still takes connections
	server_wait_listen (server->port);

	server_signal_stop (server, together);

	test_check_int_eq (pthread_sigmask (SIG_SETMASK, &previous, NULL), 0, NULL);

	server_handler_type = previous_type;

}

static void test_server_reload_signal_models (const TestCertificates *certificates) {

	for (unsigned int together = 0; together < 2; together++) {
		test_server_reload_signal_kill (certificates, CERVER_HANDLER_TYPE_EVENTS, false, together);
		test_server_reload_signal_kill (certificates, CERVER_HANDLER_TYPE_POLL, false, together);
		test_server_reload_signal_kill (certificates, CERVER_HANDLER_TYPE_THREADS, true, together);
	}

}

static void server_authority (const TestCertificates *certificates, const char *folder, const char *name, char *path) {

	(void) snprintf (path, SERVER_FILE_SIZE, "%s/%s", folder, name);
	test_certificates_replace (certificates->authority, path);

}

// the watch also reloads when an authority is added to its folder, removed from it, or taken to another one,
// and when the file of the authorities changes
static void test_server_reload_watch_authorities (const TestCertificates *certificates) {

	char folder[SERVER_FOLDER_SIZE];
	char aside[SERVER_FOLDER_SIZE];
	char away[SERVER_FOLDER_SIZE];
	(void) snprintf (folder, sizeof (folder), "%s/watched", certificates->directory);
	(void) snprintf (aside, sizeof (aside), "%s/aside", certificates->directory);
	(void) snprintf (away, sizeof (away), "%s/away", certificates->directory);
	test_check_int_eq (mkdir (folder, S_IRWXU), 0, NULL);
	test_check_int_eq (mkdir (aside, S_IRWXU), 0, NULL);
	test_check_int_eq (mkdir (away, S_IRWXU), 0, NULL);

	char removed[SERVER_FILE_SIZE];
	char taken[SERVER_FILE_SIZE];
	char added[SERVER_FILE_SIZE];
	char target[SERVER_FILE_SIZE];
	char file[SERVER_FILE_SIZE];
	server_authority (certificates, folder, "removed.pem", removed);
	server_authority (certificates, folder, "taken.pem", taken);
	server_authority (certificates, aside, "file.pem", file);
	(void) snprintf (target, sizeof (target), "%s/taken.pem", away);

	TlsSettings *settings = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_ca (settings, file, folder), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_OPTIONAL);

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);
	server->port = server_port++;
	server->cerver = server_create (server->port, settings);
	cerver_tls_set_reload_watch (server->cerver, true, test_milliseconds (SERVER_WATCH_DEBOUNCE));
	test_check_int_eq (pthread_create (&server->thread, NULL, server_thread, server), 0, NULL);
	server_wait_listen (server->port);

	test_check_int_eq (unlink (removed), 0, NULL);
	test_check (server_wait_stat (server, server_reloads, 1) >= 1, "a removed authority was not reloaded");

	// to a folder that is not watched
	test_check_int_eq (rename (taken, target), 0, NULL);
	test_check (server_wait_stat (server, server_reloads, 2) >= 2, "a taken authority was not reloaded");

	server_authority (certificates, folder, "added.pem", added);
	test_check (server_wait_stat (server, server_reloads, 3) >= 3, "an added authority was not reloaded");

	test_certificates_replace (certificates->authority, file);
	test_check (server_wait_stat (server, server_reloads, 4) >= 4, "the file of the authorities was not reloaded");

	server_stop (server);

	(void) unlink (added);
	(void) unlink (target);
	(void) unlink (file);
	(void) rmdir (away);
	(void) rmdir (aside);
	(void) rmdir (folder);

}

// a cerver whose certificates do not validate never starts
static void server_check_start_fails (TlsSettings *settings) {

	Cerver *cerver = server_create (server_port++, settings);
	test_check_unsigned_eq (cerver_start (cerver), 1, NULL);
	(void) cerver_teardown (cerver);

}

static void test_server_start_errors (const TestCertificates *certificates) {

	TlsSettings *expired = tls_settings_create ();
	(void) tls_settings_add_certificate (expired, certificates->expired_chain, certificates->expired_key);
	server_check_start_fails (expired);

	TlsSettings *mismatch = tls_settings_create ();
	(void) tls_settings_add_certificate (mismatch, certificates->server_chain, certificates->mismatch_key);
	server_check_start_fails (mismatch);

	TlsSettings *duplicate = server_settings (certificates);
	(void) tls_settings_add_certificate (duplicate, certificates->server_chain, certificates->server_key);
	server_check_start_fails (duplicate);

	server_check_start_fails (tls_settings_create ());

	TlsSettings *missing = tls_settings_create ();
	(void) tls_settings_add_certificate (missing, "/nothing/here.pem", "/nothing/here.key");
	server_check_start_fails (missing);

	TlsSettings *ciphers = server_settings (certificates);
	(void) tls_settings_set_ciphers (ciphers, "TLS_NOT_A_CIPHER", NULL);
	server_check_start_fails (ciphers);

	// the ciphers that do not authenticate the cerver or that do not encrypt, also next to a good one
	static const char *refused[] = {
		"TLS_DH_anon_WITH_AES_128_GCM_SHA256", "TLS_ECDH_anon_WITH_AES_128_CBC_SHA",
		"TLS_ECDHE_ECDSA_WITH_NULL_SHA", "TLS_RSA_WITH_NULL_SHA256",
		"TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256:TLS_ECDH_anon_WITH_AES_128_CBC_SHA"
	};

	for (size_t index = 0; index < (sizeof (refused) / sizeof (refused[0])); index++) {
		TlsSettings *settings = server_settings (certificates);
		test_check_unsigned_eq (tls_settings_set_ciphers (settings, refused[index], NULL), 0, NULL);
		server_check_start_fails (settings);
	}

	// one of TLS 1.3 that only has integrity
	TlsSettings *integrity = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_ciphers (integrity, NULL, "TLS_SHA256_SHA256"), 0, NULL);
	server_check_start_fails (integrity);

	// one that only lowers the security is still taken
	TlsSettings *lower = server_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_ciphers (
		lower, "TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA", "TLS_AES_128_GCM_SHA256"
	), 0, NULL);
	server_stop (server_start (lower));

	// a cerver with an event loop has TLS since 2.1b-23
	Cerver *events = cerver_create_web ("tls-events", server_port++, CERVER_DEFAULT_CONNECTION_QUEUE);
	cerver_set_handler_type (events, CERVER_HANDLER_TYPE_EVENTS);
	test_check_unsigned_eq (cerver_set_tls (events, server_settings (certificates)), 0, NULL);
	test_check_true (cerver_has_tls (events));
	(void) cerver_teardown (events);

}

static void server_check_large (const TlsServer *server, const RawTlsOptions *options) {

	RawTls *raw = raw_tls_connect (server->port, options);
	size_t written = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, "GET /large HTTP/1.1\r\nHost: localhost\r\n\r\n", 40, &written), 1, NULL);

	// the headers and the body
	char *buffer = (char *) malloc (SERVER_LARGE_SIZE + (1 << 12));
	test_check_ptr (buffer);

	size_t size = 0;
	size_t read = 0;
	char *body = NULL;
	while ((!body || ((size_t) (buffer + size - body) < SERVER_LARGE_SIZE)) && (SSL_read_ex (raw->ssl, buffer + size, SERVER_LARGE_SIZE + (1 << 12) - size, &read) == 1)) {
		size += read;
		if (!body) {
			buffer[size] = '\0';
			char *end = (size > 4) ? (char *) memmem (buffer, size, "\r\n\r\n", 4) : NULL;
			if (end) body = end + 4;
		}
	}

	test_check_ptr (body);
	test_check_unsigned_eq ((unsigned int) (buffer + size - body), SERVER_LARGE_SIZE, NULL);
	test_check_int_eq (memcmp (body, server_large, SERVER_LARGE_SIZE), 0, NULL);

	free (buffer);
	raw_tls_close (raw);

}

static void test_server_large (const TestCertificates *certificates, const bool ktls) {

	TlsSettings *settings = server_settings (certificates);
	tls_settings_set_ktls (settings, ktls);
	TlsServer *server = server_start (settings);

	RawTlsOptions options = server_options (certificates);
	server_check_large (server, &options);

	options.max_version = TLS1_2_VERSION;
	server_check_large (server, &options);

	if (!ktls) test_check_unsigned_eq ((unsigned int) server_stats (server).ktls_send, 0, NULL);
	else if (test_ktls_check ("large responses")) test_check_true (server_stats (server).ktls_send > 0);

	server_stop (server);

}

static void server_drip_send (const RawTls *raw, const unsigned char *bytes, const size_t length) {

	test_check_true (send (SSL_get_fd (raw->ssl), bytes, length, MSG_NOSIGNAL) == (ssize_t) length);

}

// sends the head of a request, and gives the record of its body without sending it
static size_t server_drip_start (RawTls *raw, unsigned char *record, const size_t size) {

	static const char *head = { "POST /pieces HTTP/1.1\r\nHost: localhost\r\nContent-Length: 64\r\n\r\n" };

	size_t written = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, head, strlen (head), &written), 1, NULL);

	BIO *output = BIO_new (BIO_s_mem ());
	test_check_ptr (output);
	SSL_set0_wbio (raw->ssl, output);

	test_check_int_eq (SSL_write_ex (raw->ssl, SERVER_DRIP_BODY, strlen (SERVER_DRIP_BODY), &written), 1, NULL);

	const int length = BIO_read (output, record, (int) size);
	test_check_int_gt (length, (int) strlen (SERVER_DRIP_BODY));

	return (size_t) length;

}

static void server_drip_tickets (const RawTls *raw) {

	const int fd = SSL_get_fd (raw->ssl);
	const int flags = fcntl (fd, F_GETFL);

	(void) fcntl (fd, F_SETFL, flags | O_NONBLOCK);

	char peeked = 0;
	test_check_int_eq (SSL_peek (raw->ssl, &peeked, 1), -1, NULL);
	ERR_clear_error ();

	(void) fcntl (fd, F_SETFL, flags);

}

// a record of the body that arrives in two parts is waited for, and one whose bytes do not end has the time of a read
static void test_server_pieces_record (const TestCertificates *certificates) {

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);

	server->port = server_port++;
	server->cerver = server_create (server->port, server_settings (certificates));
	http_cerver_set_request_timeout_milliseconds ((HttpCerver *) server->cerver->cerver_data, test_milliseconds (SERVER_DRIP_TIMEOUT));

	test_check_int_eq (pthread_create (&server->thread, NULL, server_thread, server), 0, NULL);
	server_wait_listen (server->port);

	const RawTlsOptions options = server_options (certificates);

	unsigned char record[SERVER_DRIP_RECORD_SIZE];
	char body[SERVER_BODY_SIZE] = { 0 };

	RawTls *raw = raw_tls_connect (server->port, &options);
	size_t length = server_drip_start (raw, record, sizeof (record));

	server_drip_send (raw, record, length / 2);
	(void) usleep ((useconds_t) (test_milliseconds (SERVER_DRIP_MILLISECONDS) * SERVER_MICROSECONDS_PER_MILLISECOND));
	server_drip_send (raw, record + (length / 2), length - (length / 2));

	test_check_unsigned_eq (raw_tls_response (raw, body, sizeof (body)), HTTP_STATUS_OK, NULL);
	test_check_ptr (strstr (body, "pieces 64"));
	raw_tls_close (raw);

	raw = raw_tls_connect (server->port, &options);
	length = server_drip_start (raw, record, sizeof (record));

	// the last byte is never sent
	struct pollfd descriptor = { SSL_get_fd (raw->ssl), POLLIN, 0 };

	// the tickets of the session are read now: after them, only the response makes the socket readable
	(void) poll (&descriptor, 1, (int) test_milliseconds (SERVER_DRIP_MILLISECONDS));
	server_drip_tickets (raw);

	bool answered = false;
	for (size_t index = 0; (index < (length - 1)) && !answered; index++) {
		server_drip_send (raw, record + index, 1);

		answered = (poll (&descriptor, 1, (int) test_milliseconds (SERVER_DRIP_MILLISECONDS)) > 0);
	}

	test_check_true (answered);
	test_check_unsigned_eq (raw_tls_response (raw, body, sizeof (body)), HTTP_STATUS_BAD_REQUEST, NULL);
	raw_tls_close (raw);

	server_stop (server);

}

// a handler reads the body of its request by pieces over TLS, and the connection is kept for the next one
static void test_server_pieces (const TestCertificates *certificates) {

	TlsServer *server = server_start_kept (server_settings (certificates), true);

	char *request = (char *) calloc (SERVER_PIECES_SIZE + SERVER_BODY_SIZE, sizeof (char));
	test_check_ptr (request);

	const int head = snprintf (
		request, SERVER_BODY_SIZE, "POST /pieces HTTP/1.1\r\nHost: localhost\r\nContent-Length: %d\r\n\r\n", SERVER_PIECES_SIZE
	);
	(void) memset (request + head, 'a', SERVER_PIECES_SIZE);

	char expected[SERVER_BODY_SIZE];
	(void) snprintf (expected, sizeof (expected), "pieces %d", SERVER_PIECES_SIZE);

	const RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);

	for (unsigned int index = 0; index < 2; index++) {
		char body[SERVER_BODY_SIZE] = { 0 };
		test_check_unsigned_eq (raw_tls_request (raw, request, body, sizeof (body)), HTTP_STATUS_OK, NULL);
		test_check_ptr (strstr (body, expected));
	}

	raw_tls_close (raw);
	free (request);

	server_stop (server);

}

static void test_server_close_notify (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_unsigned_eq (raw_tls_request (raw, server_close_request, NULL, 0), 200, NULL);

	// the cerver closes with its close_notify: a clean end of the stream
	char byte = 0;
	size_t read = 0;
	int result = 0;
	do {
		result = SSL_read_ex (raw->ssl, &byte, 1, &read);
	} while (result == 1);
	test_check_int_eq (SSL_get_error (raw->ssl, result), SSL_ERROR_ZERO_RETURN, NULL);
	ERR_clear_error ();

	raw_tls_close (raw);

	server_stop (server);

}

static const char *const server_cut_request = "GET /cut HTTP/1.0\r\n\r\n";
static const char *const server_cut_deferred_request = "GET /cut/deferred HTTP/1.0\r\n\r\n";

// a stream that was cut never ends with a close_notify, that would be the end of its body
static void test_server_cut (const TestCertificates *certificates, const char *request, const bool reset_fails) {

	__atomic_store_n (&server_reset_fails, reset_fails, __ATOMIC_SEQ_CST);

	TlsServer *server = server_start (server_settings (certificates));

	RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);

	test_check_int_eq (SSL_write (raw->ssl, request, (int) strlen (request)), (int) strlen (request), NULL);

	char byte = 0;
	size_t read = 0;
	int result = 0;
	do {
		result = SSL_read_ex (raw->ssl, &byte, 1, &read);
	} while (result == 1);
	test_check (SSL_get_error (raw->ssl, result) != SSL_ERROR_ZERO_RETURN, "the stream that was cut ended with a close_notify");
	ERR_clear_error ();

	raw_tls_close (raw);

	server_stop (server);

	__atomic_store_n (&server_reset_fails, false, __ATOMIC_SEQ_CST);

}

static void test_server_handshake_timeout (const TestCertificates *certificates) {

	TlsSettings *settings = server_settings (certificates);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (SERVER_SHORT_HANDSHAKE));
	TlsServer *server = server_start (settings);

	// a client that never sends its hello is closed after the deadline
	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (server->port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	test_check_int_eq (connect (fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);

	char byte = 0;
	test_check_true (recv (fd, &byte, 1, 0) <= 0);
	(void) close (fd);

	test_check_true (server_wait_stat (server, server_timeouts, 1) >= 1);

	server_stop (server);

}

static u64 server_behind_now = 0;
static u64 server_behind_late = 0;
static unsigned int server_behind_reads = 0;

static u64 server_behind_clock (void) {

	return server_behind_now;

}

// its thread falls behind after its wait, and each look takes a part of a tick
static u64 server_behind_clock_late (void) {

	server_behind_reads += 1;

	if (server_behind_reads == SERVER_BEHIND_READ) server_behind_now += server_behind_late;
	else if (server_behind_reads > SERVER_BEHIND_READ) server_behind_now += EVENT_WHEEL_TICK / SERVER_BEHIND_LOOKS;

	return server_behind_now;

}

// a step that reads some of the clients after the time of all of them, none of them ends; then one that reads the others
static void server_behind_steps (EventLoop *loop) {

	const int max_ready = loop->max_ready;

	server_behind_reads = 0;
	loop->max_ready = 1;

	// not event_loop_set_clock (): it starts the timers again
	loop->clock = server_behind_clock_late;
	(void) event_loop_step (loop, 0);

	loop->clock = server_behind_clock;
	loop->max_ready = max_ready;

	test_check_unsigned_eq (
		event_loop_connections (loop), SERVER_BEHIND_CLIENTS, "a connection ended with its bytes not read"
	);

	(void) event_loop_step (loop, 0);
	test_check_unsigned_eq (event_loop_connections (loop), SERVER_BEHIND_CLIENTS, NULL);

}

// clients that did not send anything yet, each one with its connection in the loop
static void server_behind_connect (
	EventLoop *loop, SSL_CTX *ctx, SSL *clients[SERVER_BEHIND_CLIENTS], int client_fds[SERVER_BEHIND_CLIENTS]
) {

	for (unsigned int i = 0; i < SERVER_BEHIND_CLIENTS; i++) {
		int fds[2] = { -1, -1 };
		test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

		struct sockaddr_storage address;
		(void) memset (&address, 0, sizeof (struct sockaddr_storage));
		test_check_unsigned_eq (event_loop_adopt (loop, fds[1], &address, 0), 0, NULL);

		client_fds[i] = fds[0];
		clients[i] = SSL_new (ctx);
		test_check_ptr (clients[i]);
		(void) SSL_set_fd (clients[i], client_fds[i]);
	}

}

// each flight of the clients, and their requests, arrive at a loop that does not read them all before their time ends:
// all of them are read, and answered
static void test_server_handshake_behind (const TestCertificates *certificates) {

	TlsSettings *settings = server_settings (certificates);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (SERVER_SHORT_HANDSHAKE));

	// its own loops have nothing to do: the clients are of a loop of this thread
	TlsServer *server = server_start (settings);
	const HttpCerver *http_cerver = (const HttpCerver *) server->cerver->cerver_data;

	EventDispatcher dispatcher;
	(void) memset (&dispatcher, 0, sizeof (EventDispatcher));
	event_dispatcher_inline (&dispatcher);

	EventLoop *loop = event_loop_create (server->cerver, &dispatcher);
	test_check_ptr (loop);

	server_behind_now = SERVER_BEHIND_CLOCK;
	server_behind_late = http_cerver->idle_timeout + (SERVER_BEHIND_TICKS * EVENT_WHEEL_TICK);
	event_loop_set_clock (loop, server_behind_clock);

	SSL_CTX *ctx = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (ctx);

	SSL *clients[SERVER_BEHIND_CLIENTS] = { NULL };
	int client_fds[SERVER_BEHIND_CLIENTS] = { 0 };
	server_behind_connect (loop, ctx, clients, client_fds);

	(void) event_loop_step (loop, 0);

	for (unsigned int i = 0; i < SERVER_BEHIND_CLIENTS; i++) test_check_int_eq (SSL_connect (clients[i]), -1, NULL);
	server_behind_steps (loop);

	for (unsigned int i = 0; i < SERVER_BEHIND_CLIENTS; i++) test_check_int_eq (SSL_connect (clients[i]), 1, NULL);
	server_behind_steps (loop);

	const int length = (int) strlen (server_hello_request);
	for (unsigned int i = 0; i < SERVER_BEHIND_CLIENTS; i++) {
		test_check_int_eq (SSL_write (clients[i], server_hello_request, length), length, NULL);
	}

	server_behind_reads = 0;
	const int max_ready = loop->max_ready;
	loop->max_ready = 1;
	loop->clock = server_behind_clock_late;
	(void) event_loop_step (loop, 0);

	loop->clock = server_behind_clock;
	loop->max_ready = max_ready;
	(void) event_loop_step (loop, 0);

	static const char status[] = "HTTP/1.1 200";
	for (unsigned int i = 0; i < SERVER_BEHIND_CLIENTS; i++) {
		char answer[sizeof (status)] = { 0 };
		test_check_int_eq (SSL_read (clients[i], answer, sizeof (status) - 1), (int) sizeof (status) - 1, NULL);
		test_check_str_eq (answer, status, NULL);

		SSL_free (clients[i]);
		(void) close (client_fds[i]);
	}

	SSL_CTX_free (ctx);
	ERR_clear_error ();

	for (unsigned int steps = 0; event_loop_connections (loop) && (steps < SERVER_BEHIND_CLIENTS); steps++) {
		(void) event_loop_step (loop, 0);
	}

	test_check_unsigned_eq (event_loop_connections (loop), 0, NULL);

	event_loop_delete (loop);

	server_stop (server);

}

// half of a request that comes with the end of a handshake is the start of it: with more bytes that its loop does not
// read in time it ends as always
static void test_server_half_behind (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));
	const HttpCerver *http_cerver = (const HttpCerver *) server->cerver->cerver_data;

	EventDispatcher dispatcher;
	(void) memset (&dispatcher, 0, sizeof (EventDispatcher));
	event_dispatcher_inline (&dispatcher);

	EventLoop *loop = event_loop_create (server->cerver, &dispatcher);
	test_check_ptr (loop);

	server_behind_now = SERVER_BEHIND_CLOCK;
	server_behind_late = http_cerver->idle_timeout + (SERVER_BEHIND_TICKS * EVENT_WHEEL_TICK);
	event_loop_set_clock (loop, server_behind_clock);

	SSL_CTX *ctx = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (ctx);

	SSL *clients[SERVER_BEHIND_CLIENTS] = { NULL };
	int client_fds[SERVER_BEHIND_CLIENTS] = { 0 };
	server_behind_connect (loop, ctx, clients, client_fds);

	(void) event_loop_step (loop, 0);
	for (unsigned int i = 0; i < SERVER_BEHIND_CLIENTS; i++) test_check_int_eq (SSL_connect (clients[i]), -1, NULL);
	(void) event_loop_step (loop, 0);

	// both are in the socket before the loop reads any of them
	for (unsigned int i = 0; i < SERVER_BEHIND_CLIENTS; i++) {
		test_check_int_eq (SSL_connect (clients[i]), 1, NULL);
		test_check_int_eq (SSL_write (clients[i], server_hello_request, SERVER_BEHIND_HALF), SERVER_BEHIND_HALF, NULL);
	}
	(void) event_loop_step (loop, 0);

	const size_t timeouts = CERVER_STATS_GET (http_cerver->n_timeout_requests);

	for (unsigned int i = 0; i < SERVER_BEHIND_CLIENTS; i++) {
		test_check_int_eq (SSL_write (clients[i], server_hello_request + SERVER_BEHIND_HALF, 1), 1, NULL);
	}

	const int max_ready = loop->max_ready;
	server_behind_reads = 0;
	loop->max_ready = 1;
	loop->clock = server_behind_clock_late;
	(void) event_loop_step (loop, 0);
	loop->clock = server_behind_clock;
	loop->max_ready = max_ready;

	// the ones that were read in that step go on
	test_check_unsigned_eq (
		CERVER_STATS_GET (http_cerver->n_timeout_requests) - timeouts, SERVER_BEHIND_CLIENTS - 1 - SERVER_BEHIND_LOOKS,
		"the half of a request did not end in its time"
	);

	for (unsigned int i = 0; i < SERVER_BEHIND_CLIENTS; i++) {
		SSL_free (clients[i]);
		(void) close (client_fds[i]);
	}

	SSL_CTX_free (ctx);
	ERR_clear_error ();

	for (unsigned int steps = 0; event_loop_connections (loop) && (steps < SERVER_BEHIND_CLIENTS); steps++) {
		(void) event_loop_step (loop, 0);
	}

	test_check_unsigned_eq (event_loop_connections (loop), 0, NULL);

	event_loop_delete (loop);

	server_stop (server);

}

// reads until the responses of the expected requests arrived, returns how many arrived
static unsigned int server_read_responses (RawTls *raw, const char *status_line, const unsigned int expected) {

	char *buffer = (char *) calloc (1, SERVER_BURST_BUFFER_SIZE);
	test_check_ptr (buffer);

	unsigned int found = 0;
	size_t size = 0;
	size_t read = 0;
	while ((found < expected) && (size < (SERVER_BURST_BUFFER_SIZE - 1))
		&& (SSL_read_ex (raw->ssl, buffer + size, SERVER_BURST_BUFFER_SIZE - 1 - size, &read) == 1)) {
		size += read;
		buffer[size] = '\0';

		found = 0;
		for (const char *status = strstr (buffer, status_line); status; status = strstr (status + 1, status_line)) {
			found += 1;
		}
	}

	free (buffer);
	ERR_clear_error ();

	return found;

}

// writes the same request many times, each one in its own record, before reading any response
static void server_write_burst (RawTls *raw, const char *request) {

	const size_t length = strlen (request);
	for (unsigned int index = 0; index < SERVER_BURST_REQUESTS; index++) {
		size_t written = 0;
		test_check_int_eq (SSL_write_ex (raw->ssl, request, length, &written), 1, NULL);
	}

}

// like server_write_burst (), with each request split in two records: the first one leaves its headers incomplete
static void server_write_split_burst (RawTls *raw, const char *request) {

	const size_t length = strlen (request);
	const size_t half = length / 2;
	for (unsigned int index = 0; index < SERVER_BURST_REQUESTS; index++) {
		size_t written = 0;
		test_check_int_eq (SSL_write_ex (raw->ssl, request, half, &written), 1, NULL);
		test_check_int_eq (SSL_write_ex (raw->ssl, request + half, length - half, &written), 1, NULL);
	}

}

// a response that never comes fails the read instead of waiting for the alarm
static void server_read_timeout (const RawTls *raw) {

	struct timeval timeout = { (time_t) (TEST_WAIT_SECONDS * test_time_scale ()), 0 };
	test_check_int_eq (setsockopt (raw->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)), 0, NULL);

}

// requests that come together, each one in its own record, are all answered: with the event loop the records
// that one read brought wait in the TLS of the connection, and its poller does not report them again;
// the loop answers the ones of the default route by itself, the pool the ones of a handler
static void test_server_burst (const TestCertificates *certificates) {

	TlsServer *server = server_start_kept (server_settings (certificates), true);

	RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);

	server_write_burst (raw, server_default_request);
	test_check_unsigned_eq (server_read_responses (raw, server_ok_status, SERVER_BURST_REQUESTS), SERVER_BURST_REQUESTS, NULL);

	server_write_burst (raw, server_hello_request);
	test_check_unsigned_eq (server_read_responses (raw, server_ok_status, SERVER_BURST_REQUESTS), SERVER_BURST_REQUESTS, NULL);

	server_write_split_burst (raw, server_default_request);
	test_check_unsigned_eq (server_read_responses (raw, server_ok_status, SERVER_BURST_REQUESTS), SERVER_BURST_REQUESTS, NULL);

	server_write_split_burst (raw, server_hello_request);
	test_check_unsigned_eq (server_read_responses (raw, server_ok_status, SERVER_BURST_REQUESTS), SERVER_BURST_REQUESTS, NULL);

	// and the connection is still kept
	test_check_unsigned_eq (raw_tls_request (raw, server_hello_request, NULL, 0), 200, NULL);

	raw_tls_close (raw);

	server_stop (server);

}

// a client that never ends its handshake does not hold the others: the loop waits for its records in its poller
static void test_server_handshake_waits (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	const int silent = socket (AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (server->port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	test_check_int_eq (connect (silent, (struct sockaddr *) &address, sizeof (address)), 0, NULL);

	// half of a record header
	test_check_int_eq ((int) send (silent, server_partial_record, sizeof (server_partial_record), 0), (int) sizeof (server_partial_record), NULL);

	RawTlsOptions options = server_options (certificates);
	test_check_unsigned_eq (server_status (server, &options, server_hello_request, NULL), 200, NULL);

	(void) close (silent);

	server_stop (server);

}

// a client of TLS 1.3 that sends its hello and never reads, with the smallest socket: the flight of the cerver with
// the large certificate does not fit in it, it still waits in the output when the provider gives the key to the kernel
static RawTls *server_stuck_connect (const u16 port) {

	RawTls *raw = (RawTls *) calloc (1, sizeof (RawTls));
	test_check_ptr (raw);

	raw->fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (raw->fd >= 0, NULL);

	const int buffer = SERVER_STUCK_RECEIVE_BUFFER;
	test_check_int_eq (setsockopt (raw->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (buffer)), 0, NULL);
	const int segment = SERVER_STUCK_SEGMENT;
	test_check_int_eq (setsockopt (raw->fd, IPPROTO_TCP, TCP_MAXSEG, &segment, sizeof (segment)), 0, NULL);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	test_check_int_eq (connect (raw->fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);

	raw->ctx = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (raw->ctx);
	test_check_int_eq (SSL_CTX_set_min_proto_version (raw->ctx, TLS1_3_VERSION), 1, NULL);
	raw->ssl = SSL_new (raw->ctx);
	test_check_ptr (raw->ssl);
	// the client writes to its socket and reads from a memory that is always empty: with the socket, a cerver
	// that answered between the write of the hello and its read let the handshake end in this call
	BIO *answers = BIO_new (BIO_s_mem ());
	test_check_ptr (answers);
	(void) BIO_set_mem_eof_return (answers, SERVER_STUCK_RETRY);
	BIO *output = BIO_new_socket (raw->fd, BIO_NOCLOSE);
	test_check_ptr (output);
	SSL_set_bio (raw->ssl, answers, output);

	// the hello goes, and the handshake waits for an answer that is never read
	test_check_int_eq (fcntl (raw->fd, F_SETFL, fcntl (raw->fd, F_GETFL) | O_NONBLOCK), 0, NULL);
	test_check_int_eq (SSL_get_error (raw->ssl, SSL_connect (raw->ssl)), SSL_ERROR_WANT_READ, NULL);
	ERR_clear_error ();

	return raw;

}

// with kTLS, the records of the handshake that wait when the provider gives the key to the kernel are sent first:
// the event loop never waits for the socket to take them, so the clients that do not read do not hold the others
// (it waited up to TLS_CLOSE_TIMEOUT_MILLISECONDS for each one)
static void test_server_ktls_waits (const TestCertificates *certificates) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, certificates->large_chain, certificates->large_key), 0, NULL);
	tls_settings_set_ktls (settings, true);
	TlsServer *server = server_start (settings);

	const unsigned int count = SERVER_STUCK_CLIENTS * test_time_scale ();
	RawTls **stuck = (RawTls **) calloc (count, sizeof (RawTls *));
	test_check_ptr (stuck);
	for (unsigned int index = 0; index < count; index++) stuck[index] = server_stuck_connect (server->port);

	(void) usleep ((useconds_t) (test_milliseconds (SERVER_STUCK_PAUSE_MILLISECONDS) * SERVER_MICROSECONDS_PER_MILLISECOND));

	const double start = test_wait_now ();
	RawTlsOptions options = server_options (certificates);
	test_check_unsigned_eq (server_status (server, &options, server_hello_request, NULL), 200, NULL);
	const unsigned int elapsed = (unsigned int) ((test_wait_now () - start) * SERVER_MILLISECONDS_PER_SECOND);

	(void) printf ("\t\tkTLS with %u stuck clients: answered in %u ms\n", count, elapsed);
	test_check_true (elapsed < ((count * TLS_CLOSE_TIMEOUT_MILLISECONDS) / SERVER_STUCK_WAIT_PART));

	for (unsigned int index = 0; index < count; index++) raw_tls_close (stuck[index]);
	free (stuck);

	server_stop (server);

}

// a TCP connection that sends nothing: with threads it holds the thread of its handshake until the deadline
static int server_connect_silent (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	test_check_int_eq (connect (fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);

	return fd;

}

static u64 server_rejected (const TlsStats *stats) { return stats->failures[TLS_FAILURE_REJECTED]; }

static u64 server_closed (const TlsStats *stats) { return stats->failures[TLS_FAILURE_CLOSED]; }

// the encrypted bytes that wait in the output of a connection
static size_t server_tls_waiting (TlsConnection *tls) {

	(void) pthread_mutex_lock (&tls->mutex);
	const size_t waiting = tls->output.end - tls->output.start;
	(void) pthread_mutex_unlock (&tls->mutex);

	return waiting;

}

// a sender encrypts up to the mark of TLS_OUTPUT_FLUSH_MARK before it sends: with a client that does not read, what
// waits encrypted never passes the mark by more than a record, the rest of the response is not encrypted yet
static void test_server_flush_mark (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);

	size_t written = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, server_tracked_request, strlen (server_tracked_request), &written), 1, NULL);

	TlsConnection *tls = NULL;
	test_wait_until ((tls = __atomic_load_n (&server_tracked_tls, __ATOMIC_SEQ_CST)));

	size_t most = 0;
	for (unsigned int sample = 0; sample < SERVER_MARK_SAMPLES; sample++) {
		const size_t waiting = server_tls_waiting (tls);
		if (waiting > most) most = waiting;
		(void) usleep (1 << 12);
	}

	test_check_true (most <= SERVER_MARK_LIMIT);

	// the whole response still arrives
	char *buffer = (char *) malloc (SERVER_LARGE_SIZE);
	test_check_ptr (buffer);
	size_t total = 0;
	size_t read = 0;
	while ((total < SERVER_LARGE_SIZE) && (SSL_read_ex (raw->ssl, buffer, SERVER_LARGE_SIZE, &read) == 1)) total += read;
	test_check_true (total >= SERVER_LARGE_SIZE);
	free (buffer);

	raw_tls_close (raw);

	server_stop (server);

}

static double server_records_limit (void) {

	return test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

}

// what the client writes stays in memory, the test decides when its bytes are sent
static BIO *server_records_start (RawTls *raw) {

	BIO *records = BIO_new (BIO_s_mem ());
	test_check_ptr (records);
	SSL_set0_wbio (raw->ssl, records);

	return records;

}

static void server_records_updates (RawTls *raw, const unsigned int n_updates, const int type) {

	for (unsigned int index = 0; index < n_updates; index++) {
		test_check_int_eq (SSL_key_update (raw->ssl, type), 1, NULL);
		test_check_int_eq (SSL_do_handshake (raw->ssl), 1, NULL);
	}

}

static void server_records_data (RawTls *raw, const char *data) {

	size_t written = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, data, strlen (data), &written), 1, NULL);

}

// a byte after each group of updates, the ones that a client can send in a row; returns how many bytes there are
static unsigned int server_records_parts (RawTls *raw, const unsigned int n_updates, const int type) {

	const unsigned int n_parts = n_updates / TLS_CONTROL_MESSAGES_MAX;
	for (unsigned int index = 0; index < n_parts; index++) {
		server_records_updates (raw, TLS_CONTROL_MESSAGES_MAX, type);
		server_records_data (raw, "a");
	}

	return n_parts;

}

static size_t server_records_queued (const int fd) {

	int queued = 0;
	test_check_int_eq (ioctl (fd, FIONREAD, &queued), 0, NULL);

	return (size_t) queued;

}

// sends up to size bytes of the records, and waits until all of them are in the socket of the cerver
static size_t server_records_send (const RawTls *raw, BIO *records, const int server_fd, const size_t size) {

	char *bytes = NULL;
	const size_t waiting = (size_t) BIO_get_mem_data (records, &bytes);
	const size_t sending = (size < waiting) ? size : waiting;
	const size_t expected = server_records_queued (server_fd) + sending;

	test_check_int_eq ((int) send (raw->fd, bytes, sending, 0), (int) sending, NULL);

	// what was sent leaves the memory
	char *sent = (char *) malloc (sending);
	test_check_ptr (sent);
	test_check_int_eq (BIO_read (records, sent, (int) sending), (int) sending, NULL);
	free (sent);

	const double limit = server_records_limit ();
	while ((server_records_queued (server_fd) < expected) && (test_wait_now () < limit)) (void) usleep (1 << 10);
	test_check_unsigned_eq (server_records_queued (server_fd), expected, NULL);

	return sending;

}

static void server_records_check_data (Socket *socket, const int flags, const char *expected) {

	char buffer[SERVER_RECORDS_BUFFER_SIZE] = { 0 };
	test_check_int_eq ((int) socket_receive (socket, buffer, sizeof (buffer) - 1, flags), (int) strlen (expected), NULL);
	test_check_str_eq (buffer, expected, NULL);

}

// a read that does not wait and found no data: what was received was decrypted, so only the socket has more
static void server_records_check_none (Socket *socket) {

	char buffer[SERVER_RECORDS_BUFFER_SIZE] = { 0 };
	const ssize_t received = socket_receive (socket, buffer, sizeof (buffer), MSG_DONTWAIT);
	const int error = errno;
	test_check_int_eq ((int) received, -1, NULL);
	test_check_int_eq (error, EAGAIN, NULL);
	test_check_false (socket_pending (socket));

}

// a read that does not wait takes from the socket once at most, and none when it starts with records
// every part comes, whatever number of records is between them
static void server_records_check_turns (Socket *socket, const int server_fd, const unsigned int n_parts) {

	unsigned int parts = 0;
	unsigned int turns = 0;
	bool left = true;
	const double limit = server_records_limit ();
	while (left && (test_wait_now () < limit)) {
		const bool pending = socket_pending (socket);
		const size_t queued = server_records_queued (server_fd);

		char buffer[SERVER_RECORDS_BUFFER_SIZE] = { 0 };
		const ssize_t received = socket_receive (socket, buffer, sizeof (buffer), MSG_DONTWAIT);
		const int error = errno;
		test_check_true ((received == 1) || ((received == -1) && (error == EAGAIN)));
		if (received > 0) parts += 1;

		const size_t taken = queued - server_records_queued (server_fd);
		test_check_true (taken <= TLS_INPUT_SIZE);
		if (pending) test_check_unsigned_eq (taken, 0, NULL);
		if (taken) turns += 1;

		left = (server_records_queued (server_fd) > 0) || socket_pending (socket);
	}

	test_check_unsigned_eq (parts, n_parts, NULL);
	test_check_true (turns > 1);

}

// a client of TLS 1.3 whose request is held: the test reads the socket of the cerver
static Socket *server_records_connect (const TlsServer *server, const TestCertificates *certificates, RawTls **client) {

	RawTlsOptions options = server_options (certificates);
	options.min_version = TLS1_3_VERSION;
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);

	__atomic_store_n (&server_held_socket, NULL, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_held_released, false, __ATOMIC_SEQ_CST);
	server_records_data (raw, server_held_request);

	Socket *socket = NULL;
	const double limit = server_records_limit ();
	while (!(socket = __atomic_load_n (&server_held_socket, __ATOMIC_SEQ_CST)) && (test_wait_now () < limit)) {
		(void) usleep (1 << 10);
	}
	test_check_ptr (socket);

	*client = raw;

	return socket;

}

// records without data never hold the thread that reads without waiting: it takes from the socket once and returns.
// The records that one read brought are all handled before that, the poller of the connection would not report them
static void test_server_records (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	RawTls *raw = NULL;
	Socket *socket = server_records_connect (server, certificates, &raw);
	const int server_fd = socket->sock_fd;

	BIO *records = server_records_start (raw);

	// only records without data, as many as a client can send in a row
	server_records_updates (raw, TLS_CONTROL_MESSAGES_MAX - SERVER_RECORDS_FEW, SSL_KEY_UPDATE_NOT_REQUESTED);
	(void) server_records_send (raw, records, server_fd, SIZE_MAX);
	server_records_check_none (socket);
	test_check_unsigned_eq (server_records_queued (server_fd), 0, NULL);

	// records without data and then data, in the same read
	server_records_updates (raw, SERVER_RECORDS_FEW, SSL_KEY_UPDATE_NOT_REQUESTED);
	server_records_data (raw, "first");
	(void) server_records_send (raw, records, server_fd, SIZE_MAX);
	server_records_check_data (socket, MSG_DONTWAIT, "first");
	server_records_check_none (socket);

	// many records with data in the same read
	server_records_data (raw, "first");
	server_records_data (raw, "second");
	server_records_data (raw, "third");
	(void) server_records_send (raw, records, server_fd, SIZE_MAX);
	server_records_check_data (socket, MSG_DONTWAIT, "first");
	test_check_true (socket_pending (socket));
	server_records_check_data (socket, MSG_DONTWAIT, "second");
	test_check_true (socket_pending (socket));
	server_records_check_data (socket, MSG_DONTWAIT, "third");
	server_records_check_none (socket);

	// more records than the ones that a read takes, with data between them
	const unsigned int n_parts = server_records_parts (raw, SERVER_RECORDS_MANY, SSL_KEY_UPDATE_NOT_REQUESTED);
	test_check_true (server_records_send (raw, records, server_fd, SIZE_MAX) > TLS_INPUT_SIZE);
	server_records_check_turns (socket, server_fd, n_parts);

	// a record that arrives in two parts
	server_records_data (raw, "first");
	(void) server_records_send (raw, records, server_fd, SERVER_RECORDS_FEW);
	server_records_check_none (socket);
	(void) server_records_send (raw, records, server_fd, SIZE_MAX);
	server_records_check_data (socket, MSG_DONTWAIT, "first");

	// a read that waits returns with the data, whatever comes before it
	server_records_updates (raw, TLS_CONTROL_MESSAGES_MAX, SSL_KEY_UPDATE_NOT_REQUESTED);
	server_records_data (raw, "first");
	(void) server_records_send (raw, records, server_fd, SIZE_MAX);
	server_records_check_data (socket, 0, "first");

	__atomic_store_n (&server_held_released, true, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (raw_tls_response (raw, NULL, 0), 200, NULL);

	raw_tls_close (raw);

	server_stop (server);

}

// one record without data more than the ones that a client can send in a row fails its connection, also when its data
// came with it: in the same read, or after the ones of another one
static void test_server_records_limit (const TestCertificates *certificates, const int type, const bool apart) {

	TlsServer *server = server_start (server_settings (certificates));

	RawTls *raw = NULL;
	Socket *socket = server_records_connect (server, certificates, &raw);

	BIO *records = server_records_start (raw);

	server_records_updates (raw, TLS_CONTROL_MESSAGES_MAX, type);
	if (apart) {
		(void) server_records_send (raw, records, socket->sock_fd, SIZE_MAX);
		server_records_check_none (socket);
	}

	server_records_updates (raw, 1, type);
	server_records_data (raw, "first");
	(void) server_records_send (raw, records, socket->sock_fd, SIZE_MAX);

	char buffer[SERVER_RECORDS_BUFFER_SIZE] = { 0 };
	const ssize_t received = socket_receive (socket, buffer, sizeof (buffer), MSG_DONTWAIT);
	const int error = errno;
	test_check_int_eq ((int) received, -1, NULL);
	test_check_int_eq (error, ECONNRESET, NULL);

	__atomic_store_n (&server_held_released, true, __ATOMIC_SEQ_CST);

	raw_tls_close (raw);

	server_stop (server);

}

// after as many records without data as a client can send in a row, one of the application without bytes does not start
// their count again: the one that follows fails the connection. With one byte it does
static void test_server_records_empty (const TestCertificates *certificates, const size_t size) {

	static const unsigned char update[] = RAW_TLS_KEY_UPDATE;

	TlsServer *server = server_start (server_settings (certificates));

	RawTls *raw = NULL;
	Socket *socket = server_records_connect (server, certificates, &raw);

	BIO *records = server_records_start (raw);
	server_records_updates (raw, TLS_CONTROL_MESSAGES_MAX, SSL_KEY_UPDATE_NOT_REQUESTED);

	unsigned char record[SERVER_RECORDS_BUFFER_SIZE];
	size_t length = raw_tls_forge (
		raw, TLS_CONTROL_MESSAGES_MAX, 0, RAW_TLS_RECORD_APPLICATION, "a", size, record, sizeof (record)
	);
	test_check_true (length > 0);
	test_check_int_eq (BIO_write (records, record, (int) length), (int) length, NULL);

	length = raw_tls_forge (
		raw, TLS_CONTROL_MESSAGES_MAX, 1, RAW_TLS_RECORD_HANDSHAKE, update, sizeof (update), record, sizeof (record)
	);
	test_check_true (length > 0);
	test_check_int_eq (BIO_write (records, record, (int) length), (int) length, NULL);

	(void) server_records_send (raw, records, socket->sock_fd, SIZE_MAX);

	if (size) {
		server_records_check_data (socket, MSG_DONTWAIT, "a");
		server_records_check_none (socket);
	}

	else {
		char buffer[SERVER_RECORDS_BUFFER_SIZE] = { 0 };
		const ssize_t received = socket_receive (socket, buffer, sizeof (buffer), MSG_DONTWAIT);
		const int error = errno;
		test_check_int_eq ((int) received, -1, NULL);
		test_check_int_eq (error, ECONNRESET, NULL);
	}

	__atomic_store_n (&server_held_released, true, __ATOMIC_SEQ_CST);

	raw_tls_close (raw);

	server_stop (server);

}

// bytes that the client never reads take all of the socket of the cerver, the answers that come after them wait in the
// output. It is full when nothing fits in it for a while
static void server_answers_fill (const int fd) {

	static const char bytes[SERVER_ANSWERS_BUFFER_SIZE] = { 0 };

	unsigned int turns = 0;
	const double limit = server_records_limit ();
	while ((turns < SERVER_ANSWERS_FULL) && (test_wait_now () < limit)) {
		if (send (fd, bytes, sizeof (bytes), MSG_DONTWAIT | MSG_NOSIGNAL) > 0) turns = 0;

		else {
			turns += 1;
			(void) usleep (1 << 10);
		}
	}

	test_check_unsigned_eq (turns, SERVER_ANSWERS_FULL, NULL);

}

// reads in the cerver the records that ask for an answer until none is left, the client can read the answers
// meanwhile; returns the errno of the last read, and the most bytes that waited for the client
static int server_answers_read (const RawTls *raw, Socket *socket, const bool reads, size_t *most) {

	int error = EAGAIN;
	bool left = true;
	const double limit = server_records_limit ();
	while ((error == EAGAIN) && left && (test_wait_now () < limit)) {
		char buffer[SERVER_ANSWERS_BUFFER_SIZE];
		error = (socket_receive (socket, buffer, sizeof (buffer), MSG_DONTWAIT) > 0) ? EAGAIN : errno;

		const size_t waiting = server_tls_waiting (socket->tls);
		if (waiting > *most) *most = waiting;

		if (reads) {
			while (recv (raw->fd, buffer, sizeof (buffer), MSG_DONTWAIT) > 0);
		}

		left = (server_records_queued (socket->sock_fd) > 0) || socket_pending (socket) || (reads && waiting);
	}

	return error;

}

// the answers of the provider wait for a client that does not read them up to a limit, then its connection fails;
// a client that reads them never reaches it
static void test_server_answers (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	// the connections take the buffer of the socket that listens
	const int room = SERVER_ANSWERS_RECEIVE_SIZE;
	test_check_int_eq (setsockopt (server->cerver->sock, SOL_SOCKET, SO_RCVBUF, &room, sizeof (room)), 0, NULL);

	RawTls *raw = NULL;
	Socket *socket = server_records_connect (server, certificates, &raw);

	BIO *records = server_records_start (raw);

	size_t most = 0;
	for (unsigned int index = 0; index < SERVER_ANSWERS_READ; index++) {
		(void) server_records_parts (raw, SERVER_RECORDS_MANY, SSL_KEY_UPDATE_REQUESTED);
		(void) server_records_send (raw, records, socket->sock_fd, SIZE_MAX);
		test_check_int_eq (server_answers_read (raw, socket, true, &most), EAGAIN, NULL);
		test_check_unsigned_eq (server_tls_waiting (socket->tls), 0, NULL);
	}

	// the client sends everything before, one whose socket is full may not send more
	(void) server_records_parts (raw, SERVER_ANSWERS_UNREAD, SSL_KEY_UPDATE_REQUESTED);
	test_check_true (server_records_send (raw, records, socket->sock_fd, SIZE_MAX) > TLS_OUTPUT_ANSWERS_MAX);

	const int buffer = SERVER_ANSWERS_BUFFER_SIZE;
	test_check_int_eq (setsockopt (socket->sock_fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof (buffer)), 0, NULL);
	server_answers_fill (socket->sock_fd);

	most = 0;
	test_check_int_eq (server_answers_read (raw, socket, false, &most), ECONNRESET, NULL);
	test_check_true (most > 0);
	test_check_true (most <= (TLS_OUTPUT_ANSWERS_MAX + TLS_INPUT_SIZE));

	__atomic_store_n (&server_held_released, true, __ATOMIC_SEQ_CST);

	raw_tls_close (raw);

	server_stop (server);

}

// what a client sends with its records without data
typedef enum ServerFloodType {

	// the bytes of the body of a request between them
	SERVER_FLOOD_BODY			= 0,
	// the same, and the records ask for the ones of the cerver, that the client reads
	SERVER_FLOOD_REQUESTED		= 1,
	// the bytes of a frame of a WebSocket between them
	SERVER_FLOOD_FRAME			= 2,
	SERVER_FLOOD_TYPES			= 3

} ServerFloodType;

// a client that sends its records without data without a pause, and something that is answered at their end
typedef struct ServerFlood {

	RawTls *raw;
	BIO *records;
	BIO *answers;
	ServerFloodType type;
	size_t sent;
	bool answered;
	bool succeeded;

} ServerFlood;

static const char *server_flood_socket_request = "GET /socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";

// a text frame of 16 bits of length, with a mask of zeros
static const unsigned char server_flood_frame_head[] = { 0x81, 0xfe };
static const unsigned char server_flood_frame_mask[] = { 0, 0, 0, 0 };

// keeps the answers that came, once the socket can be read or written
static void server_flood_answers (const ServerFlood *flood) {

	struct pollfd fd = { flood->raw->fd, POLLIN | POLLOUT, 0 };
	(void) poll (&fd, 1, TEST_WAIT_SECONDS * 1000);

	char answers[SERVER_FLOOD_BUFFER_SIZE];
	ssize_t received = 1;
	while (received > 0) {
		received = recv (flood->raw->fd, answers, sizeof (answers), MSG_DONTWAIT);
		if (received > 0) (void) BIO_write (flood->answers, answers, (int) received);
	}

}

// keeps what is left until the cerver closes, the response is decrypted from all of it
static void server_flood_answers_end (const ServerFlood *flood) {

	char answers[SERVER_FLOOD_BUFFER_SIZE];
	ssize_t received = 1;
	while (received > 0) {
		received = recv (flood->raw->fd, answers, sizeof (answers), 0);
		if (received > 0) (void) BIO_write (flood->answers, answers, (int) received);
	}

	SSL_set0_rbio (flood->raw->ssl, flood->answers);

}

static void *server_flood_thread (void *flood_ptr) {

	ServerFlood *flood = (ServerFlood *) flood_ptr;

	char *bytes = NULL;
	const size_t size = (size_t) BIO_get_mem_data (flood->records, &bytes);

	const int flags = (flood->type == SERVER_FLOOD_REQUESTED) ? MSG_DONTWAIT : 0;
	bool sending = true;
	while (sending && (flood->sent < size)) {
		if (flood->type == SERVER_FLOOD_REQUESTED) server_flood_answers (flood);

		const ssize_t sent = send (flood->raw->fd, bytes + flood->sent, size - flood->sent, flags);
		if (sent > 0) (void) __atomic_add_fetch (&flood->sent, (size_t) sent, __ATOMIC_SEQ_CST);
		else sending = (sent < 0) && (errno == EAGAIN);
	}

	if (flood->type == SERVER_FLOOD_REQUESTED) server_flood_answers_end (flood);

	if (flood->type == SERVER_FLOOD_FRAME) {
		// the same message comes back
		char message[SERVER_FLOOD_BUFFER_SIZE] = { 0 };
		size_t read = 0;
		flood->succeeded = (SSL_read_ex (flood->raw->ssl, message, sizeof (message), &read) == 1)
			&& ((unsigned char) message[0] == server_flood_frame_head[0]);
	}

	else flood->succeeded = (raw_tls_response (flood->raw, NULL, 0) == 200);

	__atomic_store_n (&flood->answered, true, __ATOMIC_SEQ_CST);

	return NULL;

}

// makes everything that the client sends, a WebSocket is opened before
static void server_flood_create (ServerFlood *flood) {

	RawTls *raw = flood->raw;

	const unsigned int n_records = tls_test_flood_records (test_time_scale ());
	const unsigned int n_bytes = n_records / TLS_CONTROL_MESSAGES_MAX;

	if (flood->type == SERVER_FLOOD_FRAME) {
		test_check_unsigned_eq (raw_tls_request (raw, server_flood_socket_request, NULL, 0), 101, NULL);
	}

	flood->records = server_records_start (raw);

	if (flood->type == SERVER_FLOOD_REQUESTED) {
		flood->answers = BIO_new (BIO_s_mem ());
		test_check_ptr (flood->answers);

		// all of the answers fit in the socket, a thread that reads late does not fail the connection
		const int buffer = SERVER_FLOOD_ANSWERS_SIZE;
		test_check_int_eq (setsockopt (raw->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (buffer)), 0, NULL);
	}

	if (flood->type == SERVER_FLOOD_FRAME) {
		const unsigned char length[] = { (unsigned char) (n_bytes >> 8), (unsigned char) (n_bytes & 0xff) };
		size_t written = 0;
		test_check_int_eq (SSL_write_ex (raw->ssl, server_flood_frame_head, sizeof (server_flood_frame_head), &written), 1, NULL);
		test_check_int_eq (SSL_write_ex (raw->ssl, length, sizeof (length), &written), 1, NULL);
		test_check_int_eq (SSL_write_ex (raw->ssl, server_flood_frame_mask, sizeof (server_flood_frame_mask), &written), 1, NULL);
	}

	else {
		char head[SERVER_FLOOD_BUFFER_SIZE];
		(void) snprintf (head, sizeof (head), SERVER_FLOOD_BODY_REQUEST, n_bytes);
		server_records_data (raw, head);
	}

	(void) server_records_parts (
		raw, n_records,
		(flood->type == SERVER_FLOOD_REQUESTED) ? SSL_KEY_UPDATE_REQUESTED : SSL_KEY_UPDATE_NOT_REQUESTED
	);

}

// the seconds of a close that only waits for a method that already ended: less than its close timeout
#define SERVER_LAST_SECONDS					2

// the answer of a message goes before the one of the close that came with it, in the same record (wss)
static void test_server_last_answer (const TestCertificates *certificates) {

	// a text and a close with 1000, with masks of zeros, and what the cerver sends for them
	static const unsigned char sent[] = {
		0x81, 0x84, 0, 0, 0, 0, 'l', 'a', 's', 't',
		0x88, 0x82, 0, 0, 0, 0, 0x03, 0xe8
	};

	static const unsigned char expected[] = { 0x81, 0x04, 'l', 'a', 's', 't', 0x88, 0x02, 0x03, 0xe8 };

	TlsServer *server = server_start (server_settings (certificates));

	RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);
	test_check_unsigned_eq (raw_tls_request (raw, server_flood_socket_request, NULL, 0), 101, NULL);

	const double start = test_wait_now ();
	size_t written = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, sent, sizeof (sent), &written), 1, NULL);

	unsigned char received[sizeof (expected)];
	size_t length = 0;
	size_t last = 1;
	while ((length < sizeof (received)) && last) {
		last = 0;
		(void) SSL_read_ex (raw->ssl, received + length, sizeof (received) - length, &last);
		length += last;
	}

	test_check_unsigned_eq (length, sizeof (expected), "the answers did not arrive");
	test_check (!memcmp (received, expected, sizeof (expected)), "the answer of the message is not before the close");
	if (!tls_test_under_valgrind ()) {
		test_check ((test_wait_now () - start) < (double) SERVER_LAST_SECONDS, "the close waited for its timeout");
	}

	raw_tls_close (raw);
	server_stop (server);

}

// the pings of a client that does not read, and the limit of the queue of its WebSocket
#define SERVER_PINGS						(1 << 12)
#define SERVER_PINGS_QUEUE					(1 << 16)

// the bytes before the payload of a masked control frame
#define SERVER_PINGS_HEAD					6

// a binary message of a client with a mask of zeros, and the most of them that a test sends
#define SERVER_PINGS_MESSAGE_SIZE			(1 << 14)
#define SERVER_PINGS_MESSAGES				(1 << 12)

// the message that comes with a ping
#define SERVER_PINGS_ECHO_SIZE				100

// the buffers of the sockets that are full with a few echoes
#define SERVER_PINGS_BUFFER					(1 << 13)

// sends a message, that has its echo
static void server_pings_message (const RawTls *raw) {

	unsigned char message[sizeof (server_flood_frame_mask) * 2 + SERVER_PINGS_MESSAGE_SIZE] = {
		0x82, 0xfe, SERVER_PINGS_MESSAGE_SIZE >> 8, SERVER_PINGS_MESSAGE_SIZE & 0xff
	};

	size_t written = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, message, sizeof (message), &written), 1, NULL);
	(void) usleep (1 << 10);

}

// sends messages until the queue has no place for their echoes, and reads what the cerver counted
static void server_pings_full (
	HttpCerver *http_cerver, const RawTls *raw, const u64 dropped, HttpWebSocketStats *stats
) {

	(void) memset (stats, 0, sizeof (HttpWebSocketStats));
	for (unsigned int sent = 0; (stats->n_dropped < dropped) && (sent < SERVER_PINGS_MESSAGES); sent++) {
		server_pings_message (raw);
		test_check_unsigned_eq (http_cerver_web_socket_get_stats (http_cerver, stats), 0, NULL);
	}

	test_check (stats->n_dropped >= dropped, "the queue always had a place");

}

// reads until the pong of the last ping: the echoes that found a place after it can come in the same read
static void server_pings_last (const RawTls *raw, const unsigned char *expected) {

	const size_t size = HTTP_WEB_SOCKET_CONTROL_MAX_SIZE;
	unsigned char buffer[SERVER_PINGS_MESSAGE_SIZE + HTTP_WEB_SOCKET_CONTROL_MAX_SIZE] = { 0 };

	size_t length = 0;
	while (!memmem (buffer, size + length, expected, size)) {
		// a pong can come in two reads
		(void) memmove (buffer, buffer + length, size);

		const int result = SSL_read_ex (raw->ssl, buffer + size, SERVER_PINGS_MESSAGE_SIZE, &length);
		test_check_int_eq (result, 1, "the last ping has no pong");
	}

}

// the pings of a client that does not read respect the limit of the queue with the encrypted bytes too, and the last
// one has its pong when it reads
static void test_server_pings (const TestCertificates *certificates) {

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);

	server->port = server_port++;
	server->cerver = server_create (server->port, server_settings (certificates));

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_web_socket_queue (http_cerver, SERVER_PINGS_QUEUE, HTTP_WEB_SOCKET_OVERFLOW_DROP);
	server_run (server);

	RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);
	test_check_unsigned_eq (raw_tls_request (raw, server_flood_socket_request, NULL, 0), 101, NULL);

	// the echoes fill the socket and the queue
	HttpWebSocketStats stats;
	server_pings_full (http_cerver, raw, 1, &stats);

	unsigned char ping[SERVER_PINGS_HEAD + HTTP_WEB_SOCKET_CONTROL_MAX_SIZE] = {
		0x89, 0x80 | HTTP_WEB_SOCKET_CONTROL_MAX_SIZE
	};
	for (unsigned int number = 0; number < SERVER_PINGS; number++) {
		(void) memcpy (ping + SERVER_PINGS_HEAD, &number, sizeof (number));
		size_t written = 0;
		test_check_int_eq (SSL_write_ex (raw->ssl, ping, sizeof (ping), &written), 1, NULL);
	}

	// an echo more has no place, so all the pings were read
	server_pings_full (http_cerver, raw, stats.n_dropped + 1, &stats);
	test_check (stats.n_queued_bytes <= (SERVER_PINGS_QUEUE << 1), "the pongs made the queue bigger than its limit");

	server_pings_last (raw, ping + SERVER_PINGS_HEAD);

	raw_tls_close (raw);
	server_stop (server);

}

// the socket of the cerver for the connection of a client, both are of this process
static int server_pings_socket (const RawTls *raw) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	socklen_t size = sizeof (address);
	test_check_int_eq (getsockname (raw->fd, (struct sockaddr *) &address, &size), 0, NULL);

	int found = -1;
	for (int fd = 0; (found < 0) && (fd < (int) sysconf (_SC_OPEN_MAX)); fd++) {
		struct sockaddr_in peer;
		(void) memset (&peer, 0, sizeof (peer));
		size = sizeof (peer);
		if (!getpeername (fd, (struct sockaddr *) &peer, &size) && (peer.sin_port == address.sin_port)) found = fd;
	}

	test_check_int_gt (found, -1);

	return found;

}

// a pong has its place in the queue before the echo of the message that came with its ping: both are in the same record
static void test_server_pings_echo (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);
	test_check_unsigned_eq (raw_tls_request (raw, server_flood_socket_request, NULL, 0), 101, NULL);

	const int buffer = SERVER_PINGS_BUFFER;
	test_check_int_eq (setsockopt (raw->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (int)), 0, NULL);
	test_check_int_eq (setsockopt (server_pings_socket (raw), SOL_SOCKET, SO_SNDBUF, &buffer, sizeof (int)), 0, NULL);

	unsigned char sent[(SERVER_PINGS_HEAD * 2) + HTTP_WEB_SOCKET_CONTROL_MAX_SIZE + SERVER_PINGS_ECHO_SIZE] = {
		0x89, 0x80 | HTTP_WEB_SOCKET_CONTROL_MAX_SIZE
	};
	unsigned char *message = sent + SERVER_PINGS_HEAD + HTTP_WEB_SOCKET_CONTROL_MAX_SIZE;
	(void) memset (sent + SERVER_PINGS_HEAD, 'p', HTTP_WEB_SOCKET_CONTROL_MAX_SIZE);
	message[0] = 0x82;
	message[1] = 0x80 | SERVER_PINGS_ECHO_SIZE;

	// the client does not read, so the socket is full once an echo stays in the queue
	HttpWebSocketStats stats;
	(void) memset (&stats, 0, sizeof (HttpWebSocketStats));
	const HttpCerver *http_cerver = (const HttpCerver *) server->cerver->cerver_data;
	for (unsigned int idx = 0; !stats.n_queued_bytes && (idx < SERVER_PINGS_MESSAGES); idx++) {
		server_pings_message (raw);
		test_check_unsigned_eq (http_cerver_web_socket_get_stats (http_cerver, &stats), 0, NULL);
	}

	size_t written = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, sent, sizeof (sent), &written), 1, NULL);

	server_pings_last (raw, sent + SERVER_PINGS_HEAD);

	raw_tls_close (raw);
	server_stop (server);

}

// the other clients of an event loop have their turn while a client sends records without data: a new one is answered
// before what comes at the end of those records, that is answered too
static void test_server_flood (const TestCertificates *certificates, const ServerFloodType type) {

	TlsServer *server = server_start (server_settings (certificates));

	RawTlsOptions options = server_options (certificates);
	options.min_version = TLS1_3_VERSION;

	ServerFlood flood;
	(void) memset (&flood, 0, sizeof (ServerFlood));
	flood.type = type;
	flood.raw = raw_tls_connect (server->port, &options);
	test_check_true (flood.raw->connected);
	server_read_timeout (flood.raw);
	server_flood_create (&flood);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_flood_thread, &flood), 0, NULL);

	const double limit = server_records_limit ();
	while ((__atomic_load_n (&flood.sent, __ATOMIC_SEQ_CST) < SERVER_FLOOD_STARTED) && (test_wait_now () < limit)) {
		(void) usleep (1 << 10);
	}
	test_check_true (__atomic_load_n (&flood.sent, __ATOMIC_SEQ_CST) >= SERVER_FLOOD_STARTED);

	test_check_unsigned_eq (server_status (server, &options, server_hello_request, NULL), 200, NULL);
	if (!tls_test_under_valgrind ()) test_check_false (__atomic_load_n (&flood.answered, __ATOMIC_SEQ_CST));

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_true (flood.succeeded);

	raw_tls_close (flood.raw);

	server_stop (server);

}

// what a client sends slowly, none of it brings a request to the cerver
typedef enum ServerSlowType {

	// records without data, before its request
	SERVER_SLOW_RECORDS			= 0,
	// a record that never ends
	SERVER_SLOW_PART			= 1,
	// the first message of the handshake
	SERVER_SLOW_HANDSHAKE		= 2,
	// records without data in a connection of HTTP/2
	SERVER_SLOW_HTTP2			= 3,
	// what comes after a request that was rejected
	SERVER_SLOW_REJECTED		= 4,
	SERVER_SLOW_TYPES			= 5

} ServerSlowType;

typedef struct ServerSlow {

	pthread_t thread;
	RawTls *raw;
	int fd;
	BIO *records;
	bool closed;

} ServerSlow;

static const char *server_slow_bad_request = "NOT A REQUEST\r\n\r\n";

// the header of a record of a handshake with more bytes than the ones that are sent
static const unsigned char server_slow_hello[] = { 0x16, 0x03, 0x01, 0x20, 0x00, 0x01, 0x00, 0x1f, 0xfc, 0x03, 0x03 };

static void server_sleep (const unsigned int milliseconds) {

	(void) usleep ((useconds_t) (milliseconds * test_time_scale () * 1000));

}

// sends until the cerver closes the connection, for some deadlines at most
static void *server_slow_thread (void *slow_ptr) {

	ServerSlow *slow = (ServerSlow *) slow_ptr;

	char *bytes = NULL;
	const size_t size = (size_t) BIO_get_mem_data (slow->records, &bytes);
	const size_t piece = size / ((SERVER_SLOW_TIMEOUT / SERVER_SLOW_PAUSE) * SERVER_SLOW_DEADLINES);

	for (size_t sent = 0; !slow->closed && ((sent + piece) <= size); sent += piece) {
		slow->closed = (send (slow->fd, bytes + sent, piece, MSG_NOSIGNAL) < 0);
		if (!slow->closed) server_sleep (SERVER_SLOW_PAUSE);
	}

	return NULL;

}

static void server_slow_start (
	ServerSlow *slow, const TlsServer *server, const TestCertificates *certificates, const ServerSlowType type
) {

	(void) memset (slow, 0, sizeof (ServerSlow));

	if (type == SERVER_SLOW_HANDSHAKE) {
		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (address));
		address.sin_family = AF_INET;
		address.sin_port = htons (server->port);
		address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

		slow->fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check_int_eq (connect (slow->fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);

		slow->records = BIO_new (BIO_s_mem ());
		test_check_ptr (slow->records);
		(void) BIO_write (slow->records, server_slow_hello, sizeof (server_slow_hello));

		const char zeros[SERVER_RECORDS_BUFFER_SIZE] = { 0 };
		for (unsigned int index = 0; index < SERVER_RECORDS_BUFFER_SIZE; index++) (void) BIO_write (slow->records, zeros, sizeof (zeros));
	}

	else {
		RawTlsOptions options = server_options (certificates);
		options.min_version = TLS1_3_VERSION;
		if (type == SERVER_SLOW_HTTP2) {
			options.alpn = server_alpn_h2;
			options.alpn_size = sizeof (server_alpn_h2);
		}

		slow->raw = raw_tls_connect (server->port, &options);
		test_check_true (slow->raw->connected);
		slow->fd = slow->raw->fd;
		if (type == SERVER_SLOW_REJECTED) server_records_data (slow->raw, server_slow_bad_request);
		slow->records = server_records_start (slow->raw);

		if ((type == SERVER_SLOW_PART) || (type == SERVER_SLOW_REJECTED)) {
			char data[SERVER_SLOW_RECORD_SIZE + 1];
			(void) memset (data, 'a', SERVER_SLOW_RECORD_SIZE);
			data[SERVER_SLOW_RECORD_SIZE] = '\0';
			server_records_data (slow->raw, data);
		}

		else server_records_updates (slow->raw, TLS_CONTROL_MESSAGES_MAX, SSL_KEY_UPDATE_NOT_REQUESTED);
	}

	test_check_int_eq (pthread_create (&slow->thread, NULL, server_slow_thread, slow), 0, NULL);

}

static void server_slow_end (ServerSlow *slow) {

	if (slow->raw) raw_tls_close (slow->raw);

	else {
		BIO_free (slow->records);
		(void) close (slow->fd);
	}

}

static TlsServer *server_slow_create (const TestCertificates *certificates) {

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);

	TlsSettings *settings = server_settings (certificates);
	tls_settings_set_handshake_timeout_milliseconds (settings, SERVER_SLOW_TIMEOUT * test_time_scale ());

	server->port = server_port++;
	server->cerver = server_create (server->port, settings);

	return server;

}

static void server_slow_configure (TlsServer *server, const ServerSlowType type) {

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_headers_timeout_milliseconds (http_cerver, SERVER_SLOW_TIMEOUT * test_time_scale ());

	if (type == SERVER_SLOW_HTTP2) {
		Http2Settings http2;
		http2_settings_init (&http2);
		http2.settings_timeout = test_time_scale ();
		test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);
		test_check_unsigned_eq (http_cerver_set_http2_settings (http_cerver, &http2), 0, NULL);
	}

}

// before half of what the slow clients send
static void server_slow_check_time (const double start) {

	const double limit = (double) (SERVER_SLOW_TIMEOUT * (SERVER_SLOW_DEADLINES / 2) * test_time_scale ()) / 1000;
	test_check_true ((test_wait_now () - start) < limit);

}

// what the client of a rejected request sends is read for longer, no thread that handles requests waits for it;
// a cerver that is stopped does not wait for it
static bool server_slow_goes_on (const ServerSlowType type, const bool stops) {

	return (type == SERVER_SLOW_REJECTED) && !stops;

}

// as many slow clients as threads: each one is closed when its deadline passes, although it never stops sending.
// A client that waits for a thread is answered then, or a cerver that is stopped ends
static void test_server_slow (const TestCertificates *certificates, const ServerSlowType type, const bool stops) {

	TlsServer *server = server_slow_create (certificates);
	server_slow_configure (server, type);
	server_run (server);

	ServerSlow slow[SERVER_THREADS];
	for (unsigned int index = 0; index < SERVER_THREADS; index++) server_slow_start (&slow[index], server, certificates, type);

	// all of them have a thread
	server_sleep (SERVER_SLOW_PAUSE * 2);

	const double start = test_wait_now ();

	if (stops) server_stop (server);

	else {
		const RawTlsOptions options = server_options (certificates);
		test_check_unsigned_eq (server_status (server, &options, server_close_request, NULL), 200, NULL);
	}

	server_slow_check_time (start);

	for (unsigned int index = 0; index < SERVER_THREADS; index++) {
		test_check_int_eq (pthread_join (slow[index].thread, NULL), 0, NULL);
		test_check_true (slow[index].closed || server_slow_goes_on (type, stops));
		server_slow_end (&slow[index]);
	}

	if (!stops) server_stop (server);

}

// a record that takes longer than the idle timeout to arrive goes on, as the same bytes without TLS do,
// and the deadline of the request ends it
static void test_server_slow_body (const TestCertificates *certificates, const bool expires) {

	TlsServer *server = server_slow_create (certificates);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_idle_timeout_milliseconds (http_cerver, SERVER_SLOW_IDLE_TIMEOUT * test_time_scale ());
	if (expires) http_cerver_set_request_timeout_milliseconds (http_cerver, SERVER_SLOW_IDLE_TIMEOUT * test_time_scale ());

	server_run (server);

	const RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);

	char request[SERVER_FLOOD_BUFFER_SIZE];
	(void) snprintf (request, sizeof (request), SERVER_FLOOD_BODY_REQUEST, SERVER_SLOW_BODY_SIZE);
	server_records_data (raw, request);

	BIO *records = server_records_start (raw);
	char body[SERVER_SLOW_BODY_SIZE + 1];
	(void) memset (body, 'a', SERVER_SLOW_BODY_SIZE);
	body[SERVER_SLOW_BODY_SIZE] = '\0';
	server_records_data (raw, body);

	char *bytes = NULL;
	const size_t size = (size_t) BIO_get_mem_data (records, &bytes);
	const size_t piece = (size / SERVER_SLOW_BODY_PARTS) + 1;

	bool closed = false;
	for (size_t sent = 0; !closed && (sent < size); sent += piece) {
		const size_t left = size - sent;
		closed = (send (raw->fd, bytes + sent, (left < piece) ? left : piece, MSG_NOSIGNAL) < 0);
		server_sleep (SERVER_SLOW_PAUSE);
	}

	const unsigned int status = raw_tls_response (raw, NULL, 0);
	if (expires) test_check_true (closed || (status != 200));
	else test_check_unsigned_eq (status, 200, NULL);

	raw_tls_close (raw);

	server_stop (server);

}

static void server_unread_create (void) {

	// valgrind encrypts and decrypts less in the time that a drain gives to a client that reads
	if (tls_test_under_valgrind ()) server_unread_size = SERVER_UNREAD_SIZE_VALGRIND;

	server_unread_body = (char *) malloc (server_unread_size);
	test_check_ptr (server_unread_body);
	(void) memset (server_unread_body, 'a', server_unread_size);

	(void) memcpy (server_unread_file, SERVER_UNREAD_FILE, sizeof (server_unread_file));
	const int fd = mkstemp (server_unread_file);
	test_check_int_gt (fd, -1);
	test_check_true (write (fd, server_unread_body, server_unread_size) == (ssize_t) server_unread_size);
	(void) close (fd);

}

static void server_unread_delete (void) {

	(void) unlink (server_unread_file);

	free (server_unread_body);
	server_unread_body = NULL;

}

// the data of a cerver is only released when it was drained
static void server_unread_release (void *released_ptr) {

	(void) __atomic_add_fetch ((unsigned int *) released_ptr, 1, __ATOMIC_SEQ_CST);

}

static void *server_unread_stop_thread (void *server_ptr) {

	server_stop ((TlsServer *) server_ptr);

	return NULL;

}

// the bytes of the body of a response that a client reads until its connection ends
static size_t server_unread_read (RawTls *raw) {

	char *buffer = (char *) malloc (SERVER_UNREAD_PIECE);
	test_check_ptr (buffer);

	size_t total = 0;
	size_t read = 0;
	while (SSL_read_ex (raw->ssl, buffer, SERVER_UNREAD_PIECE, &read) == 1) total += read;

	free (buffer);

	return total;

}

// a cerver that stops while it sends a response to a client that does not read it: the response is cancelled in the grace
// of the drain, before the time of its sends, and one that is read after the drain still arrives complete
static void test_server_drain_unread (
	const TestCertificates *certificates, const char *path, const bool ktls, const bool reads
) {

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);

	TlsSettings *settings = server_settings (certificates);
	tls_settings_set_ktls (settings, ktls);

	server->port = server_port++;
	server->cerver = server_create (server->port, settings);
	http_cerver_set_custom_data ((HttpCerver *) server->cerver->cerver_data, &server_unread_released);
	http_cerver_set_delete_custom_data ((HttpCerver *) server->cerver->cerver_data, server_unread_release);
	cerver_set_drain_timeout (server->cerver, SERVER_UNREAD_DRAIN_TIMEOUT);
	http_cerver_set_send_timeout_milliseconds (
		(HttpCerver *) server->cerver->cerver_data, test_milliseconds (SERVER_UNREAD_SEND_TIMEOUT)
	);

	server_run (server);

	const RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);

	char request[SERVER_BODY_SIZE];
	(void) snprintf (request, sizeof (request), SERVER_UNREAD_REQUEST, path);
	server_records_data (raw, request);

	// the sockets fill
	server_sleep (SERVER_UNREAD_PAUSE);
	test_check_true ((server_stats (server).ktls_send > 0) == ktls);

	const unsigned int released = __atomic_load_n (&server_unread_released, __ATOMIC_SEQ_CST);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_unread_stop_thread, server), 0, NULL);

	if (reads) {
		(void) sleep (SERVER_UNREAD_READ_SLEEP);
		test_check (server_unread_read (raw) > server_unread_size, "a response that was read was cancelled");
	}

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (
		__atomic_load_n (&server_unread_released, __ATOMIC_SEQ_CST), released + 1,
		"the cerver was not drained: it still sends to a client that does not read"
	);

	raw_tls_close (raw);

}

// the time of the sends ends a file that its client does not read: what the sockets had is all that it gets later
static void test_server_unread_timeout (const TestCertificates *certificates, const bool ktls) {

	TlsSettings *settings = server_settings (certificates);
	tls_settings_set_ktls (settings, ktls);

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);

	server->port = server_port++;
	server->cerver = server_create (server->port, settings);
	http_cerver_set_send_timeout_milliseconds (
		(HttpCerver *) server->cerver->cerver_data, test_milliseconds (SERVER_UNREAD_SHORT_TIMEOUT)
	);
	server_run (server);

	const RawTlsOptions options = server_options (certificates);
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);

	char request[SERVER_BODY_SIZE];
	(void) snprintf (request, sizeof (request), SERVER_UNREAD_REQUEST, "file");
	server_records_data (raw, request);

	server_sleep (SERVER_UNREAD_LATE_PAUSE);
	test_check_true ((server_stats (server).ktls_send > 0) == ktls);

	// under valgrind the sockets can have the whole file, that is smaller
	const size_t received = server_unread_read (raw);
	if (!tls_test_under_valgrind ()) {
		test_check (received < server_unread_size, "the file was sent after the time of its sends");
	}

	raw_tls_close (raw);
	server_stop (server);

}

// the bytes of the body of a response that a client takes in parts, with a pause after each one, until it ends
static size_t server_renew_read (RawTls *raw) {

	const size_t part = (server_unread_size / SERVER_RENEW_PARTS) + 1;
	char *buffer = (char *) malloc (part + 1);
	test_check_ptr (buffer);

	size_t total = 0;
	size_t headers = 0;
	size_t read = 0;
	bool ended = false;
	while (!ended) {
		size_t taken = 0;
		while (!ended && (taken < part)) {
			ended = (SSL_read_ex (raw->ssl, buffer, part - taken, &read) != 1);
			if (!ended) {
				if (!total) {
					buffer[read] = '\0';
					const char *body = strstr (buffer, "\r\n\r\n");
					test_check_ptr (body);
					headers = (size_t) (body - buffer) + 4;
				}

				taken += read;
				total += read;
			}
		}

		if (!ended) server_sleep (SERVER_RENEW_PAUSE);
	}

	free (buffer);

	return total - headers;

}

// a client of TLS that takes its response for longer than its send timeout has all of it, and with the renewal of the
// deadline off it does not
static void test_server_renew (
	const TestCertificates *certificates, const char *path, const bool ktls, const bool progress
) {

	TlsSettings *settings = server_settings (certificates);
	tls_settings_set_ktls (settings, ktls);

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);

	server->port = server_port++;
	server->cerver = server_create (server->port, settings);

	// only a send timeout that nobody chose is renewed, and a test can not wait for the 32 seconds of the default: a
	// short one is written in its field, that does not count as chosen
	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver->send_timeout = test_milliseconds (SERVER_RENEW_TIMEOUT);
	http_cerver_set_send_progress (http_cerver, progress);
	// no deadline is renewed without the relief of the pools, that is off by default
	http_cerver_set_send_pressure_relief (http_cerver, true);
	test_check_true (http_cerver_get_send_pressure_relief (http_cerver));

	server_run (server);

	RawTlsOptions options = server_options (certificates);
	options.receive_buffer = SERVER_RENEW_RECEIVE_BUFFER;
	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);
	server_read_timeout (raw);

	char request[SERVER_BODY_SIZE];
	(void) snprintf (request, sizeof (request), SERVER_RENEW_REQUEST, path);

	const double start = test_wait_now ();
	server_records_data (raw, request);

	const size_t received = server_renew_read (raw);
	const double seconds = test_wait_now () - start;

	test_check_true ((server_stats (server).ktls_send > 0) == ktls);

	if (progress) {
		test_check (received == server_unread_size, "a client of TLS that took its response was not sent all of it");
		test_check (
			seconds > ((2.0 * (double) test_milliseconds (SERVER_RENEW_TIMEOUT)) / SERVER_MILLISECONDS_PER_SECOND),
			"the response did not take more than two send timeouts: the test did not need its deadline to be renewed"
		);
	}

	// under valgrind the sockets can have the whole response, that is smaller
	else if (!tls_test_under_valgrind ()) {
		test_check (received < server_unread_size, "the response was sent after its send timeout with the renewal off");
	}

	raw_tls_close (raw);
	server_stop (server);

}

static void test_server_drain_unread_types (const TestCertificates *certificates) {

	server_unread_create ();

	test_server_drain_unread (certificates, "body", false, false);
	test_server_drain_unread (certificates, "file", false, false);
	test_server_drain_unread (certificates, "stream", false, false);
	test_server_drain_unread (certificates, "body", false, true);
	test_server_drain_unread (certificates, "file", false, true);

	test_server_unread_timeout (certificates, false);

	test_server_renew (certificates, "body", false, true);
	test_server_renew (certificates, "file", false, true);
	test_server_renew (certificates, "body", false, false);

	if (test_ktls_check ("a client that does not read")) {
		test_server_unread_timeout (certificates, true);
		test_server_renew (certificates, "body", true, true);
		test_server_renew (certificates, "file", true, true);
		test_server_drain_unread (certificates, "body", true, false);
		test_server_drain_unread (certificates, "file", true, false);
		test_server_drain_unread (certificates, "stream", true, false);
		test_server_drain_unread (certificates, "body", true, true);
		test_server_drain_unread (certificates, "file", true, true);
	}

	server_unread_delete ();

}

// a client that sends its whole body before it reads finds the response of a request that was rejected with its headers
static void test_server_rejected_body (const TestCertificates *certificates) {

	TlsServer *server = server_start (server_settings (certificates));

	static const char *expects[] = { "", "Expect: 100-continue\r\n" };
	for (unsigned int index = 0; index < (sizeof (expects) / sizeof (expects[0])); index++) {
		const RawTlsOptions options = server_options (certificates);
		RawTls *raw = raw_tls_connect (server->port, &options);
		test_check_true (raw->connected);

		char head[SERVER_NAME_SIZE * 2] = { 0 };
		const int length = snprintf (
			head, sizeof (head), "POST /echo HTTP/1.1\r\nHost: localhost\r\n%sContent-Length: %zu\r\n\r\n",
			expects[index], (size_t) HTTP_CERVER_DEFAULT_MAX_BODY_SIZE + 1
		);
		test_check_int_eq (SSL_write (raw->ssl, head, length), length, NULL);

		for (unsigned int piece = 0; piece < SERVER_REJECTED_PIECES; piece++) {
			size_t written = 0;
			test_check_int_eq (SSL_write_ex (raw->ssl, server_large, SERVER_LARGE_SIZE, &written), 1, NULL);
		}

		test_check_unsigned_eq (raw_tls_response (raw, NULL, 0), 413, NULL);

		raw_tls_close (raw);
	}

	server_stop (server);

}

// a certificate that expires before TLS_CERTIFICATE_EXPIRY_WARNING_DAYS is a warning of the start of its cerver,
// that goes to stderr: the test reads it from a file while the cerver starts
static void test_server_expiry_warning (const TestCertificates *certificates) {

	char path[] = SERVER_LOG_TEMPLATE;
	const int log = mkstemp (path);
	test_check_int_gt (log, -1);

	const int saved = dup (STDERR_FILENO);
	test_check_int_eq (dup2 (log, STDERR_FILENO), STDERR_FILENO, NULL);

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, certificates->expiring_chain, certificates->expiring_key), 0, NULL);
	TlsServer *server = server_start (settings);

	test_check_int_eq (dup2 (saved, STDERR_FILENO), STDERR_FILENO, NULL);
	(void) close (saved);

	char logged[SERVER_LOG_SIZE] = { 0 };
	const ssize_t logged_size = pread (log, logged, sizeof (logged) - 1, 0);
	test_check_true (logged_size > 0);
	test_check_ptr (strstr (logged, server_expiry_warning));

	(void) close (log);
	(void) unlink (path);

	TlsStats stats = server_stats (server);
	test_check_true ((stats.certificate_expiry_seconds > 0) && (stats.certificate_expiry_seconds < SERVER_EXPIRY_WARNING_SECONDS));

	server_stop (server);

}

// the log of a cerver that could not load the key of its certificate
static void server_key_error (const TestCertificates *certificates, const char *key, char *logged, const size_t size) {

	char path[] = SERVER_LOG_TEMPLATE;
	const int log = mkstemp (path);
	test_check_int_gt (log, -1);

	const int saved = dup (STDERR_FILENO);
	test_check_int_eq (dup2 (log, STDERR_FILENO), STDERR_FILENO, NULL);

	TlsSettings *settings = tls_settings_create ();
	const u8 added = tls_settings_add_certificate (settings, certificates->server_chain, key);
	Cerver *cerver = server_create (server_port++, settings);
	const u8 started = cerver_start (cerver);
	(void) cerver_teardown (cerver);

	test_check_int_eq (dup2 (saved, STDERR_FILENO), STDERR_FILENO, NULL);
	(void) close (saved);

	test_check_unsigned_eq (added, 0, NULL);
	test_check_unsigned_eq (started, 1, NULL);

	(void) memset (logged, 0, size);
	test_check_true (pread (log, logged, size - 1, 0) > 0);

	(void) close (log);
	(void) unlink (path);

}

// the URI of a key can have the PIN of its store: the error of a key that could not be loaded never writes it
static void test_server_key_error (const TestCertificates *certificates) {

	static const char *keys[] = {
		"pkcs11:token=missing;object=server?pin-value=" SERVER_LOG_PIN,
		"pkcs11:token=missing;object=server?module-path=/none.so&pin-value=" SERVER_LOG_PIN
	};

	for (size_t idx = 0; idx < (sizeof (keys) / sizeof (keys[0])); idx++) {
		char logged[SERVER_LOG_SIZE] = { 0 };
		server_key_error (certificates, keys[idx], logged, sizeof (logged));

		test_check_ptr (strstr (logged, "pkcs11:token=missing;object=server"));
		test_check_null_ptr (strstr (logged, SERVER_LOG_PIN));
	}

}

// a full web cerver with threads closes a connection without its handshake: a 503 in plain would be the first bytes
// of a TLS stream; the thread runs the handshake of a silent client, and another one waits in the queue
static void test_server_full (const TestCertificates *certificates) {

	TlsServer *server = (TlsServer *) calloc (1, sizeof (TlsServer));
	test_check_ptr (server);
	server->port = server_port++;
	server->cerver = server_create (server->port, server_settings (certificates));
	cerver_set_thpool_n_threads (server->cerver, SERVER_FULL_THREADS);
	cerver_set_thpool_queue_size (server->cerver, SERVER_FULL_QUEUE);
	cerver_set_overload_policy (server->cerver, CERVER_OVERLOAD_POLICY_REJECT);
	test_check_int_eq (pthread_create (&server->thread, NULL, server_thread, server), 0, NULL);
	server_wait_listen (server->port);

	// the thread is free again once the connection of the wait for the listen ended its handshake (it closed); the
	// test never reads the thpool, that the thread of the cerver made
	test_check_true (server_wait_stat (server, server_closed, 1) >= 1);

	// one handshake in the thread, one in the queue: whatever place each one takes, the third one has none
	const int working = server_connect_silent (server->port);
	(void) usleep ((useconds_t) (test_milliseconds (SERVER_FULL_PAUSE_MILLISECONDS) * SERVER_MICROSECONDS_PER_MILLISECOND));

	const int queued = server_connect_silent (server->port);
	(void) usleep ((useconds_t) (test_milliseconds (SERVER_FULL_PAUSE_MILLISECONDS) * SERVER_MICROSECONDS_PER_MILLISECOND));

	const int rejected = server_connect_silent (server->port);
	char response[SERVER_NAME_SIZE] = { 0 };
	test_check_true (recv (rejected, response, sizeof (response) - 1, 0) <= 0);
	test_check_null_ptr (strstr (response, "503"));
	(void) close (rejected);

	test_check_true (server_wait_stat (server, server_rejected, 1) >= 1);

	(void) close (queued);
	(void) close (working);

	server_stop (server);

}

#pragma endregion

static void test_server_slow_types (const TestCertificates *certificates) {

	for (unsigned int type = 0; type < SERVER_SLOW_TYPES; type++) {
		// only the threads serve HTTP/2
		if ((type != SERVER_SLOW_HTTP2) || (server_handler_type == CERVER_HANDLER_TYPE_THREADS)) {
			test_server_slow (certificates, (ServerSlowType) type, false);
			test_server_slow (certificates, (ServerSlowType) type, true);
		}
	}

}

static void server_tests (const TestCertificates *certificates) {

	test_server_versions (certificates);
	test_server_ciphers (certificates);
	test_server_sni (certificates);
	test_server_alpn (certificates);
	test_server_mtls_required (certificates);
	test_server_mtls_optional (certificates);
	test_server_mtls_refused (certificates);
	test_server_resumption (certificates);
	test_server_session_names (certificates);
	test_server_ticket_rotation (certificates);
	test_server_early_data (certificates);
	test_server_early_requests (certificates);
	test_server_early_upgrade (certificates);
	test_server_early_streams (certificates);
	test_server_reload (certificates);
	test_server_reload_signal_and_watch (certificates);
	test_server_reload_signal_models (certificates);
	test_server_reload_watch_authorities (certificates);
	test_server_start_errors (certificates);
	test_server_large (certificates, false);
	test_server_large (certificates, true);
	test_server_pieces (certificates);
	test_server_pieces_record (certificates);
	test_server_close_notify (certificates);
	test_server_cut (certificates, server_cut_request, false);
	test_server_cut (certificates, server_cut_request, true);
	test_server_cut (certificates, server_cut_deferred_request, false);
	test_server_cut (certificates, server_cut_deferred_request, true);
	test_server_handshake_timeout (certificates);
	test_server_burst (certificates);
	test_server_handshake_waits (certificates);

	// with threads, the thread of each handshake waits for its own socket
	if (server_handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		test_server_ktls_waits (certificates);

		test_server_handshake_behind (certificates);
		test_server_half_behind (certificates);
	}

	// an event loop stops accepting at its limit of connections, it never rejects one
	if (server_handler_type == CERVER_HANDLER_TYPE_THREADS) test_server_full (certificates);

	test_server_rejected_body (certificates);

	test_server_expiry_warning (certificates);
	test_server_key_error (certificates);
	test_server_flush_mark (certificates);
	test_server_records (certificates);
	test_server_records_limit (certificates, SSL_KEY_UPDATE_NOT_REQUESTED, false);
	test_server_records_limit (certificates, SSL_KEY_UPDATE_NOT_REQUESTED, true);
	test_server_records_limit (certificates, SSL_KEY_UPDATE_REQUESTED, false);
	test_server_records_empty (certificates, 0);
	test_server_records_empty (certificates, 1);
	test_server_answers (certificates);
	test_server_last_answer (certificates);
	test_server_pings (certificates);
	test_server_pings_echo (certificates);

	test_server_drain_unread_types (certificates);
	test_server_slow_types (certificates);
	test_server_slow_body (certificates, false);
	test_server_slow_body (certificates, true);

	// with threads, each client has its own
	if (server_handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		for (unsigned int type = 0; type < SERVER_FLOOD_TYPES; type++) test_server_flood (certificates, (ServerFloodType) type);
	}

}

void tls_tests_server (const TestCertificates *certificates) {

	(void) printf ("Testing TLS server...\n");

	server_large = (char *) malloc (SERVER_LARGE_SIZE);
	test_check_ptr (server_large);
	for (size_t index = 0; index < SERVER_LARGE_SIZE; index++) server_large[index] = (char) ('a' + (index % 26));

	server_handler_type = CERVER_HANDLER_TYPE_THREADS;
	server_tests (certificates);

	// a thread of the pool reads each request too
	server_handler_type = CERVER_HANDLER_TYPE_POLL;
	test_server_mtls_refused (certificates);
	test_server_slow_types (certificates);

	server_handler_type = CERVER_HANDLER_TYPE_EVENTS;
	server_tests (certificates);

	free (server_large);

	(void) printf ("Done!\n");

}
