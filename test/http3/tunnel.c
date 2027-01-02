#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>

#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/codes.h>
#include <cerver/http/websockets/registry.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>

#include "cerver/http/http3/internal.h"

#include "../test.h"
#include "../websockets/echo.h"
#include "client.h"
#include "http3.h"
#include "served.h"

// the WebSockets of a cerver that are streams of a connection of HTTP/3 (RFC 9220)

// more than the windows of a stream and of a connection, in both ways
#define TUNNEL_LARGE_SIZE			(3 << 20)
#define TUNNEL_MAX_MESSAGE			(1 << 22)
#define TUNNEL_SMALL_SIZE			125
#define TUNNEL_HEADER_MAX			14
#define TUNNEL_SEND_TIMEOUT			300
#define TUNNEL_CLOSE_SIZE			2
#define TUNNEL_MANY					20
// almost the window of a stream: nothing else comes after it
#define TUNNEL_WINDOW_SIZE			250000
#define TUNNEL_WINDOW_ROUNDS		20

static unsigned int tunnel_opened = 0;
static unsigned int tunnel_closed = 0;
static unsigned int tunnel_code = 0;

#pragma region server

static void tunnel_on_open (CerverHttpWebSocket *web_socket) {

	(void) web_socket;
	test_counter_add (&tunnel_opened);

}

static void tunnel_on_close (CerverHttpWebSocket *web_socket, u16 code, const char *reason, size_t length) {

	(void) web_socket;
	(void) reason;
	(void) length;

	__atomic_store_n (&tunnel_code, code, __ATOMIC_SEQ_CST);
	test_counter_add (&tunnel_closed);

}

// the message "bye" makes the server close the connection
static void tunnel_on_message (CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size) {

	if ((size == 3) && !memcmp (data, "bye", 3)) {
		(void) cerver_http_web_socket_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, "bye");
	}

	else echo_message (web_socket, type, data, size);

}

static bool tunnel_on_upgrade_reject (CerverHttpContext *context, CerverHttpWebSocketUpgrade *upgrade) {

	(void) context;
	(void) upgrade;

	return false;

}

static CerverHttpEndpoint *tunnel_route (CerverHttpGroup *group, const char *path, const CerverHttpWebSocketHandlers *handlers) {

	CerverHttpEndpoint *endpoint = cerver_http_group_web_socket_add (group, path, handlers);
	test_check_ptr (endpoint);

	CerverHttpWebSocketSettings *settings = cerver_http_endpoint_get_web_socket_settings (endpoint);
	(void) cerver_http_web_socket_settings_set_max_message (settings, TUNNEL_MAX_MESSAGE);
	(void) cerver_http_web_socket_settings_set_queue_size (settings, TUNNEL_MAX_MESSAGE);

	return endpoint;

}

void http3_tunnel_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "ws");
	test_check_ptr (group);

	CerverHttpWebSocketHandlers handlers;
	(void) memset (&handlers, 0, sizeof (CerverHttpWebSocketHandlers));
	handlers.on_open = tunnel_on_open;
	handlers.on_message = tunnel_on_message;
	handlers.on_close = tunnel_on_close;
	handlers.on_drain = echo_drain;

	(void) tunnel_route (group, "loop", &handlers);
	cerver_http_endpoint_set_pool (tunnel_route (group, "pool", &handlers), HTTP_POOL_DEFAULT_NAME);
	(void) cerver_http_web_socket_settings_set_send_timeout_milliseconds (
		cerver_http_endpoint_get_web_socket_settings (tunnel_route (group, "late", &handlers)),
		test_milliseconds (TUNNEL_SEND_TIMEOUT)
	);

	handlers.on_upgrade = tunnel_on_upgrade_reject;
	(void) tunnel_route (group, "rejected", &handlers);

}

static void tunnel_start (ServedTest *test, const Http3Settings *settings) {

	__atomic_store_n (&tunnel_opened, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&tunnel_closed, 0, __ATOMIC_SEQ_CST);

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.routes = http3_tunnel_routes;
	options.settings = settings;
	served_start (test, &options);

}

#pragma endregion

#pragma region client

