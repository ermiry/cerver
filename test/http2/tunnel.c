#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/codes.h>
#include <cerver/http/websockets/registry.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>

#include "cerver/events/internal.h"
#include "cerver/http/core/types.h"
#include "cerver/http/websockets/frame.h"

#include "../handler.h"
#include "../test.h"
#include "../websockets/echo.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// the WebSockets of a cerver that are streams of a connection of HTTP/2 (RFC 8441): the DATA frames of a stream are
// written to a pair of sockets, and the reader of the tests of the WebSockets reads their frames from it

#define TUNNEL_TEST_PORT_BASE				((1 << 13) + (1 << 12) + (1 << 10) + (1 << 9))

#define TUNNEL_TEST_THREADS					4
#define TUNNEL_TEST_QUEUE_SIZE				(1 << 6)
#define TUNNEL_TEST_DRAIN_TIMEOUT			(1 << 3)
#define TUNNEL_TEST_STOP_TIMEOUT			(1 << 4)

// the seconds that a test waits for a counter
#define TUNNEL_TEST_WAIT					10

// the milliseconds that a client waits for a frame
#define TUNNEL_TEST_TIMEOUT					(1 << 13)

// more than the windows of a stream and of a connection, in both ways
#define TUNNEL_TEST_LARGE_SIZE				(3 * (1 << 17))
#define TUNNEL_TEST_MAX_MESSAGE				(1 << 20)

// the buffers of the pair, that is read after every frame
#define TUNNEL_TEST_PAIR_BUFFER				(1 << 20)

// more messages than the ones that a turn of the loop takes, and the bytes of all of them
#define TUNNEL_TEST_LEAVE_MESSAGES			40
#define TUNNEL_TEST_LEAVE_SIZE				(1 << 10)

// the messages of a few bytes that the server sends in one turn
#define TUNNEL_TEST_SMALL_MESSAGES			4000

#define TUNNEL_TEST_MAX_FIELDS				16
#define TUNNEL_TEST_STREAMS					8

// the milliseconds of the time to send of the endpoint of its test
#define TUNNEL_TEST_SEND_TIMEOUT			500

// the seconds of all of them: one that hangs ends the suite
#define TUNNEL_TEST_ALARM					(1 << 7)

typedef struct TunnelServer {

	u16 port;
	Cerver *cerver;
	CerverHttp *http_cerver;
	pthread_t thread;

} TunnelServer;

// a WebSocket in a stream
typedef struct Tunnel {

	Http2TestClient *client;
	u32 stream_id;

	Http2TestResponse response;

	int pair[2];
	RawReader reader;

	bool ended;
	bool reset;
	u32 reset_error;

} Tunnel;

static unsigned int tunnel_test_port = TUNNEL_TEST_PORT_BASE;

// what the methods of the application saw
static unsigned int tunnel_opened = 0;
static unsigned int tunnel_closed = 0;
static unsigned int tunnel_messages = 0;
static unsigned int tunnel_handled = 0;
static unsigned int tunnel_close_code = 0;

static const char *tunnel_protocols[] = { "chat", "echo" };

#pragma region server

static void tunnel_on_open (CerverHttpWebSocket *web_socket) {

	(void) web_socket;

	test_counter_add (&tunnel_opened);

}

static void tunnel_on_close (CerverHttpWebSocket *web_socket, u16 code, const char *reason, size_t length) {

	(void) web_socket;
	(void) reason;
	(void) length;

	__atomic_store_n (&tunnel_close_code, code, __ATOMIC_RELEASE);

	test_counter_add (&tunnel_closed);

}

// sends many messages of a few bytes in one turn, with the number of each one
static void tunnel_send_small (CerverHttpWebSocket *web_socket) {

	for (u32 number = 0; number < TUNNEL_TEST_SMALL_MESSAGES; number++) {
		test_check_true (cerver_http_web_socket_send_result_taken (
			cerver_http_web_socket_send_binary (web_socket, &number, sizeof (u32))
		));
	}

}

// the message "bye" makes the server close the connection, and "small" makes it send many small ones
static void tunnel_on_message (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	static const char bye[] = { "bye" };
	static const char small[] = { "small" };

	test_counter_add (&tunnel_messages);

	if ((size == (sizeof (bye) - 1)) && !memcmp (data, bye, size)) {
		(void) cerver_http_web_socket_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, bye);
	}

	else if ((size == (sizeof (small) - 1)) && !memcmp (data, small, size)) {
		tunnel_send_small (web_socket);
	}

	else {
		echo_message (web_socket, type, data, size);
	}

}

static void tunnel_on_message_quiet (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) web_socket;
	(void) type;
	(void) data;
	(void) size;

	test_counter_add (&tunnel_messages);

}

static bool tunnel_on_upgrade_reject (CerverHttpContext *context, CerverHttpWebSocketUpgrade *upgrade) {

	(void) context;
	(void) upgrade;

	return false;

}

// an application that answers the request itself with a success
static bool tunnel_on_upgrade_answer (CerverHttpContext *context, CerverHttpWebSocketUpgrade *upgrade) {

	(void) upgrade;

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

	return false;

}

static bool tunnel_on_upgrade_header (CerverHttpContext *context, CerverHttpWebSocketUpgrade *upgrade) {

	(void) context;

	(void) cerver_http_web_socket_upgrade_add_header (upgrade, "x-tunnel", "yes");

	return true;

}