// a frame of a client, whose mask is of zeros
static void tunnel_send (H3Client *client, H3Exchange *exchange, const u8 opcode, const void *data, const size_t size) {

	u8 *bytes = (u8 *) calloc (1, size + TUNNEL_HEADER_MAX);
	test_check_ptr (bytes);

	size_t length = 0;
	bytes[length++] = (u8) (0x80 | opcode);
	if (size <= TUNNEL_SMALL_SIZE) bytes[length++] = (u8) (0x80 | size);
	else {
		bytes[length++] = 0xFF;
		for (unsigned int i = 0; i < 8; i++) bytes[length++] = (u8) ((u64) size >> (56 - (i * 8)));
	}
	length += 4;
	if (size) (void) memcpy (bytes + length, data, size);

	h3_client_say (client, exchange, bytes, length + size);
	free (bytes);

}

// waits for the next frame of the server, and takes it out of what was received
static size_t tunnel_receive (H3Client *client, H3Exchange *exchange, u8 *opcode, char **data) {

	size_t head = 0;
	size_t size = 0;
	bool whole = false;
	while (!whole) {
		const u8 *bytes = (const u8 *) exchange->received;
		if (exchange->length >= 2) {
			const u8 code = bytes[1] & 0x7F;
			const unsigned int more = (code == 127) ? 8 : ((code == 126) ? 2 : 0);
			head = 2 + more;
			if (exchange->length >= head) {
				size = more ? 0 : code;
				for (unsigned int i = 0; i < more; i++) size = (size << 8) | bytes[2 + i];
				whole = (exchange->length >= (head + size));
			}
		}

		if (!whole) {
			test_check_false (exchange->ended);
			h3_client_step (client);
		}
	}

	*opcode = (u8) exchange->received[0] & 0x0F;
	*data = (char *) malloc (size + 1);
	test_check_ptr (*data);
	(void) memcpy (*data, exchange->received + head, size);
	exchange->length -= head + size;
	(void) memmove (exchange->received, exchange->received + head + size, exchange->length);

	return size;

}