static void tunnel_handler (CerverHttpContext *context) {

	test_counter_add (&tunnel_handled);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

static CerverHttpEndpoint *tunnel_route (CerverHttpGroup *group, const char *path, const CerverHttpWebSocketHandlers *handlers) {

	CerverHttpEndpoint *endpoint = cerver_http_group_web_socket_add (group, path, handlers);
	test_check_ptr (endpoint);

	(void) cerver_http_web_socket_settings_set_max_message (
		cerver_http_endpoint_get_web_socket_settings (endpoint), TUNNEL_TEST_MAX_MESSAGE
	);
	(void) cerver_http_web_socket_settings_set_queue_size (
		cerver_http_endpoint_get_web_socket_settings (endpoint), TUNNEL_TEST_MAX_MESSAGE
	);

	return endpoint;

}

static void tunnel_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "tunnel");
	test_check_ptr (group);

	CerverHttpWebSocketHandlers handlers;
	(void) memset (&handlers, 0, sizeof (CerverHttpWebSocketHandlers));
	handlers.on_open = tunnel_on_open;
	handlers.on_message = tunnel_on_message;
	handlers.on_close = tunnel_on_close;
	handlers.on_drain = echo_drain;

	(void) tunnel_route (group, "echo", &handlers);

	cerver_http_endpoint_set_pool (tunnel_route (group, "pool", &handlers), HTTP_POOL_DEFAULT_NAME);

	(void) cerver_http_web_socket_settings_set_compression (
		cerver_http_endpoint_get_web_socket_settings (tunnel_route (group, "deflate", &handlers)), true
	);

	(void) cerver_http_web_socket_settings_set_send_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (tunnel_route (group, "slow", &handlers)),
		test_milliseconds (TUNNEL_TEST_SEND_TIMEOUT)
	);

	handlers.on_message = tunnel_on_message_quiet;
	(void) tunnel_route (group, "quiet", &handlers);
	handlers.on_message = tunnel_on_message;

	handlers.on_upgrade = tunnel_on_upgrade_header;
	test_check_unsigned_eq (cerver_http_web_socket_settings_set_protocols (
		cerver_http_endpoint_get_web_socket_settings (tunnel_route (group, "chat", &handlers)), tunnel_protocols, 2
	), 0, NULL);

	handlers.on_upgrade = tunnel_on_upgrade_reject;
	(void) tunnel_route (group, "rejected", &handlers);

	handlers.on_upgrade = tunnel_on_upgrade_answer;
	(void) tunnel_route (group, "answered", &handlers);

	test_check_ptr (cerver_http_group_get (group, "plain", tunnel_handler));
	test_check_ptr (cerver_http_group_post (group, "post", tunnel_handler));

}

// an application without WebSockets
static void tunnel_routes_none (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "tunnel");
	test_check_ptr (group);

	test_check_ptr (cerver_http_group_get (group, "plain", tunnel_handler));

}

static void tunnel_routes_unlimited (CerverHttp *http_cerver) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_web_sockets = 0;

	test_check_unsigned_eq (cerver_http_set_http2_settings (http_cerver, &settings), 0, NULL);

	tunnel_routes (http_cerver);

}

// one loop, so all the connections share its memory, and one WebSocket in each connection
static void tunnel_routes_one (CerverHttp *http_cerver) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.max_web_sockets = 1;

	test_check_unsigned_eq (cerver_http_set_http2_settings (http_cerver, &settings), 0, NULL);

	cerver_set_io_threads (http_cerver->cerver, 1);

	tunnel_routes (http_cerver);

}

static void *tunnel_server_thread (void *server_ptr) {

	TunnelServer *server = (TunnelServer *) server_ptr;

	(void) cerver_start (server->cerver);

	return NULL;

}