static void tunnel_echo (H3Client *client, H3Exchange *exchange, const void *data, const size_t size) {

	u8 opcode = 0;
	char *received = NULL;
	tunnel_send (client, exchange, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, data, size);
	test_check_unsigned_eq (tunnel_receive (client, exchange, &opcode, &received), size, NULL);
	test_check_unsigned_eq (opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
	test_check_true (!memcmp (received, data, size));
	free (received);

}

static void tunnel_close_receive (H3Client *client, H3Exchange *exchange, const u16 code) {

	u8 opcode = 0;
	char *received = NULL;
	test_check_true (tunnel_receive (client, exchange, &opcode, &received) >= TUNNEL_CLOSE_SIZE);
	test_check_unsigned_eq (opcode, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, NULL);
	test_check_unsigned_eq (((unsigned int) (u8) received[0] << 8) | (u8) received[1], code, NULL);
	free (received);

}

static void tunnel_close_send (H3Client *client, H3Exchange *exchange, const u16 code) {

	const u8 bytes[TUNNEL_CLOSE_SIZE] = { (u8) (code >> 8), (u8) code };
	tunnel_send (client, exchange, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, bytes, sizeof (bytes));

}

static H3Exchange *tunnel_open (H3Client *client, const char *path) {

	H3Exchange *exchange = h3_client_tunnel (client, path);
	while (!exchange->n_heads && !exchange->ended) h3_client_step (client);
	test_check_unsigned_eq (exchange->status, 200, NULL);

	return exchange;

}

static void tunnel_wait_closed (H3Client *client, const unsigned int count) {

	while (__atomic_load_n (&tunnel_closed, __ATOMIC_SEQ_CST) < count) h3_client_step (client);

}

static void tunnel_check_get (H3Client *client) {

	H3Exchange *exchange = h3_client_ask (client, "GET", "/h3/text", NULL, 0, -1);
	while (!exchange->ended) h3_client_step (client);
	test_check_unsigned_eq (exchange->status, 200, NULL);

}

#pragma endregion

#pragma region tests

static const char *const tunnel_paths[] = { "/ws/loop", "/ws/pool" };

static void test_tunnel_messages (void) {

	ServedTest test;
	tunnel_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);

	char *large = (char *) malloc (TUNNEL_LARGE_SIZE);
	test_check_ptr (large);
	for (size_t i = 0; i < TUNNEL_LARGE_SIZE; i++) large[i] = (char) ((i * 31) + (i >> 9));

	for (unsigned int i = 0; i < 2; i++) {
		H3Exchange *exchange = tunnel_open (client, tunnel_paths[i]);
		tunnel_echo (client, exchange, "hello", 5);
		tunnel_echo (client, exchange, "", 0);
		tunnel_echo (client, exchange, large, TUNNEL_LARGE_SIZE);
		tunnel_check_get (client);
		tunnel_echo (client, exchange, "again", 5);

		// one of each side closes it
		if (i) tunnel_send (client, exchange, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, "bye", 3);
		else tunnel_close_send (client, exchange, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
		tunnel_close_receive (client, exchange, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);
		if (i) tunnel_close_send (client, exchange, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL);

		while (!exchange->ended) h3_client_step (client);
		test_check_false (exchange->cancelled);
		tunnel_wait_closed (client, i + 1);
		test_check_unsigned_eq (__atomic_load_n (&tunnel_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);
	}

	tunnel_check_get (client);
	free (large);
	h3_client_delete (client);
	served_stop (&test);

}

// messages that arrive complete before they are read: the rest of each one is taken without anything else that comes
static void test_tunnel_window (void) {

	ServedTest test;
	tunnel_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);
	char *data = (char *) calloc (1, TUNNEL_WINDOW_SIZE);
	test_check_ptr (data);

	H3Exchange *exchange = tunnel_open (client, "/ws/loop");
	test_check_true (served_setting (client, HTTP3_SETTING_ID_ENABLE_CONNECT_PROTOCOL) == 1);
	for (unsigned int i = 0; i < TUNNEL_WINDOW_ROUNDS; i++) tunnel_echo (client, exchange, data, TUNNEL_WINDOW_SIZE);

	free (data);
	h3_client_delete (client);
	served_stop (&test);

}

static void test_tunnel_many (void) {

	ServedTest test;
	tunnel_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);

	H3Exchange *exchanges[TUNNEL_MANY];
	for (unsigned int i = 0; i < TUNNEL_MANY; i++) exchanges[i] = tunnel_open (client, tunnel_paths[i & 1]);
	for (unsigned int round = 0; round < 5; round++) {
		for (unsigned int i = 0; i < TUNNEL_MANY; i++) {
			char text[TUNNEL_SMALL_SIZE];
			const int size = snprintf (text, sizeof (text), "message %u of %u", round, i);
			tunnel_echo (client, exchanges[i], text, (size_t) size);
		}
	}

	// all of them at once, without a word
	h3_client_delete (client);
	served_until (__atomic_load_n (&tunnel_closed, __ATOMIC_SEQ_CST) == TUNNEL_MANY, "a WebSocket did not end");
	served_until (!served_active (&test), "the connection is still there");
	test_check_unsigned_eq (cerver_http_web_socket_count (test.http_cerver, NULL), 0, NULL);
	served_stop (&test);

}

static void test_tunnel_rejected (void) {

	Http3Settings settings;
	cerver_http_http3_settings_init (&settings);
	settings.max_web_sockets = 1;

	ServedTest test;
	tunnel_start (&test, &settings);
	H3Client *client = h3_client_create (test.port);

	// its on_upgrade () says no, it is not of a WebSocket, and it does not exist
	static const char *const paths[] = { "/ws/rejected", "/h3/text", "/nothing" };
	for (unsigned int i = 0; i < 3; i++) {
		H3Exchange *exchange = h3_client_tunnel (client, paths[i]);
		while (!exchange->ended) h3_client_step (client);
		test_check_true (exchange->status >= 400);
	}

	// one more than the limit, until its place is free
	H3Exchange *first = tunnel_open (client, "/ws/loop");
	H3Exchange *second = h3_client_tunnel (client, "/ws/loop");
	while (!second->ended) h3_client_step (client);
	test_check_unsigned_eq (second->status, 503, NULL);

	h3_client_leave (first);
	tunnel_wait_closed (client, 1);
	tunnel_check_get (client);
	H3Exchange *third = tunnel_open (client, "/ws/loop");
	tunnel_echo (client, third, "third", 5);

	h3_client_delete (client);
	served_stop (&test);

}

static void test_tunnel_leaves (void) {

	ServedTest test;
	tunnel_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);

	// one that leaves its stream, and one that ends it without a close frame
	for (unsigned int i = 0; i < 4; i++) {
		H3Exchange *exchange = tunnel_open (client, tunnel_paths[i & 1]);
		tunnel_echo (client, exchange, "before", 6);
		if (i & 2) test_check_true (!quic_stream_write (exchange->stream, NULL, 0, true));
		else h3_client_leave (exchange);
		tunnel_wait_closed (client, i + 1);
		test_check_unsigned_eq (__atomic_load_n (&tunnel_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL);
		tunnel_check_get (client);
	}

	h3_client_delete (client);
	served_stop (&test);

}

// a frame that breaks the protocol of the WebSockets ends its stream, and not its connection
static void test_tunnel_protocol (void) {

	ServedTest test;
	tunnel_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);

	static const u8 unmasked[] = { 0x81, 0x00 };
	H3Exchange *exchange = tunnel_open (client, "/ws/loop");
	h3_client_say (client, exchange, unmasked, sizeof (unmasked));
	tunnel_close_receive (client, exchange, CERVER_HTTP_WEB_SOCKET_CLOSE_PROTOCOL_ERROR);
	tunnel_wait_closed (client, 1);
	tunnel_check_get (client);

	h3_client_delete (client);
	served_stop (&test);

}

// a client that does not read loses its WebSocket, and not its connection
static void test_tunnel_late (void) {

	ServedTest test;
	tunnel_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);

	char *large = (char *) calloc (1, TUNNEL_LARGE_SIZE);
	test_check_ptr (large);
	H3Exchange *exchange = tunnel_open (client, "/ws/late");
	tunnel_send (client, exchange, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, large, TUNNEL_LARGE_SIZE);
	free (large);

	client->stopped = true;
	tunnel_wait_closed (client, 1);
	client->stopped = false;
	test_check_unsigned_eq (__atomic_load_n (&tunnel_code, __ATOMIC_SEQ_CST), CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL);
	while (!exchange->ended) h3_client_step (client);
	test_check_true (exchange->cancelled);
	test_check_unsigned_eq (exchange->error, HTTP3_ERROR_REQUEST_CANCELLED, NULL);
	tunnel_check_get (client);

	h3_client_delete (client);
	served_stop (&test);

}

// the cerver ends in its thread, while the client reads what it sends
static void *tunnel_stop_thread (void *test_ptr) {

	served_stop ((ServedTest *) test_ptr);

	return NULL;

}

// a cerver that ends closes its WebSockets with 1001, and then their connection
static void test_tunnel_end (void) {

	ServedTest test;
	tunnel_start (&test, NULL);
	H3Client *client = h3_client_create (test.port);
	H3Exchange *exchange = tunnel_open (client, "/ws/loop");
	H3Exchange *pool = tunnel_open (client, "/ws/pool");
	tunnel_echo (client, exchange, "open", 4);
	tunnel_echo (client, pool, "open", 4);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, tunnel_stop_thread, &test), 0, NULL);
	tunnel_close_receive (client, exchange, CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY);
	tunnel_close_receive (client, pool, CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY);
	tunnel_close_send (client, exchange, CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY);
	tunnel_close_send (client, pool, CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY);

	h3_client_wait_end (client);
	test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_NO_ERROR, NULL);
	h3_client_delete (client);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (tunnel_closed, 2, NULL);

}

void http3_tests_tunnel (void) {

	(void) printf ("Testing the WebSockets of HTTP/3...\n");

	test_run (test_tunnel_messages);
	test_run (test_tunnel_window);
	test_run (test_tunnel_many);
	test_run (test_tunnel_rejected);
	test_run (test_tunnel_leaves);
	test_run (test_tunnel_protocol);
	test_run (test_tunnel_late);
	test_run (test_tunnel_end);

}

#pragma endregion