static TunnelServer *tunnel_server_start_with (void (*routes) (CerverHttp *http_cerver)) {

	TunnelServer *server = (TunnelServer *) calloc (1, sizeof (TunnelServer));
	test_check_ptr (server);

	server->port = (u16) tunnel_test_port++;

	server->cerver = cerver_create_web ("tunnel-test", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_events_backend (server->cerver, test_events_backend ());
	cerver_set_reusable_address_flags (server->cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (server->cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (server->cerver, TUNNEL_TEST_THREADS);
	cerver_set_thpool_queue_size (server->cerver, TUNNEL_TEST_QUEUE_SIZE);
	cerver_set_drain_timeout (server->cerver, TUNNEL_TEST_DRAIN_TIMEOUT);

	server->http_cerver = cerver_http_get (server->cerver);
	test_check_unsigned_eq (cerver_http_set_http2 (server->http_cerver, true), 0, NULL);

	routes (server->http_cerver);

	tunnel_opened = 0;
	tunnel_closed = 0;
	tunnel_messages = 0;
	tunnel_handled = 0;
	tunnel_close_code = 0;

	test_check_int_eq (pthread_create (&server->thread, NULL, tunnel_server_thread, server), 0, NULL);

	// the client retries until the cerver listens
	(void) close (raw_connect (server->port));

	return server;

}

static TunnelServer *tunnel_server_start (void) {

	return tunnel_server_start_with (tunnel_routes);

}

// every connection that opened ended once
static void tunnel_server_stop (TunnelServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (TUNNEL_TEST_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

	test_check_unsigned_eq (tunnel_closed, tunnel_opened, NULL);

}

// the response of a tunnel is sent before its WebSocket opens, and one whose client already left does not open
static void tunnel_expect_opened (const unsigned int count) {

	(void) test_wait_counter (&tunnel_opened, count, TUNNEL_TEST_WAIT * test_time_scale ());

	test_check_unsigned_eq (__atomic_load_n (&tunnel_opened, __ATOMIC_ACQUIRE), count, NULL);

}

static void tunnel_expect_closed (const unsigned int count, const u16 code) {

	(void) test_wait_counter (&tunnel_closed, count, TUNNEL_TEST_WAIT * test_time_scale ());

	test_check_unsigned_eq (__atomic_load_n (&tunnel_closed, __ATOMIC_ACQUIRE), count, NULL);
	test_check_unsigned_eq (__atomic_load_n (&tunnel_close_code, __ATOMIC_ACQUIRE), code, NULL);

}

#pragma endregion

#pragma region client

// a CONNECT with a protocol, NULL without it, and other fields
static void tunnel_connect (
	Http2TestClient *client, const u32 stream_id, const char *path, const char *protocol,
	const Http2TestField *extra, const unsigned int n_extra, const bool end_stream
) {

	Http2TestField fields[TUNNEL_TEST_MAX_FIELDS] = {
		{ ":method", "CONNECT" },
		{ ":scheme", "http" },
		{ ":path", path },
		{ ":authority", "localhost" },
		{ ":protocol", protocol }
	};

	unsigned int count = protocol ? 5 : 4;
	for (unsigned int index = 0; index < n_extra; index++) fields[count++] = extra[index];

	http2_client_send_headers (client, stream_id, fields, count, end_stream);

}

static void tunnel_ask (
	Http2TestClient *client, const u32 stream_id, const char *path,
	const Http2TestField *extra, const unsigned int n_extra
) {

	Http2TestField fields[TUNNEL_TEST_MAX_FIELDS] = { { "sec-websocket-version", "13" } };
	for (unsigned int index = 0; index < n_extra; index++) fields[1 + index] = extra[index];

	tunnel_connect (client, stream_id, path, "websocket", fields, 1 + n_extra, false);

}

static void tunnel_init (Tunnel *tunnel, Http2TestClient *client, const u32 stream_id) {

	(void) memset (tunnel, 0, sizeof (Tunnel));

	tunnel->client = client;
	tunnel->stream_id = stream_id;

	http2_client_response_init (&tunnel->response, stream_id);

	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, tunnel->pair), 0, NULL);

	const int size = TUNNEL_TEST_PAIR_BUFFER;
	(void) setsockopt (tunnel->pair[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof (size));

	raw_reader_init (&tunnel->reader, tunnel->pair[1]);

}

static void tunnel_end (Tunnel *tunnel) {

	raw_reader_end (&tunnel->reader);

	(void) close (tunnel->pair[0]);
	(void) close (tunnel->pair[1]);

	http2_client_response_end (&tunnel->response);

}

// the head of the response of a stream, its other frames were not sent yet
static void tunnel_response (Tunnel *tunnel) {

	Http2TestFrame frame;
	http2_client_expect (tunnel->client, &frame);

	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (frame.header.stream_id, tunnel->stream_id, NULL);
	test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_END_HEADERS, NULL);

	http2_client_response_frame (tunnel->client, &tunnel->response, &frame);

	http2_client_frame_delete (&frame);

}

static void tunnel_open (
	Tunnel *tunnel, Http2TestClient *client, const u32 stream_id, const char *path,
	const Http2TestField *extra, const unsigned int n_extra
) {

	tunnel_init (tunnel, client, stream_id);

	tunnel_ask (client, stream_id, path, extra, n_extra);

	tunnel_response (tunnel);

	test_check_unsigned_eq (tunnel->response.status, 200, NULL);

}

// the next frame of the server, that is of the stream
static void tunnel_step (Tunnel *tunnel) {

	Http2TestFrame frame;
	http2_client_expect (tunnel->client, &frame);

	test_check_unsigned_eq (frame.header.stream_id, tunnel->stream_id, NULL);

	http2_client_response_frame (tunnel->client, &tunnel->response, &frame);

	if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
		if (frame.header.length) {
			test_check_long_int_eq (
				(long) send (tunnel->pair[0], frame.payload, frame.header.length, MSG_NOSIGNAL), (long) frame.header.length, NULL
			);
		}

		if (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM) tunnel->ended = true;
	}

	else {
		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_RST_STREAM, NULL);

		tunnel->reset = true;
		tunnel->reset_error = tunnel->response.reset_error;
	}

	http2_client_frame_delete (&frame);

}

// the next frame of the WebSocket, that can come in many DATA frames
static void tunnel_read (Tunnel *tunnel, RawFrame *frame) {

	while (!raw_read_frame (&tunnel->reader, frame, 1)) {
		test_check_false (tunnel->ended || tunnel->reset);

		tunnel_step (tunnel);
	}

}

static void tunnel_expect_frame (Tunnel *tunnel, const u8 opcode, const void *data, const size_t size) {

	RawFrame frame;
	tunnel_read (tunnel, &frame);

	test_check_unsigned_eq (frame.opcode, opcode, NULL);
	test_check_unsigned_eq (frame.size, size, NULL);
	test_check_false (size && memcmp (frame.data, data, size));

	raw_frame_delete (&frame);

}

static void tunnel_expect_close (Tunnel *tunnel, const u16 code) {

	RawFrame frame;
	tunnel_read (tunnel, &frame);

	test_check_unsigned_eq (frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (raw_close_code (&frame), code, NULL);

	raw_frame_delete (&frame);

}

// the server ends its stream with a frame, without a reset
static void tunnel_expect_end (Tunnel *tunnel) {

	while (!tunnel->ended && !tunnel->reset) tunnel_step (tunnel);

	test_check_true (tunnel->ended);

}

static void tunnel_send_frame (Tunnel *tunnel, const u8 opcode, const void *data, const size_t size) {

	u8 *bytes = (u8 *) malloc (size + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE);
	test_check_ptr (bytes);

	const size_t length = raw_frame (bytes, true, false, opcode, data, size, true);

	http2_client_send_data (tunnel->client, tunnel->stream_id, bytes, length, false);

	free (bytes);

}

static void tunnel_send_close (Tunnel *tunnel, const u16 code, const bool end_stream) {

	const u8 payload[] = { (u8) (code >> 8), (u8) code };

	u8 bytes[CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE + sizeof (payload)];
	const size_t length = raw_frame (
		bytes, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, payload, sizeof (payload), true
	);

	http2_client_send_data (tunnel->client, tunnel->stream_id, bytes, length, end_stream);

}

static void tunnel_echo (Tunnel *tunnel, const char *text) {

	tunnel_send_frame (tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, text, strlen (text));

	tunnel_expect_frame (tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, text, strlen (text));

}

// both sides close, and the stream ends
static void tunnel_goodbye (Tunnel *tunnel) {

	tunnel_send_close (tunnel, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, true);

	tunnel_expect_close (tunnel, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);

	tunnel_expect_end (tunnel);

}

// a request that is not a tunnel is answered, and its connection goes on
static void tunnel_check_get (Http2TestClient *client, const u32 stream_id) {

	Http2TestResponse response;
	http2_client_get (client, stream_id, "/tunnel/plain", &response);

	test_check_unsigned_eq (response.status, 200, NULL);

	http2_client_response_end (&response);

}

#pragma endregion

#pragma region handshake

static void test_tunnel_settings (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	bool found = false;
	for (unsigned int index = 0; index < client.n_settings; index++) {
		if (client.setting_ids[index] == HTTP2_SETTING_ENABLE_CONNECT_PROTOCOL) {
			found = true;
			test_check_unsigned_eq (client.setting_values[index], 1, NULL);
		}
	}

	test_check_true (found);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the response has what the handshake agreed and what the application added, without the fields of the one of HTTP/1.1
static void test_tunnel_handshake (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	const Http2TestField protocol = { "sec-websocket-protocol", "echo" };

	Tunnel tunnel;
	tunnel_open (&tunnel, &client, 1, "/tunnel/chat", &protocol, 1);

	test_check_str_eq (http2_client_response_field (&tunnel.response, "sec-websocket-protocol"), "echo", NULL);
	test_check_str_eq (http2_client_response_field (&tunnel.response, "x-tunnel"), "yes", NULL);
	test_check_null_ptr (http2_client_response_field (&tunnel.response, "sec-websocket-accept"));
	test_check_null_ptr (http2_client_response_field (&tunnel.response, "content-length"));
	test_check_null_ptr (http2_client_response_field (&tunnel.response, "upgrade"));
	test_check_null_ptr (http2_client_response_field (&tunnel.response, "connection"));

	tunnel_echo (&tunnel, "hello");

	tunnel_goodbye (&tunnel);
	tunnel_end (&tunnel);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the status of a request for a tunnel that is not opened, whose stream ends
static unsigned int tunnel_rejected (
	Http2TestClient *client, const u32 stream_id, const char *path, const char *protocol,
	const Http2TestField *extra, const unsigned int n_extra
) {

	tunnel_connect (client, stream_id, path, protocol, extra, n_extra, false);

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check_true (http2_client_collect (client, &response, 1, TUNNEL_TEST_TIMEOUT));

	const unsigned int status = response.status;

	http2_client_response_end (&response);

	// the client did not end its stream: it has nothing else to send
	http2_client_expect_reset (client, stream_id, HTTP2_ERROR_NO_ERROR);

	return status;

}

static void test_tunnel_rejected (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const Http2TestField version[] = { { "sec-websocket-version", "13" }, { "content-length", "0" } };
	const Http2TestField old = { "sec-websocket-version", "8" };

	// a path without a GET is not found, like in any other request. Nothing of the application runs for a request that does not open a tunnel
	test_check_unsigned_eq (tunnel_rejected (&client, 1, "/tunnel/none", "websocket", version, 1), 404, NULL);
	test_check_unsigned_eq (tunnel_rejected (&client, 3, "/tunnel/plain", "websocket", version, 1), 501, NULL);
	test_check_unsigned_eq (tunnel_rejected (&client, 5, "/tunnel/post", "websocket", version, 1), 404, NULL);
	test_check_unsigned_eq (__atomic_load_n (&tunnel_handled, __ATOMIC_ACQUIRE), 0, NULL);

	// other protocols, and a CONNECT without one
	test_check_unsigned_eq (tunnel_rejected (&client, 7, "/tunnel/echo", "connect-udp", version, 1), 501, NULL);
	test_check_unsigned_eq (tunnel_rejected (&client, 9, "/tunnel/echo", NULL, version, 1), 501, NULL);

	// its handshake
	test_check_unsigned_eq (tunnel_rejected (&client, 11, "/tunnel/echo", "websocket", NULL, 0), 426, NULL);
	test_check_unsigned_eq (tunnel_rejected (&client, 13, "/tunnel/echo", "websocket", &old, 1), 426, NULL);
	test_check_unsigned_eq (tunnel_rejected (&client, 15, "/tunnel/echo", "websocket", version, 2), 400, NULL);
	test_check_unsigned_eq (tunnel_rejected (&client, 17, "/tunnel/rejected", "websocket", version, 1), 403, NULL);

	// a success that is not the one of a handshake would open the tunnel for its client
	test_check_unsigned_eq (tunnel_rejected (&client, 19, "/tunnel/answered", "websocket", version, 1), 403, NULL);

	test_check_unsigned_eq (__atomic_load_n (&tunnel_opened, __ATOMIC_ACQUIRE), 0, NULL);

	tunnel_check_get (&client, 21);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the settings of a cerver are the same without a WebSocket in its routes
static void test_tunnel_no_routes (void) {

	TunnelServer *server = tunnel_server_start_with (tunnel_routes_none);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const Http2TestField version = { "sec-websocket-version", "13" };

	test_check_unsigned_eq (tunnel_rejected (&client, 1, "/tunnel/none", "websocket", &version, 1), 404, NULL);
	test_check_unsigned_eq (tunnel_rejected (&client, 3, "/tunnel/plain", "websocket", &version, 1), 501, NULL);
	test_check_unsigned_eq (__atomic_load_n (&tunnel_handled, __ATOMIC_ACQUIRE), 0, NULL);

	tunnel_check_get (&client, 5);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the protocol is compared without case, and it is only of a CONNECT
static void test_tunnel_protocol (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	const Http2TestField version = { "sec-websocket-version", "13" };

	Tunnel tunnel;
	tunnel_init (&tunnel, &client, 1);
	tunnel_connect (&client, 1, "/tunnel/echo", "WebSocket", &version, 1, false);
	tunnel_response (&tunnel);
	test_check_unsigned_eq (tunnel.response.status, 200, NULL);
	tunnel_goodbye (&tunnel);
	tunnel_end (&tunnel);

	const Http2TestField fields[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/tunnel/echo" }, { ":authority", "localhost" },
		{ ":protocol", "websocket" }
	};
	http2_client_send_headers (&client, 3, fields, 5, true);
	http2_client_expect_reset (&client, 3, HTTP2_ERROR_PROTOCOL_ERROR);

	tunnel_check_get (&client, 5);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

#pragma endregion

#pragma region messages

static void tunnel_test_messages (const char *path) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Tunnel tunnel;
	tunnel_open (&tunnel, &client, 1, path, NULL, 0);

	tunnel_echo (&tunnel, "one");
	tunnel_echo (&tunnel, "");

	// the frame of a message in frames of one byte
	u8 bytes[CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE + 5];
	const size_t length = raw_frame (bytes, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "bytes", 5, true);
	for (size_t index = 0; index < length; index++) http2_client_send_data (&client, 1, bytes + index, 1, false);
	tunnel_expect_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "bytes", 5);

	tunnel_send_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, "ping", 4);
	tunnel_expect_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, "ping", 4);

	// a message that needs many windows in both ways
	u8 *large = (u8 *) malloc (TUNNEL_TEST_LARGE_SIZE);
	test_check_ptr (large);
	for (size_t index = 0; index < TUNNEL_TEST_LARGE_SIZE; index++) large[index] = (u8) (index * 7);
	tunnel_send_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, large, TUNNEL_TEST_LARGE_SIZE);
	tunnel_expect_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, large, TUNNEL_TEST_LARGE_SIZE);
	free (large);

	// many small messages of one turn: each one gets there whole, and in its order
	tunnel_send_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "small", 5);
	for (u32 number = 0; number < TUNNEL_TEST_SMALL_MESSAGES; number++) {
		tunnel_expect_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, &number, sizeof (u32));
	}

	// a request beside it
	tunnel_check_get (&client, 3);

	tunnel_echo (&tunnel, "last");

	tunnel_goodbye (&tunnel);
	tunnel_end (&tunnel);

	tunnel_expect_closed (1, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

static void test_tunnel_messages (void) {

	tunnel_test_messages ("/tunnel/echo");

}

static void test_tunnel_messages_pool (void) {

	tunnel_test_messages ("/tunnel/pool");

}

// the messages that come right after the request, before its response, are not lost
static void test_tunnel_early (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	static const char * const paths[] = { "/tunnel/echo", "/tunnel/pool" };

	for (u32 index = 0; index < 2; index++) {
		Tunnel tunnel;
		tunnel_init (&tunnel, &client, (index * 2) + 1);

		tunnel_ask (&client, tunnel.stream_id, paths[index], NULL, 0);
		tunnel_send_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "first", 5);
		tunnel_send_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "second", 6);
		tunnel_send_close (&tunnel, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, true);

		tunnel_response (&tunnel);
		test_check_unsigned_eq (tunnel.response.status, 200, NULL);

		tunnel_expect_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "first", 5);
		tunnel_expect_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "second", 6);
		tunnel_expect_close (&tunnel, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
		tunnel_expect_end (&tunnel);

		tunnel_end (&tunnel);
	}

	tunnel_expect_closed (2, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// many tunnels of a connection at the same time, each one with its messages
static void test_tunnel_many (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Tunnel tunnels[TUNNEL_TEST_STREAMS];
	for (u32 index = 0; index < TUNNEL_TEST_STREAMS; index++) {
		tunnel_open (&tunnels[index], &client, (index * 2) + 1, (index % 2) ? "/tunnel/pool" : "/tunnel/echo", NULL, 0);
	}

	for (unsigned int round = 0; round < TUNNEL_TEST_STREAMS; round++) {
		for (unsigned int index = 0; index < TUNNEL_TEST_STREAMS; index++) tunnel_echo (&tunnels[index], "many");
	}

	// every one had its on_open ()
	test_check_unsigned_eq (cerver_http_web_socket_count (server->http_cerver, NULL), TUNNEL_TEST_STREAMS, NULL);

	for (unsigned int index = 0; index < TUNNEL_TEST_STREAMS; index++) {
		tunnel_goodbye (&tunnels[index]);
		tunnel_end (&tunnels[index]);
	}

	tunnel_expect_closed (TUNNEL_TEST_STREAMS, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the handshake of a WebSocket that its connection has no place for, and a request beside it
static void tunnel_expect_exceeds (Http2TestClient *client, const u32 stream_id) {

	const Http2TestField version = { "sec-websocket-version", "13" };

	test_check_unsigned_eq (tunnel_rejected (client, stream_id, "/tunnel/echo", "websocket", &version, 1), 503, NULL);

	tunnel_check_get (client, stream_id + 2);

}

// a connection has as many WebSockets at once as its limit: each way in which one ends leaves one place, not more
static void test_tunnel_limit (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	// too large for the stack: each one has the buffer of its reader
	Tunnel *tunnels = (Tunnel *) calloc (HTTP2_DEFAULT_MAX_WEB_SOCKETS, sizeof (Tunnel));
	test_check_ptr (tunnels);

	u32 stream_id = 1;
	for (unsigned int index = 0; index < HTTP2_DEFAULT_MAX_WEB_SOCKETS; index++, stream_id += 2) {
		tunnel_open (&tunnels[index], &client, stream_id, "/tunnel/echo", NULL, 0);
	}

	tunnel_expect_opened (HTTP2_DEFAULT_MAX_WEB_SOCKETS);

	// the ones that are rejected take no place, and leave none
	tunnel_expect_exceeds (&client, stream_id);
	tunnel_expect_exceeds (&client, stream_id + 4);
	stream_id += 8;

	// one that both sides closed, and one that its client reset
	tunnel_goodbye (&tunnels[0]);
	tunnel_end (&tunnels[0]);
	tunnel_expect_closed (1, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);

	tunnel_open (&tunnels[0], &client, stream_id, "/tunnel/echo", NULL, 0);
	tunnel_expect_exceeds (&client, stream_id + 2);
	stream_id += 6;

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, tunnels[1].stream_id, HTTP2_ERROR_CANCEL);
	tunnel_end (&tunnels[1]);
	tunnel_expect_closed (2, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL);

	tunnel_open (&tunnels[1], &client, stream_id, "/tunnel/echo", NULL, 0);
	tunnel_expect_exceeds (&client, stream_id + 2);

	// the other ones go on, and another connection has its own places
	tunnel_echo (&tunnels[2], "beside");

	Http2TestClient other;
	http2_client_connect (&other, server->port);
	Tunnel tunnel;
	tunnel_open (&tunnel, &other, 1, "/tunnel/echo", NULL, 0);
	tunnel_echo (&tunnel, "other");
	tunnel_goodbye (&tunnel);
	tunnel_end (&tunnel);
	http2_client_close (&other);

	for (unsigned int index = 0; index < HTTP2_DEFAULT_MAX_WEB_SOCKETS; index++) {
		tunnel_goodbye (&tunnels[index]);
		tunnel_end (&tunnels[index]);
	}

	free (tunnels);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// without a limit of its own, only the one of the streams is left
static void test_tunnel_limit_none (void) {

	TunnelServer *server = tunnel_server_start_with (tunnel_routes_unlimited);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Tunnel *tunnels = (Tunnel *) calloc (HTTP2_DEFAULT_MAX_WEB_SOCKETS + 1, sizeof (Tunnel));
	test_check_ptr (tunnels);

	for (u32 index = 0; index <= HTTP2_DEFAULT_MAX_WEB_SOCKETS; index++) {
		tunnel_open (&tunnels[index], &client, (index * 2) + 1, "/tunnel/echo", NULL, 0);
	}

	for (unsigned int index = 0; index <= HTTP2_DEFAULT_MAX_WEB_SOCKETS; index++) {
		tunnel_goodbye (&tunnels[index]);
		tunnel_end (&tunnels[index]);
	}

	free (tunnels);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the memory of a stream whose WebSocket had no place is also the one of the connections that come later
static void test_tunnel_limit_reused (void) {

	TunnelServer *server = tunnel_server_start_with (tunnel_routes_one);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Tunnel tunnel;
	tunnel_open (&tunnel, &client, 1, "/tunnel/echo", NULL, 0);

	const Http2TestField version = { "sec-websocket-version", "13" };
	test_check_unsigned_eq (tunnel_rejected (&client, 3, "/tunnel/echo", "websocket", &version, 1), 503, NULL);

	// a WebSocket with its own socket has no limit in its connection
	const int fd = raw_open (server->port, "/tunnel/echo", NULL);

	raw_reset (fd);
	tunnel_expect_closed (1, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL);

	tunnel_goodbye (&tunnel);
	tunnel_end (&tunnel);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

static void test_tunnel_compression (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	const Http2TestField extensions = { "sec-websocket-extensions", "permessage-deflate; server_no_context_takeover" };

	Tunnel tunnel;
	tunnel_open (&tunnel, &client, 1, "/tunnel/deflate", &extensions, 1);

	const char *agreed = http2_client_response_field (&tunnel.response, "sec-websocket-extensions");
	test_check_ptr (agreed);
	test_check_ptr (strstr (agreed, "permessage-deflate"));

	tunnel_echo (&tunnel, "plain");

	tunnel_goodbye (&tunnel);
	tunnel_end (&tunnel);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

#pragma endregion

#pragma region ends

// the server closes: it ends its stream when the client answers
static void test_tunnel_server_close (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Tunnel tunnel;
	tunnel_open (&tunnel, &client, 1, "/tunnel/pool", NULL, 0);

	tunnel_send_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "bye", 3);

	tunnel_expect_close (&tunnel, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);

	tunnel_send_close (&tunnel, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, true);

	tunnel_expect_end (&tunnel);
	tunnel_end (&tunnel);

	tunnel_expect_closed (1, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);

	tunnel_check_get (&client, 3);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the client resets its stream: what it sent before is delivered, and the other streams go on
static void test_tunnel_reset (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	static const char * const paths[] = { "/tunnel/echo", "/tunnel/pool" };

	for (u32 index = 0; index < 2; index++) {
		Tunnel tunnel;
		tunnel_open (&tunnel, &client, (index * 4) + 1, paths[index], NULL, 0);

		tunnel_echo (&tunnel, "before");

		tunnel_send_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, "last", 4);
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, tunnel.stream_id, HTTP2_ERROR_CANCEL);

		tunnel_expect_closed (index + 1, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL);

		tunnel_check_get (&client, (index * 4) + 3);

		tunnel_end (&tunnel);
	}

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// what a client sends in one segment before it leaves its tunnel
typedef enum TunnelLeave {

	// a frame that breaks the protocol
	TUNNEL_LEAVE_INVALID		= 0,
	// more messages than the ones of a turn of the loop, and a close frame
	TUNNEL_LEAVE_MESSAGES		= 1

} TunnelLeave;

static size_t tunnel_leave_bytes (u8 *bytes, const TunnelLeave leave) {

	static const u8 invalid[] = { 0x81, 0x00 };
	static const u8 code[] = { 0x03, 0xE8 };

	size_t length = 0;

	if (leave == TUNNEL_LEAVE_INVALID) {
		(void) memcpy (bytes, invalid, sizeof (invalid));
		length = sizeof (invalid);
	}

	else {
		for (unsigned int index = 0; index < TUNNEL_TEST_LEAVE_MESSAGES; index++) {
			length += raw_frame (bytes + length, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "leave", 5, true);
		}

		length += raw_frame (bytes + length, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, code, sizeof (code), true);
	}

	return length;

}

// a client that leaves while the answer to its last frames is not sent: its connection ends too, with the code of them
static void tunnel_test_leave (
	const char *path, const TunnelLeave leave, const bool disconnects, const bool blocked, const u16 code
) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Tunnel tunnel;
	tunnel_open (&tunnel, &client, 1, path, NULL, 0);
	tunnel_expect_opened (1);

	// the windows of the client are full: nothing else is sent to it
	if (blocked) {
		u8 *large = (u8 *) calloc (1, TUNNEL_TEST_LARGE_SIZE);
		test_check_ptr (large);
		tunnel_send_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, large, TUNNEL_TEST_LARGE_SIZE);
		free (large);

		(void) test_wait_counter (&tunnel_messages, 1, TUNNEL_TEST_WAIT * test_time_scale ());
	}

	u8 bytes[TUNNEL_TEST_LEAVE_SIZE];
	const size_t length = tunnel_leave_bytes (bytes + HTTP2_FRAME_HEADER_SIZE, leave);

	const Http2Frame data = { (u32) length, HTTP2_FRAME_TYPE_DATA, 0, 1 };
	http2_frame_header_write (bytes, &data);

	size_t size = HTTP2_FRAME_HEADER_SIZE + length;
	if (!disconnects) {
		const Http2Frame reset = { HTTP2_FRAME_WORD_SIZE, HTTP2_FRAME_TYPE_RST_STREAM, 0, 1 };
		http2_frame_header_write (bytes + size, &reset);
		size += HTTP2_FRAME_HEADER_SIZE;

		(void) memset (bytes + size, 0, HTTP2_FRAME_WORD_SIZE);
		size += HTTP2_FRAME_WORD_SIZE;
	}

	http2_client_send_raw (&client, bytes, size);

	if (disconnects) http2_client_close (&client);

	tunnel_expect_closed (1, code);

	test_check_unsigned_eq (cerver_http_web_socket_count (server->http_cerver, NULL), 0, NULL);

	if (!disconnects) http2_client_close (&client);

	tunnel_end (&tunnel);

	tunnel_server_stop (server);

}

static void test_tunnel_leave (void) {

	static const char * const paths[] = { "/tunnel/echo", "/tunnel/pool", "/tunnel/quiet" };

	for (unsigned int index = 0; index < (sizeof (paths) / sizeof (paths[0])); index++) {
		for (unsigned int disconnects = 0; disconnects < 2; disconnects++) {
			tunnel_test_leave (
				paths[index], TUNNEL_LEAVE_INVALID, disconnects, false, CERVER_HTTP_WEB_SOCKET_CLOSE_PROTOCOL_ERROR
			);

			tunnel_test_leave (
				paths[index], TUNNEL_LEAVE_MESSAGES, disconnects, false, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL
			);
		}
	}

	tunnel_test_leave ("/tunnel/echo", TUNNEL_LEAVE_INVALID, false, true, CERVER_HTTP_WEB_SOCKET_CLOSE_PROTOCOL_ERROR);

}

// the client ends its stream without a close frame: the server ends its own
static void test_tunnel_client_end (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Tunnel tunnel;
	tunnel_open (&tunnel, &client, 1, "/tunnel/echo", NULL, 0);

	http2_client_send_data (&client, 1, NULL, 0, true);

	tunnel_expect_closed (1, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL);

	while (!tunnel.ended && !tunnel.reset) tunnel_step (&tunnel);
	tunnel_end (&tunnel);

	// one whose request ended its stream
	const Http2TestField version = { "sec-websocket-version", "13" };
	tunnel_init (&tunnel, &client, 3);
	tunnel_connect (&client, 3, "/tunnel/echo", "websocket", &version, 1, true);
	tunnel_response (&tunnel);
	while (!tunnel.ended && !tunnel.reset) tunnel_step (&tunnel);
	tunnel_end (&tunnel);

	tunnel_expect_closed (2, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL);

	tunnel_check_get (&client, 5);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the only frames of an open tunnel are its DATA: a header block ends it, not its connection
static void test_tunnel_trailers (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	const Http2TestField trailer = { "x-trailer", "1" };

	for (u32 index = 0; index < 2; index++) {
		Tunnel tunnel;
		tunnel_open (&tunnel, &client, (index * 2) + 1, "/tunnel/echo", NULL, 0);
		tunnel_expect_opened (index + 1);

		http2_client_send_headers (&client, tunnel.stream_id, &trailer, 1, index != 0);

		http2_client_expect_reset (&client, tunnel.stream_id, HTTP2_ERROR_PROTOCOL_ERROR);

		tunnel_expect_closed (index + 1, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL);

		tunnel_end (&tunnel);
	}

	tunnel_check_get (&client, 5);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the connection ends with its tunnels
static void test_tunnel_disconnect (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Tunnel tunnels[TUNNEL_TEST_STREAMS];
	for (u32 index = 0; index < TUNNEL_TEST_STREAMS; index++) {
		tunnel_open (&tunnels[index], &client, (index * 2) + 1, (index % 2) ? "/tunnel/pool" : "/tunnel/echo", NULL, 0);
	}

	tunnel_expect_opened (TUNNEL_TEST_STREAMS);

	for (unsigned int index = 0; index < TUNNEL_TEST_STREAMS; index++) {
		tunnel_send_frame (&tunnels[index], CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "lost", 4);
	}

	http2_client_close (&client);

	tunnel_expect_closed (TUNNEL_TEST_STREAMS, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL);

	for (unsigned int index = 0; index < TUNNEL_TEST_STREAMS; index++) tunnel_end (&tunnels[index]);

	tunnel_server_stop (server);

}

// a client that does not open its window does not keep a message for longer than the time to send
static void test_tunnel_send_timeout (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Tunnel tunnel;
	tunnel_open (&tunnel, &client, 1, "/tunnel/slow", NULL, 0);

	u8 *large = (u8 *) calloc (1, TUNNEL_TEST_LARGE_SIZE);
	test_check_ptr (large);
	tunnel_send_frame (&tunnel, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, large, TUNNEL_TEST_LARGE_SIZE);
	free (large);

	tunnel_expect_closed (1, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL);

	while (!tunnel.ended && !tunnel.reset) tunnel_step (&tunnel);
	test_check_true (tunnel.reset);
	test_check_unsigned_eq (tunnel.reset_error, HTTP2_ERROR_CANCEL, NULL);

	tunnel_end (&tunnel);

	http2_client_close (&client);

	tunnel_server_stop (server);

}

// the cerver ends in its thread, while the client reads what it sends
static void *tunnel_server_end_thread (void *server_ptr) {

	tunnel_server_stop ((TunnelServer *) server_ptr);

	return NULL;

}

// a cerver that ends closes its tunnels with 1001, and then their connection
static void test_tunnel_drain (void) {

	TunnelServer *server = tunnel_server_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Tunnel tunnel;
	tunnel_open (&tunnel, &client, 1, "/tunnel/echo", NULL, 0);
	tunnel_echo (&tunnel, "open");

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, tunnel_server_end_thread, server), 0, NULL);

	RawFrame close_frame;
	bool closed = false;
	while (!closed) {
		closed = raw_read_frame (&tunnel.reader, &close_frame, 1);

		Http2TestFrame frame;
		if (!closed && http2_client_next (&client, &frame, TUNNEL_TEST_TIMEOUT)) {
			if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
				test_check_long_int_eq (
					(long) send (tunnel.pair[0], frame.payload, frame.header.length, MSG_NOSIGNAL), (long) frame.header.length, NULL
				);
			}

			http2_client_frame_delete (&frame);
		}
	}

	test_check_unsigned_eq (close_frame.opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (raw_close_code (&close_frame), CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL);
	raw_frame_delete (&close_frame);

	tunnel_send_close (&tunnel, CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, true);

	test_check_true (http2_client_wait_end (&client, TUNNEL_TEST_TIMEOUT));

	tunnel_end (&tunnel);

	http2_client_close (&client);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (tunnel_closed, 1, NULL);

}

#pragma endregion

#pragma region main

void http2_tests_tunnel (void) {

	(void) printf ("Testing HTTP/2 tunnel...\n");

	(void) alarm (TUNNEL_TEST_ALARM * test_time_scale ());

	test_run (test_tunnel_settings);
	test_run (test_tunnel_handshake);
	test_run (test_tunnel_rejected);
	test_run (test_tunnel_no_routes);
	test_run (test_tunnel_protocol);

	test_run (test_tunnel_messages);
	test_run (test_tunnel_messages_pool);
	test_run (test_tunnel_early);
	test_run (test_tunnel_many);
	test_run (test_tunnel_limit);
	test_run (test_tunnel_limit_none);
	test_run (test_tunnel_limit_reused);
	test_run (test_tunnel_compression);

	test_run (test_tunnel_server_close);
	test_run (test_tunnel_reset);
	test_run (test_tunnel_leave);
	test_run (test_tunnel_client_end);
	test_run (test_tunnel_trailers);
	test_run (test_tunnel_disconnect);
	test_run (test_tunnel_send_timeout);
	test_run (test_tunnel_drain);

	(void) alarm (0);

	(void) printf ("Done!\n");

}

#pragma endregion
