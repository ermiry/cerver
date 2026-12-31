#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <cerver/types/types.h>

#include <cerver/events/events.h>

#include <cerver/http/clients/client.h>
#include "cerver/http/clients/internal.h"
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/parser/body.h>
#include <cerver/http/parser/head.h>
#include <cerver/http/parser/parser.h>
#include <cerver/http/requests/method.h>

#include <cerver/tls/tls.h>

#include "../../handler.h"
#include "../../test.h"
#include "../../tls/tls.h"
#include "../http.h"

// the requests of the client whose bodies go in pieces, that are paused and cancelled, against a server of the test
// that does what the path of each one says: in HTTP/1.1 and in HTTP/2, in clear text and with TLS

// the fields that a run or a connection does not name are zero
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

#if defined (__SANITIZE_THREAD__) || defined (__SANITIZE_ADDRESS__)
	#define PARTS_SANITIZER
#elif defined (__has_feature)
	#if __has_feature (thread_sanitizer) || __has_feature (address_sanitizer)
		#define PARTS_SANITIZER
	#endif
#endif

#define PARTS_BACKLOG						128
#define PARTS_HEAD_SIZE						4096
#define PARTS_BUFFER_SIZE					(1 << 14)
#define PARTS_STREAMS						8
#define PARTS_URL_SIZE						128

// the milliseconds that the server waits for bytes before it looks at the rest, and between two looks of a test
#define PARTS_POLL							10
// the milliseconds between two bytes of a slow response
#define PARTS_DRIP							40
#define PARTS_WAIT							30

#define PARTS_STATUS_OK						200
#define PARTS_STATUS_EARLY					413

#define PARTS_SOME_SIZE						((u64) 3 * 1024 * 1024 + 7)
#define PARTS_LONG_SIZE						((u64) 256 * 1024 * 1024)
#define PARTS_PAUSE_EVERY					((u64) 16 * 1024 * 1024)
// what the sockets of both ends and the window of a stream hold when nobody reads, at most
#define PARTS_PAUSED_BYTES					((u64) 16 * 1024 * 1024)
#define PARTS_PAUSED_MEMORY					((long) 32 * 1024 * 1024)

#define PARTS_BIG_SIZE						((size_t) 1024 * 1024)
// more bytes than what the sockets of a server that does not read hold
#define PARTS_STUCK_SIZE					((size_t) 16 * 1024 * 1024)
#define PARTS_WRITE_SIZE					10000
#define PARTS_LIMIT							((size_t) 64 * 1024)

// the bytes of a head that come alone, and the most that it has
#define PARTS_SPLIT_START					12
#define PARTS_SPLIT_HEAD_SIZE				128

// the milliseconds of a request without activity, and how long it is looked at
#define PARTS_INACTIVITY					250
#define PARTS_DRIPS							20

// the milliseconds after the time of a request where another one leaves its connection, over a tick of the wheel of
// the loop, and the secs that it has to go out
#define PARTS_SWEEP							280
#define PARTS_SWEEP_STEP					20
#define PARTS_WAKE							3

// the milliseconds of a request that is refused: fewer than the ones that it waits to be sent again
#define PARTS_REFUSED_TIME					50

#define PARTS_RACES							1500
#define PARTS_RACE_THREADS					2
#define PARTS_TOGETHER						16

// what the server does with a request, the first number of its path; the second one is a number of bytes
typedef enum PartsKind {

	// a response of so many bytes
	PARTS_KIND_BYTES		= 0,
	// the same after the server is opened, with its head before
	PARTS_KIND_GATE			= 1,
	// a byte at a time
	PARTS_KIND_DRIP			= 2,
	// the half of its bytes, and nothing more
	PARTS_KIND_STALL		= 3,
	// the half of its bytes, and the connection ends
	PARTS_KIND_CUT			= 4,
	// it takes the body, and answers when it ended
	PARTS_KIND_UPLOAD		= 5,
	// it answers before the body, that it does not read
	PARTS_KIND_EARLY		= 6,
	// it reads the head and nothing more
	PARTS_KIND_SILENT		= 7,
	// its first stream is refused, and the next one is answered
	PARTS_KIND_REFUSED		= 8

} PartsKind;

typedef struct PartsServer {

	bool secure;
	bool http2;
	// it accepts and says nothing, also in the handshake
	bool mute;
	// the second request of a connection of HTTP/1.1 ends it, and the next connections are of HTTP/2
	bool switches;

	SSL_CTX *ctx;

	int listen_fd;
	u16 port;
	pthread_t thread;

	unsigned int stopping;
	unsigned int opened;

	unsigned int accepted;
	unsigned int refused;
	unsigned int running;
	unsigned int requests;
	// the connections that their client ended, and the streams that it cancelled
	unsigned int ended;
	unsigned int cancelled;

	// the bytes of the bodies in each way, the ones that are not the expected ones, and the bodies that ended
	u64 sent;
	u64 received;
	unsigned int wrong;
	unsigned int bodies;

} PartsServer;

// a request in the server
typedef struct PartsExchange {

	bool active;
	u32 id;

	PartsKind kind;
	u64 total;
	u64 sent;
	u64 received;
	i64 window;

	bool headed;
	double next;

} PartsExchange;

typedef struct PartsConnection {

	PartsServer *server;
	int fd;
	SSL *ssl;

	Http2FrameParser parser;
	Http2HpackDecoder *decoder;
	size_t preface;
	i64 window;
	u32 initial_window;
	bool over;

	PartsExchange exchanges[PARTS_STREAMS];

} PartsConnection;

static CerverEventsBackend parts_backend = CERVER_EVENTS_BACKEND_EPOLL;

static TestCertificates parts_certificates;

// what the tests of this run speak
static bool parts_secure = false;
static bool parts_http2 = false;

static u8 parts_pattern (const u64 position) {

	return (u8) ((position * 31) + (position / 251));

}

static unsigned int parts_value (const unsigned int *counter) {

	return __atomic_load_n (counter, __ATOMIC_SEQ_CST);

}

static u64 parts_value_64 (const u64 *counter) {

	return __atomic_load_n (counter, __ATOMIC_SEQ_CST);

}

static unsigned int parts_wrong (const u64 position, const u8 *bytes, const size_t length) {

	unsigned int wrong = 0;

	for (size_t idx = 0; idx < length; idx++) wrong += (bytes[idx] != parts_pattern (position + idx));

	return wrong;

}

#pragma region server

static bool parts_is_stopping (const PartsServer *server) {

	return parts_value (&server->stopping) != 0;

}

// the bytes that arrived, 0 when none did for a while, -1 when the connection ended
static int parts_read (const PartsConnection *connection, u8 *bytes, const size_t size) {

	int result = -1;

	if (connection->ssl) {
		ERR_clear_error ();

		const int length = SSL_read (connection->ssl, bytes, (int) size);
		const int error = (length > 0) ? SSL_ERROR_NONE : SSL_get_error (connection->ssl, length);

		if (length > 0) result = length;
		else if ((error == SSL_ERROR_WANT_READ) || (error == SSL_ERROR_WANT_WRITE)) result = 0;
	}

	else {
		const ssize_t length = recv (connection->fd, bytes, size, 0);

		if (length > 0) result = (int) length;
		else if ((length < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK) || (errno == EINTR))) result = 0;
	}

	return result;

}

// a client that does not read stops the server here, until it reads, it leaves or the test ends
static bool parts_write (const PartsConnection *connection, const void *data, const size_t length) {

	const u8 *bytes = (const u8 *) data;

	size_t sent = 0;
	bool going = true;

	while (going && (sent < length) && !parts_is_stopping (connection->server)) {
		if (connection->ssl) {
			ERR_clear_error ();

			const int written = SSL_write (connection->ssl, bytes + sent, (int) (length - sent));
			const int error = (written > 0) ? SSL_ERROR_NONE : SSL_get_error (connection->ssl, written);

			if (written > 0) sent += (size_t) written;
			else going = (error == SSL_ERROR_WANT_READ) || (error == SSL_ERROR_WANT_WRITE);
		}

		else {
			const ssize_t written = send (connection->fd, bytes + sent, length - sent, MSG_NOSIGNAL);

			if (written > 0) sent += (size_t) written;
			else going = (errno == EAGAIN) || (errno == EWOULDBLOCK) || (errno == EINTR);
		}
	}

	return sent == length;

}

static void parts_path (PartsExchange *exchange, const char *path, const size_t length) {

	char text[PARTS_URL_SIZE] = { 0 };
	(void) memcpy (text, path, (length < sizeof (text)) ? length : (sizeof (text) - 1));

	char *rest = text;
	exchange->kind = (PartsKind) strtoul (text + 1, &rest, 10);
	exchange->total = (*rest == '/') ? strtoull (rest + 1, NULL, 10) : 0;

}

static bool parts_has_body (const PartsKind kind) {

	return kind <= PARTS_KIND_CUT;

}

// the bytes of a response that can go now
static u64 parts_ready (const PartsExchange *exchange, const PartsServer *server) {

	u64 ready = 0;

	const bool halved = (exchange->kind == PARTS_KIND_STALL) || (exchange->kind == PARTS_KIND_CUT);
	const u64 end = halved ? (exchange->total / 2) : exchange->total;

	if (parts_has_body (exchange->kind)) ready = end - exchange->sent;

	if ((exchange->kind == PARTS_KIND_GATE) && !parts_value (&server->opened)) ready = 0;

	if (ready && (exchange->kind == PARTS_KIND_DRIP)) ready = (test_wait_now () >= exchange->next) ? 1 : 0;

	return ready;

}

static size_t parts_fill (PartsExchange *exchange, u8 *bytes, const u64 ready, const size_t most) {

	const size_t length = (ready < most) ? (size_t) ready : most;

	for (size_t idx = 0; idx < length; idx++) bytes[idx] = parts_pattern (exchange->sent + idx);

	exchange->next = test_wait_now () + ((double) test_milliseconds (PARTS_DRIP) / 1000);

	return length;

}

static void parts_count_sent (PartsServer *server, PartsExchange *exchange, const size_t length) {

	exchange->sent += length;

	(void) __atomic_add_fetch (&server->sent, length, __ATOMIC_SEQ_CST);

}

static void parts_count_received (
	PartsServer *server, PartsExchange *exchange, const u8 *bytes, const size_t length
) {

	const unsigned int wrong = parts_wrong (exchange->received, bytes, length);

	exchange->received += length;

	(void) __atomic_add_fetch (&server->wrong, wrong, __ATOMIC_SEQ_CST);
	(void) __atomic_add_fetch (&server->received, length, __ATOMIC_SEQ_CST);

}

#pragma endregion

#pragma region http1

// reads a head and the start of its body; false when the connection ended
static bool parts_one_head (
	const PartsConnection *connection, CerverHttpParser *parser, char *head, size_t *length, size_t *consumed
) {

	bool complete = false;
	bool going = true;

	while (going && !complete && !parts_is_stopping (connection->server)) {
		const CerverHttpParserResult result = *length ?
			cerver_http_parser_head (parser, head, *length, consumed) : CERVER_HTTP_PARSER_RESULT_MORE;

		complete = (result == CERVER_HTTP_PARSER_RESULT_HEAD);
		going = complete || (result == CERVER_HTTP_PARSER_RESULT_MORE);

		if (going && !complete) {
			const int read = parts_read (connection, (u8 *) head + *length, PARTS_HEAD_SIZE - *length);

			if (read < 0) going = false;
			else *length += (size_t) read;
		}
	}

	return complete;

}

// takes a body that starts with the bytes that came with its head, all of them
static bool parts_one_upload (
	const PartsConnection *connection, CerverHttpParser *parser, PartsExchange *exchange, const char *start, const size_t length
) {

	char bytes[PARTS_BUFFER_SIZE];

	const char *data = start;
	size_t left = length;

	bool whole = false;
	bool going = true;

	while (going && !whole && !parts_is_stopping (connection->server)) {
		size_t consumed = 0;
		const char *piece = NULL;
		size_t piece_length = 0;

		const CerverHttpParserResult result = cerver_http_parser_body (
			parser, data, left, &consumed, &piece, &piece_length
		);

		data += consumed;
		left -= consumed;

		if (result == CERVER_HTTP_PARSER_RESULT_BODY) {
			parts_count_received (connection->server, exchange, (const u8 *) piece, piece_length);
		}

		else if (result == CERVER_HTTP_PARSER_RESULT_COMPLETE) whole = true;

		else if (result == CERVER_HTTP_PARSER_RESULT_MORE) {
			const int read = parts_read (connection, (u8 *) bytes, sizeof (bytes));

			going = (read >= 0);
			data = bytes;
			left = going ? (size_t) read : 0;
		}

		else going = false;
	}

	if (whole) test_counter_add (&connection->server->bodies);

	return whole;

}

static bool parts_one_answer (const PartsConnection *connection, PartsExchange *exchange) {

	u8 bytes[PARTS_BUFFER_SIZE];

	const unsigned int status = (exchange->kind == PARTS_KIND_EARLY) ? PARTS_STATUS_EARLY : PARTS_STATUS_OK;
	const u64 total = parts_has_body (exchange->kind) ? exchange->total : 0;

	const int head_length = snprintf (
		(char *) bytes, sizeof (bytes), "HTTP/1.1 %u Status\r\nContent-Length: %llu\r\n\r\n",
		status, (unsigned long long) total
	);

	bool going = parts_write (connection, bytes, (size_t) head_length);

	while (going && (exchange->sent < total) && !parts_is_stopping (connection->server)) {
		const u64 ready = parts_ready (exchange, connection->server);

		if (ready) {
			const size_t length = parts_fill (exchange, bytes, ready, sizeof (bytes));

			going = parts_write (connection, bytes, length);

			if (going) parts_count_sent (connection->server, exchange, length);
		}

		else if (exchange->kind == PARTS_KIND_CUT) going = false;

		// nothing arrives from a client that waits: what this sees is its end
		else going = (parts_read (connection, bytes, sizeof (bytes)) >= 0);
	}

	return going;

}

// waits until the client ends the connection, without reading what it sends
static void parts_one_silent (const PartsConnection *connection) {

	bool ended = false;
	while (!ended && !parts_is_stopping (connection->server)) {
		struct pollfd pfd = { .fd = connection->fd, .events = POLLRDHUP, .revents = 0 };

		ended = (poll (&pfd, 1, PARTS_POLL) > 0);
	}

}

// what arrives after the response is not read
static void parts_one_switch (const PartsConnection *connection) {

	bool arrived = false;
	while (!arrived && !parts_is_stopping (connection->server)) {
		struct pollfd pfd = { .fd = connection->fd, .events = POLLIN, .revents = 0 };

		arrived = (poll (&pfd, 1, PARTS_POLL) > 0);
	}

	__atomic_store_n (&connection->server->http2, true, __ATOMIC_SEQ_CST);

}

static void parts_one_serve (const PartsConnection *connection) {

	char *head = (char *) malloc (PARTS_HEAD_SIZE);
	CerverHttpField *fields = (CerverHttpField *) calloc (CERVER_HTTP_PARSER_DEFAULT_FIELDS, sizeof (CerverHttpField));
	test_check (head && fields, NULL);

	size_t length = 0;

	bool going = true;
	while (going && !parts_is_stopping (connection->server)) {
		CerverHttpParser parser;
		cerver_http_parser_init (
			&parser, CERVER_HTTP_PARSER_TYPE_REQUEST, HTTP_PARSER_LENIENT_NONE, NULL,
			fields, CERVER_HTTP_PARSER_DEFAULT_FIELDS
		);

		PartsExchange exchange = { .active = true };
		size_t consumed = 0;

		going = parts_one_head (connection, &parser, head, &length, &consumed);

		if (going) {
			parts_path (&exchange, cerver_http_head_at (&parser.head, parser.head.target), parser.head.target.length);

			test_counter_add (&connection->server->requests);

			if (exchange.kind == PARTS_KIND_UPLOAD) {
				going = parts_one_upload (connection, &parser, &exchange, head + consumed, length - consumed);
			}

			if (exchange.kind == PARTS_KIND_SILENT) {
				parts_one_silent (connection);
				going = false;
			}

			if (going) going = parts_one_answer (connection, &exchange);

			if (going && __atomic_load_n (&connection->server->switches, __ATOMIC_SEQ_CST)) {
				parts_one_switch (connection);
				going = false;
			}

			// what is left of its body is never read
			if (going && (exchange.kind == PARTS_KIND_EARLY)) {
				parts_one_silent (connection);
				going = false;
			}
		}

		// the client sends its next request after the response
		length = 0;
	}

	free (fields);
	free (head);

}

#pragma endregion

#pragma region http2

static bool parts_two_frame (
	const PartsConnection *connection, const Http2FrameType type, const u8 flags, const u32 id,
	const void *payload, const u32 length
) {

	u8 bytes[HTTP2_FRAME_HEADER_SIZE + PARTS_BUFFER_SIZE];

	const Http2Frame frame = { .length = length, .type = (u8) type, .flags = flags, .stream_id = id };
	http2_frame_header_write (bytes, &frame);

	if (length) (void) memcpy (bytes + HTTP2_FRAME_HEADER_SIZE, payload, length);

	return parts_write (connection, bytes, HTTP2_FRAME_HEADER_SIZE + length);

}

static PartsExchange *parts_two_find (PartsConnection *connection, const u32 id) {

	PartsExchange *found = NULL;

	for (unsigned int idx = 0; !found && (idx < PARTS_STREAMS); idx++) {
		PartsExchange *exchange = &connection->exchanges[idx];

		if (id ? (exchange->active && (exchange->id == id)) : !exchange->active) found = exchange;
	}

	return found;

}

static int parts_two_field (void *exchange_ptr, const Http2HpackField *field) {

	static const char path[] = ":path";

	if ((field->name_length == (sizeof (path) - 1)) && !memcmp (field->name, path, field->name_length)) {
		parts_path ((PartsExchange *) exchange_ptr, field->value, field->value_length);
	}

	return 0;

}

// a response of HTTP/2 has its status, and the length of its body in a literal that no table keeps
static void parts_two_head (const PartsConnection *connection, PartsExchange *exchange) {

	static const u8 ok[] = { 0x88 };
	static const u8 early[] = { 0x08, 3, '4', '1', '3' };

	u8 block[PARTS_URL_SIZE] = { 0 };

	const bool is_early = (exchange->kind == PARTS_KIND_EARLY);
	size_t size = is_early ? sizeof (early) : sizeof (ok);
	(void) memcpy (block, is_early ? early : ok, size);

	const bool has_body = parts_has_body (exchange->kind) && exchange->total;
	if (has_body) {
		char length[32] = { 0 };
		const int digits = snprintf (length, sizeof (length), "%llu", (unsigned long long) exchange->total);

		// the name of the entry 28 of the static table: content-length
		block[size++] = 0x0F;
		block[size++] = 0x0D;
		block[size++] = (u8) digits;
		(void) memcpy (block + size, length, (size_t) digits);
		size += (size_t) digits;
	}

	const u8 flags = (u8) (HTTP2_FRAME_FLAG_END_HEADERS | (has_body ? 0 : HTTP2_FRAME_FLAG_END_STREAM));
	(void) parts_two_frame (connection, HTTP2_FRAME_TYPE_HEADERS, flags, exchange->id, block, (u32) size);

	exchange->headed = true;
	exchange->active = has_body;

}

static void parts_two_headers (PartsConnection *connection, const Http2Frame *frame, const u8 *payload) {

	const u8 *block = NULL;
	size_t size = 0;

	PartsExchange *exchange = parts_two_find (connection, 0);
	test_check_ptr (exchange);
	(void) memset (exchange, 0, sizeof (PartsExchange));

	test_check_true (http2_frame_data (frame, payload, &block, &size));
	test_check_unsigned_eq (
		http2_hpack_decode (connection->decoder, block, size, 0, parts_two_field, exchange), HTTP2_HPACK_ERROR_NONE, NULL
	);

	exchange->active = true;
	exchange->id = frame->stream_id;
	exchange->window = connection->initial_window;

	test_counter_add (&connection->server->requests);

	const bool ends = (frame->flags & HTTP2_FRAME_FLAG_END_STREAM);
	if (ends && (exchange->kind == PARTS_KIND_UPLOAD)) test_counter_add (&connection->server->bodies);

	if ((exchange->kind == PARTS_KIND_REFUSED) && !parts_value (&connection->server->refused)) {
		u8 error[HTTP2_FRAME_WORD_SIZE] = { 0 };
		http2_frame_word_write (error, HTTP2_ERROR_REFUSED_STREAM);
		(void) parts_two_frame (
			connection, HTTP2_FRAME_TYPE_RST_STREAM, 0, exchange->id, error, HTTP2_FRAME_WORD_SIZE
		);

		exchange->active = false;
		test_counter_add (&connection->server->refused);
	}

	const bool waits = !exchange->active || (exchange->kind == PARTS_KIND_SILENT) || ((exchange->kind == PARTS_KIND_UPLOAD) && !ends);

	if (!waits) parts_two_head (connection, exchange);

}

static void parts_two_data (PartsConnection *connection, const Http2Frame *frame, const u8 *payload) {

	PartsExchange *exchange = parts_two_find (connection, frame->stream_id);

	if (exchange && (exchange->kind == PARTS_KIND_UPLOAD)) {
		parts_count_received (connection->server, exchange, payload, frame->length);

		if (frame->length) {
			u8 update[HTTP2_FRAME_WORD_SIZE] = { 0 };
			http2_frame_word_write (update, frame->length);

			(void) parts_two_frame (connection, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 0, update, HTTP2_FRAME_WORD_SIZE);
			(void) parts_two_frame (connection, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, exchange->id, update, HTTP2_FRAME_WORD_SIZE);
		}

		if (frame->flags & HTTP2_FRAME_FLAG_END_STREAM) {
			test_counter_add (&connection->server->bodies);

			parts_two_head (connection, exchange);
		}
	}

}

static void parts_two_settings (PartsConnection *connection, const Http2Frame *frame, const u8 *payload) {

	if (!(frame->flags & HTTP2_FRAME_FLAG_ACK)) {
		for (unsigned int idx = 0; idx < (frame->length / HTTP2_FRAME_SETTING_SIZE); idx++) {
			u16 setting = 0;
			u32 value = 0;
			http2_frame_setting_read (payload, idx, &setting, &value);

			if (setting == HTTP2_SETTING_INITIAL_WINDOW_SIZE) connection->initial_window = value;
		}

		(void) parts_two_frame (connection, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, NULL, 0);
	}

}

static int parts_two_on_frame (Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload) {

	PartsConnection *connection = (PartsConnection *) parser->data;
	PartsExchange *exchange = frame->stream_id ? parts_two_find (connection, frame->stream_id) : NULL;

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_HEADERS: parts_two_headers (connection, frame, payload); break;
		case HTTP2_FRAME_TYPE_DATA: parts_two_data (connection, frame, payload); break;
		case HTTP2_FRAME_TYPE_SETTINGS: parts_two_settings (connection, frame, payload); break;

		case HTTP2_FRAME_TYPE_WINDOW_UPDATE:
			if (!frame->stream_id) connection->window += (i64) http2_frame_word_read (payload);
			else if (exchange) exchange->window += (i64) http2_frame_word_read (payload);
			break;

		case HTTP2_FRAME_TYPE_RST_STREAM:
			if (http2_frame_word_read (payload) == HTTP2_ERROR_CANCEL) test_counter_add (&connection->server->cancelled);
			if (exchange) exchange->active = false;
			break;

		case HTTP2_FRAME_TYPE_PING:
			if (!(frame->flags & HTTP2_FRAME_FLAG_ACK)) {
				(void) parts_two_frame (
					connection, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0, payload, HTTP2_FRAME_PING_SIZE
				);
			}
			break;

		default: break;
	}

	return 0;

}

// a frame of each response that can go on; false when none can
static bool parts_two_answer (PartsConnection *connection) {

	u8 bytes[PARTS_BUFFER_SIZE];

	bool wrote = false;

	for (unsigned int idx = 0; idx < PARTS_STREAMS; idx++) {
		PartsExchange *exchange = &connection->exchanges[idx];

		u64 ready = (exchange->active && exchange->headed) ? parts_ready (exchange, connection->server) : 0;

		if (exchange->active && exchange->headed && !ready && (exchange->kind == PARTS_KIND_CUT)) connection->over = true;

		const i64 window = (exchange->window < connection->window) ? exchange->window : connection->window;
		if (window <= 0) ready = 0;
		else if (ready > (u64) window) ready = (u64) window;

		if (ready) {
			const size_t length = parts_fill (exchange, bytes, ready, sizeof (bytes));

			const bool last = (exchange->sent + length) == exchange->total;

			exchange->window -= (i64) length;
			connection->window -= (i64) length;

			wrote = parts_two_frame (
				connection, HTTP2_FRAME_TYPE_DATA, last ? HTTP2_FRAME_FLAG_END_STREAM : 0, exchange->id, bytes, (u32) length
			);

			parts_count_sent (connection->server, exchange, length);

			if (last) exchange->active = false;
		}
	}

	return wrote;

}

static void parts_two_serve (PartsConnection *connection) {

	u8 bytes[PARTS_BUFFER_SIZE];

	connection->window = HTTP2_WINDOW_DEFAULT_SIZE;
	connection->initial_window = HTTP2_WINDOW_DEFAULT_SIZE;
	connection->decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (connection->decoder);

	http2_frame_parser_init (&connection->parser, parts_two_on_frame, connection, HTTP2_FRAME_DEFAULT_MAX_SIZE);

	u8 streams[HTTP2_FRAME_SETTING_SIZE] = { 0 };
	http2_frame_setting_write (streams, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, PARTS_STREAMS);
	(void) parts_two_frame (connection, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, streams, HTTP2_FRAME_SETTING_SIZE);

	while (!connection->over && !parts_is_stopping (connection->server)) {
		const bool wrote = parts_two_answer (connection);

		// what its client says is looked at after each frame, without a wait when there are more
		struct pollfd pfd = { .fd = connection->fd, .events = POLLIN, .revents = 0 };
		const bool pending = connection->ssl && SSL_pending (connection->ssl);
		const bool readable = pending || (poll (&pfd, 1, wrote ? 0 : PARTS_POLL) > 0);

		const int length = readable ? parts_read (connection, bytes, sizeof (bytes)) : 0;

		if (length < 0) connection->over = true;

		else if (length) {
			const size_t missing = HTTP2_CLIENT_PREFACE_SIZE - connection->preface;
			const size_t preface = ((size_t) length < missing) ? (size_t) length : missing;
			connection->preface += preface;

			(void) http2_frame_parser_execute (&connection->parser, bytes + preface, (size_t) length - preface);
		}
	}

	http2_frame_parser_end (&connection->parser);
	http2_hpack_decoder_delete (connection->decoder);

}

#pragma endregion

#pragma region connections

static int parts_alpn (
	SSL *ssl, const unsigned char **out, unsigned char *out_length,
	const unsigned char *in, unsigned int in_length, void *server_ptr
) {

	const PartsServer *server = (const PartsServer *) server_ptr;

	const char *protocol = __atomic_load_n (&server->http2, __ATOMIC_SEQ_CST) ? "h2" : "http/1.1";
	const size_t length = strlen (protocol);

	int result = SSL_TLSEXT_ERR_ALERT_FATAL;

	(void) ssl;

	for (unsigned int offset = 0; offset < in_length; offset += in[offset] + 1) {
		if ((in[offset] == length) && !memcmp (in + offset + 1, protocol, length)) {
			*out = in + offset + 1;
			*out_length = in[offset];

			result = SSL_TLSEXT_ERR_OK;
		}
	}

	return result;

}

static bool parts_handshake (PartsConnection *connection) {

	connection->ssl = SSL_new (connection->server->ctx);
	test_check_ptr (connection->ssl);

	(void) SSL_set_fd (connection->ssl, connection->fd);
	(void) SSL_set_mode (connection->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE);

	int result = 0;
	bool going = true;

	while (going && (result != 1) && !parts_is_stopping (connection->server)) {
		ERR_clear_error ();

		result = SSL_accept (connection->ssl);

		const int error = (result == 1) ? SSL_ERROR_NONE : SSL_get_error (connection->ssl, result);

		going = (result == 1) || (error == SSL_ERROR_WANT_READ) || (error == SSL_ERROR_WANT_WRITE);
	}

	return result == 1;

}

static void *parts_connection_thread (void *connection_ptr) {

	PartsConnection *connection = (PartsConnection *) connection_ptr;
	PartsServer *server = connection->server;

	// only this thread keeps the signal of a socket that its client closed: OpenSSL writes without asking for none
	sigset_t signals;
	(void) sigemptyset (&signals);
	(void) sigaddset (&signals, SIGPIPE);
	(void) pthread_sigmask (SIG_BLOCK, &signals, NULL);

	// a read and a write wait this time, and look at the end of the test
	const struct timeval timeout = { .tv_sec = 0, .tv_usec = PARTS_POLL * 1000 };
	(void) setsockopt (connection->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout));
	(void) setsockopt (connection->fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof (timeout));

	const int no_delay = 1;
	(void) setsockopt (connection->fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof (no_delay));

	if (server->mute) parts_one_silent (connection);

	else if (!server->secure || parts_handshake (connection)) {
		if (__atomic_load_n (&server->http2, __ATOMIC_SEQ_CST)) parts_two_serve (connection);
		else parts_one_serve (connection);
	}

	if (connection->ssl) {
		ERR_clear_error ();
		SSL_set_quiet_shutdown (connection->ssl, 1);
		SSL_free (connection->ssl);
	}

	(void) close (connection->fd);

	free (connection);

	test_counter_add (&server->ended);
	(void) __atomic_sub_fetch (&server->running, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

static void *parts_server_thread (void *server_ptr) {

	PartsServer *server = (PartsServer *) server_ptr;

	while (!parts_is_stopping (server)) {
		struct pollfd pfd = { .fd = server->listen_fd, .events = POLLIN, .revents = 0 };

		const int fd = (poll (&pfd, 1, PARTS_POLL) > 0) ? accept (server->listen_fd, NULL, NULL) : -1;

		if (fd > -1) {
			PartsConnection *connection = (PartsConnection *) calloc (1, sizeof (PartsConnection));
			test_check_ptr (connection);

			connection->server = server;
			connection->fd = fd;

			test_counter_add (&server->accepted);
			test_counter_add (&server->running);

			pthread_t thread = 0;
			test_check_int_eq (pthread_create (&thread, NULL, parts_connection_thread, connection), 0, NULL);
			(void) pthread_detach (thread);
		}
	}

	return NULL;

}

static PartsServer *parts_server_start (const bool mute) {

	PartsServer *server = (PartsServer *) calloc (1, sizeof (PartsServer));
	test_check_ptr (server);

	server->secure = parts_secure;
	server->http2 = parts_http2;
	server->mute = mute;

	if (server->secure) {
		server->ctx = SSL_CTX_new (TLS_server_method ());
		test_check_ptr (server->ctx);

		test_check_int_eq (SSL_CTX_use_certificate_chain_file (server->ctx, parts_certificates.server_chain), 1, NULL);
		test_check_int_eq (
			SSL_CTX_use_PrivateKey_file (server->ctx, parts_certificates.server_key, SSL_FILETYPE_PEM), 1, NULL
		);

		SSL_CTX_set_alpn_select_cb (server->ctx, parts_alpn, server);
	}

	server->listen_fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_true (server->listen_fd > -1);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	socklen_t length = sizeof (address);
	test_check_int_eq (bind (server->listen_fd, (const struct sockaddr *) &address, sizeof (address)), 0, NULL);
	test_check_int_eq (listen (server->listen_fd, PARTS_BACKLOG), 0, NULL);
	test_check_int_eq (getsockname (server->listen_fd, (struct sockaddr *) &address, &length), 0, NULL);

	server->port = ntohs (address.sin_port);

	test_check_int_eq (pthread_create (&server->thread, NULL, parts_server_thread, server), 0, NULL);

	return server;

}

static void parts_server_stop (PartsServer *server) {

	__atomic_store_n (&server->stopping, 1, __ATOMIC_SEQ_CST);

	(void) pthread_join (server->thread, NULL);

	while (parts_value (&server->running)) (void) poll (NULL, 0, PARTS_POLL);

	(void) close (server->listen_fd);

	SSL_CTX_free (server->ctx);

	free (server);

}

#pragma endregion

#pragma region client

// a request of the tests and what its handlers saw
typedef struct PartsRun {

	CerverHttpClientRequest *request;

	unsigned int heads;
	unsigned int pieces;
	unsigned int drained;
	unsigned int done;
	unsigned int paused;
	// the calls of a handler after the one that ended the request
	unsigned int late;
	unsigned int wrong;

	u64 received;
	u64 next_pause;

	unsigned int status;
	CerverHttpClientError error;
	size_t body_length;
	CerverHttpClientProtocol protocol;

	// what the test asks for
	bool refuses_head;
	bool pauses_head;
	bool cancels_head;
	u64 refuses_after;
	u64 pauses_every;

} PartsRun;

static CerverHttpClient *parts_client (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (parts_backend);
	test_check_ptr (client);

	if (parts_secure) {
		TlsSettings *settings = tls_settings_create ();
		test_check_ptr (settings);
		test_check_unsigned_eq (tls_settings_set_ca (settings, parts_certificates.authority, NULL), 0, NULL);
		test_check_unsigned_eq (cerver_http_client_set_tls (client, settings), 0, NULL);
		tls_settings_delete (settings);
	}

	else if (parts_http2) {
		cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	}

	return client;

}

static bool parts_on_head (const CerverHttpClientResponse *response, void *run_ptr) {

	PartsRun *run = (PartsRun *) run_ptr;

	run->status = cerver_http_client_response_status (response);

	if (parts_value (&run->pieces) || parts_value (&run->done)) test_counter_add (&run->late);

	if (run->pauses_head) {
		cerver_http_client_request_pause (run->request);
		test_counter_add (&run->paused);
	}

	if (run->cancels_head) cerver_http_client_request_cancel (run->request);

	test_counter_add (&run->heads);

	return !run->refuses_head;

}

static bool parts_on_body (
	const CerverHttpClientResponse *response, const void *piece, const size_t length, void *run_ptr
) {

	PartsRun *run = (PartsRun *) run_ptr;

	const bool in_order = parts_value (&run->heads) && !parts_value (&run->done) && length
		&& (cerver_http_client_response_status (response) == run->status);
	if (!in_order) test_counter_add (&run->late);

	const u64 received = run->received;

	(void) __atomic_add_fetch (&run->wrong, parts_wrong (received, (const u8 *) piece, length), __ATOMIC_SEQ_CST);
	__atomic_store_n (&run->received, received + length, __ATOMIC_SEQ_CST);

	test_counter_add (&run->pieces);

	if (run->pauses_every && ((received + length) >= run->next_pause)) {
		run->next_pause = received + length + run->pauses_every;

		cerver_http_client_request_pause (run->request);
		test_counter_add (&run->paused);
	}

	return !run->refuses_after || ((received + length) < run->refuses_after);

}

static void parts_on_drained (void *run_ptr) {

	PartsRun *run = (PartsRun *) run_ptr;

	if (parts_value (&run->done)) test_counter_add (&run->late);

	test_counter_add (&run->drained);

}

// what waited was sent: the body ends here, before the length that its head said
static void parts_on_drained_short (void *run_ptr) {

	PartsRun *run = (PartsRun *) run_ptr;

	if (cerver_http_client_request_write_end (run->request)) test_counter_add (&run->drained);

}

// a request that ended takes no more of its body, also in its own handler
static void parts_on_done_write (const CerverHttpClientResponse *response, void *run_ptr) {

	PartsRun *run = (PartsRun *) run_ptr;

	run->error = cerver_http_client_response_error (response);

	const bool took = (cerver_http_client_request_write (run->request, "a", 1) != CERVER_HTTP_CLIENT_WRITE_FAILED)
		|| !cerver_http_client_request_write_end (run->request);
	if (took) test_counter_add (&run->late);

	test_counter_add (&run->done);

}

static void parts_on_done (const CerverHttpClientResponse *response, void *run_ptr) {

	PartsRun *run = (PartsRun *) run_ptr;

	run->error = cerver_http_client_response_error (response);
	run->status = cerver_http_client_response_status (response);
	run->body_length = cerver_http_client_response_body (response).length;
	run->protocol = cerver_http_client_response_protocol (response);

	test_counter_add (&run->done);

}

static const char *parts_url (const char *host, const u16 port, const PartsKind kind, const u64 bytes) {

	static __thread char url[PARTS_URL_SIZE];

	(void) snprintf (
		url, sizeof (url), "%s://%s:%u/%u/%llu", parts_secure ? "https" : "http", host,
		(unsigned int) port, (unsigned int) kind, (unsigned long long) bytes
	);

	return url;

}

// a request with every handler and a reference of the test
static CerverHttpClientRequest *parts_request (
	CerverHttpClient *client, const PartsServer *server, PartsRun *run,
	const CerverHttpMethod method, const PartsKind kind, const u64 bytes
) {

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, method, parts_url ("127.0.0.1", server->port, kind, bytes)
	);
	test_check_ptr (request);

	cerver_http_client_request_set_head_handler (request, parts_on_head);
	cerver_http_client_request_set_body_handler (request, parts_on_body);

	run->request = cerver_http_client_request_reference (request);
	test_check_ptr_eq (run->request, request);

	return request;

}

static void parts_send (PartsRun *run) {

	test_check_unsigned_eq (cerver_http_client_request_send (run->request, parts_on_done, run), 0, NULL);

}

static void parts_wait (const unsigned int *counter, const unsigned int value) {

	test_check (test_wait_counter (counter, value, PARTS_WAIT * test_time_scale ()) >= value, "it did not happen in time");

}

// a request ended once, with an error, and nothing of it was called after that
static void parts_ended (PartsRun *run, const CerverHttpClientError error) {

	parts_wait (&run->done, 1);

	test_check_str_eq (
		cerver_http_client_error_to_string (run->error), cerver_http_client_error_to_string (error), NULL
	);
	test_check_unsigned_eq (parts_value (&run->late), 0, NULL);
	test_check_unsigned_eq (parts_value (&run->wrong), 0, NULL);

	// what is asked of a request that ended does nothing
	cerver_http_client_request_pause (run->request);
	cerver_http_client_request_resume (run->request);
	cerver_http_client_request_cancel (run->request);

	cerver_http_client_request_release (run->request);

	test_check_unsigned_eq (parts_value (&run->done), 1, NULL);

}

// writes a body of the pattern in pieces of many sizes, and waits when it is full
static void parts_write_body (PartsRun *run, const u64 total) {

	u8 bytes[PARTS_WRITE_SIZE];

	u64 written = 0;
	unsigned int turn = 0;

	while (written < total) {
		size_t length = (size_t) (1 + ((turn * 977) % PARTS_WRITE_SIZE));
		if (length > (total - written)) length = (size_t) (total - written);

		for (size_t idx = 0; idx < length; idx++) bytes[idx] = parts_pattern (written + idx);

		const unsigned int drained = parts_value (&run->drained);

		const CerverHttpClientWrite result = cerver_http_client_request_write (run->request, bytes, length);
		test_check (result != CERVER_HTTP_CLIENT_WRITE_FAILED, "a write failed");

		if (result == CERVER_HTTP_CLIENT_WRITE_DONE) {
			written += length;
			turn += 1;
		}

		else {
			parts_wait (&run->drained, drained + 1);
		}
	}

}

#pragma endregion

#pragma region tests

// what does nothing, and what a request takes before it is sent
static void test_parts_arguments (void) {

	test_check_null_ptr (cerver_http_client_request_reference (NULL));
	cerver_http_client_request_release (NULL);
	cerver_http_client_request_pause (NULL);
	cerver_http_client_request_resume (NULL);
	cerver_http_client_request_cancel (NULL);
	cerver_http_client_request_set_head_handler (NULL, parts_on_head);
	cerver_http_client_request_set_body_handler (NULL, parts_on_body);

	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (NULL, NULL, 1, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (NULL, "a", 1), CERVER_HTTP_CLIENT_WRITE_FAILED, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write_end (NULL), 1, NULL);

	test_check_str_eq (cerver_http_client_write_to_string (CERVER_HTTP_CLIENT_WRITE_DONE), "Done", NULL);
	test_check_str_eq (cerver_http_client_write_to_string (CERVER_HTTP_CLIENT_WRITE_FULL), "Full", NULL);
	test_check_str_eq (cerver_http_client_write_to_string ((CerverHttpClientWrite) 64), "Failed", NULL);
	test_check_str_eq (cerver_http_client_error_to_string (CERVER_HTTP_CLIENT_ERROR_CANCELLED), "Cancelled", NULL);

	CerverHttpClient *client = parts_client ();

	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, "http://localhost/");
	test_check_ptr (request);

	// one without a body in pieces takes none
	test_check_unsigned_eq (cerver_http_client_request_write (request, "a", 1), CERVER_HTTP_CLIENT_WRITE_FAILED, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write_end (request), 1, NULL);

	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, "bad\r\nvalue", SIZE_MAX, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_http_client_request_write (request, NULL, 1), CERVER_HTTP_CLIENT_WRITE_FAILED, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, NULL, 0), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);

	// a piece over the limit goes when nothing waits, and the next one does not
	char *big = (char *) calloc (1, PARTS_BIG_SIZE);
	test_check_ptr (big);
	test_check_unsigned_eq (cerver_http_client_request_write (request, big, PARTS_BIG_SIZE), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, big, 1), CERVER_HTTP_CLIENT_WRITE_FULL, NULL);

	// another body takes its place, and what was written is gone
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, PARTS_LIMIT * 2, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, big, PARTS_LIMIT), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, big, 1), CERVER_HTTP_CLIENT_WRITE_FULL, NULL);
	free (big);

	// a reference keeps a request that was deleted, that takes nothing more
	CerverHttpClientRequest *kept = cerver_http_client_request_reference (request);
	cerver_http_client_request_delete (request);
	test_check_unsigned_eq (cerver_http_client_request_write (kept, "a", 1), CERVER_HTTP_CLIENT_WRITE_FAILED, NULL);

	cerver_http_client_delete (client);

	cerver_http_client_request_cancel (kept);
	cerver_http_client_request_release (kept);

}

// the end of a head comes with as many bytes of the body as the biggest head: all of them are given
static void test_parts_receive_split (void) {

	CerverHttpClient *client = parts_client ();

	PartsRun run = { 0 };
	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, "http://localhost/");
	test_check_ptr (request);
	cerver_http_client_request_set_head_handler (request, parts_on_head);
	cerver_http_client_request_set_body_handler (request, parts_on_body);
	request->data = &run;
	run.request = request;

	char *response = (char *) malloc (HTTP_CLIENT_HEAD_SIZE + PARTS_SPLIT_HEAD_SIZE);
	test_check_ptr (response);
	const int head = snprintf (
		response, PARTS_SPLIT_HEAD_SIZE, "HTTP/1.1 200 OK\r\nContent-Length: %u\r\n\r\n", (unsigned int) HTTP_CLIENT_HEAD_SIZE
	);
	for (size_t idx = 0; idx < HTTP_CLIENT_HEAD_SIZE; idx++) response[(size_t) head + idx] = (char) parts_pattern (idx);

	http_client_response_start (request);
	test_check_unsigned_eq (
		http_client_response_read (request, response, PARTS_SPLIT_START), HTTP_CLIENT_READ_MORE, NULL
	);
	test_check_unsigned_eq (
		http_client_response_read (
			request, response + PARTS_SPLIT_START, (size_t) head + HTTP_CLIENT_HEAD_SIZE - PARTS_SPLIT_START
		), HTTP_CLIENT_READ_COMPLETE, NULL
	);

	test_check_unsigned_eq (run.heads, 1, NULL);
	test_check (run.received == HTTP_CLIENT_HEAD_SIZE, NULL);
	test_check_unsigned_eq (run.wrong, 0, NULL);
	test_check_unsigned_eq (run.late, 0, NULL);

	free (response);

	cerver_http_client_request_delete (request);
	cerver_http_client_delete (client);

}

// a response in pieces: its head first, every byte in its order, and nothing in memory
static void test_parts_receive (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();
	cerver_http_client_set_max_response_size (client, 1);

	static const u64 sizes[] = { 0, 1, PARTS_SOME_SIZE };

	for (size_t idx = 0; idx < (sizeof (sizes) / sizeof (sizes[0])); idx++) {
		PartsRun run = { 0 };
		(void) parts_request (client, server, &run, REQUEST_METHOD_GET, PARTS_KIND_BYTES, sizes[idx]);
		parts_send (&run);
		parts_ended (&run, CERVER_HTTP_CLIENT_ERROR_NONE);

		test_check_unsigned_eq (run.heads, 1, NULL);
		test_check_unsigned_eq (run.status, PARTS_STATUS_OK, NULL);
		test_check (run.received == sizes[idx], NULL);
		test_check_unsigned_eq (run.body_length, 0, NULL);
		test_check_unsigned_eq (
			run.protocol, parts_http2 ? CERVER_HTTP_CLIENT_PROTOCOL_HTTP2 : CERVER_HTTP_CLIENT_PROTOCOL_HTTP1, NULL
		);
	}

	// all of them went in one connection
	test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);

	// the head is told while the body waits
	PartsRun gated = { 0 };
	(void) parts_request (client, server, &gated, REQUEST_METHOD_GET, PARTS_KIND_GATE, 5);
	parts_send (&gated);
	parts_wait (&gated.heads, 1);
	test_check_unsigned_eq (parts_value (&gated.done), 0, NULL);
	test_check_unsigned_eq (parts_value (&gated.pieces), 0, NULL);
	__atomic_store_n (&server->opened, 1, __ATOMIC_SEQ_CST);
	parts_ended (&gated, CERVER_HTTP_CLIENT_ERROR_NONE);
	test_check (gated.received == 5, NULL);

	// a connection that ends in the middle: its pieces were given, and the request failed
	PartsRun cut = { 0 };
	(void) parts_request (client, server, &cut, REQUEST_METHOD_GET, PARTS_KIND_CUT, PARTS_SOME_SIZE);
	parts_send (&cut);
	parts_ended (&cut, CERVER_HTTP_CLIENT_ERROR_RECEIVE);
	test_check_unsigned_eq (cut.heads, 1, NULL);
	test_check (cut.received && (cut.received <= (PARTS_SOME_SIZE / 2)), NULL);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// a handler that says no, and one that cancels its request: nothing more is given
static void test_parts_refuse (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	PartsRun head = { .refuses_head = true };
	(void) parts_request (client, server, &head, REQUEST_METHOD_GET, PARTS_KIND_BYTES, PARTS_SOME_SIZE);
	parts_send (&head);
	parts_ended (&head, CERVER_HTTP_CLIENT_ERROR_CANCELLED);
	test_check_unsigned_eq (head.pieces, 0, NULL);

	PartsRun cancels = { .cancels_head = true };
	(void) parts_request (client, server, &cancels, REQUEST_METHOD_GET, PARTS_KIND_BYTES, PARTS_SOME_SIZE);
	parts_send (&cancels);
	parts_ended (&cancels, CERVER_HTTP_CLIENT_ERROR_CANCELLED);
	test_check_unsigned_eq (cancels.pieces, 0, NULL);

	// a response without a body is also cancelled by its head
	PartsRun empty = { .refuses_head = true };
	(void) parts_request (client, server, &empty, REQUEST_METHOD_GET, PARTS_KIND_BYTES, 0);
	parts_send (&empty);
	parts_ended (&empty, CERVER_HTTP_CLIENT_ERROR_CANCELLED);

	PartsRun body = { .refuses_after = PARTS_SOME_SIZE / 2 };
	(void) parts_request (client, server, &body, REQUEST_METHOD_GET, PARTS_KIND_BYTES, PARTS_SOME_SIZE);
	parts_send (&body);
	parts_ended (&body, CERVER_HTTP_CLIENT_ERROR_CANCELLED);
	test_check (body.received < PARTS_SOME_SIZE, NULL);

	// the connection of HTTP/2 goes on, the one of HTTP/1.1 is closed
	PartsRun next = { 0 };
	(void) parts_request (client, server, &next, REQUEST_METHOD_GET, PARTS_KIND_BYTES, 1);
	parts_send (&next);
	parts_ended (&next, CERVER_HTTP_CLIENT_ERROR_NONE);

	test_check_unsigned_eq (cerver_http_client_get_connections (client), parts_http2 ? 1 : 5, NULL);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

static void parts_upload (CerverHttpClient *client, PartsServer *server, const u64 total, const bool known, const bool early) {

	const unsigned int bodies = parts_value (&server->bodies);
	const u64 received = parts_value_64 (&server->received);

	PartsRun run = { 0 };
	CerverHttpClientRequest *request = parts_request (client, server, &run, REQUEST_METHOD_POST, PARTS_KIND_UPLOAD, 0);

	test_check_unsigned_eq (
		cerver_http_client_request_set_body_stream (
			request, "application/octet-stream", known ? (size_t) total : SIZE_MAX, parts_on_drained
		), 0, NULL
	);

	// what is written before the request is sent goes after its head
	if (early) {
		parts_write_body (&run, total);
		test_check_unsigned_eq (cerver_http_client_request_write_end (run.request), 0, NULL);
	}

	parts_send (&run);

	// the server has the whole request with the last byte of a length that it knows: it can answer before the end is told
	if (!early) {
		parts_write_body (&run, total);
		const u8 ended = cerver_http_client_request_write_end (run.request);
		test_check (!ended || known, "the end of a body was refused");
		if (ended) parts_wait (&run.done, 1);
	}

	test_check_unsigned_eq (cerver_http_client_request_write_end (run.request), 1, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (run.request, "a", 1), CERVER_HTTP_CLIENT_WRITE_FAILED, NULL);

	parts_ended (&run, CERVER_HTTP_CLIENT_ERROR_NONE);

	test_check_unsigned_eq (run.status, PARTS_STATUS_OK, NULL);
	test_check_unsigned_eq (parts_value (&server->bodies), bodies + 1, NULL);
	test_check (parts_value_64 (&server->received) == (received + total), NULL);
	test_check_unsigned_eq (parts_value (&server->wrong), 0, NULL);

}

// a body in pieces, with its length and without it: every byte in its order, and the connection is kept
static void test_parts_send (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	static const u64 sizes[] = { 0, 1, PARTS_SOME_SIZE };

	for (size_t idx = 0; idx < (sizeof (sizes) / sizeof (sizes[0])); idx++) {
		parts_upload (client, server, sizes[idx], true, false);
		parts_upload (client, server, sizes[idx], false, false);
	}

	parts_upload (client, server, PARTS_LIMIT / 4, true, true);
	parts_upload (client, server, PARTS_LIMIT / 4, false, true);

	test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);

	// one that a thread waits for, with what was written before
	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, REQUEST_METHOD_PUT, parts_url ("127.0.0.1", server->port, PARTS_KIND_UPLOAD, 0)
	);
	test_check_ptr (request);

	const u8 first = parts_pattern (0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, 1, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, &first, 1), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write_end (request), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_perform (request), 0, NULL);
	test_check_unsigned_eq (
		cerver_http_client_response_status (cerver_http_client_request_response (request)), PARTS_STATUS_OK, NULL
	);
	cerver_http_client_request_delete (request);

	test_check_unsigned_eq (parts_value (&server->wrong), 0, NULL);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// a body that is not the one that its head said fails its request, and a server can answer before it
static void test_parts_send_broken (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	PartsRun shorter = { 0 };
	CerverHttpClientRequest *request = parts_request (client, server, &shorter, REQUEST_METHOD_POST, PARTS_KIND_UPLOAD, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, 8, parts_on_drained), 0, NULL);
	parts_send (&shorter);
	test_check_unsigned_eq (cerver_http_client_request_write (shorter.request, "1234", 4), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write_end (shorter.request), 1, NULL);
	parts_ended (&shorter, CERVER_HTTP_CLIENT_ERROR_SEND);

	PartsRun longer = { 0 };
	request = parts_request (client, server, &longer, REQUEST_METHOD_POST, PARTS_KIND_UPLOAD, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, 8, parts_on_drained), 0, NULL);
	parts_send (&longer);
	test_check_unsigned_eq (
		cerver_http_client_request_write (longer.request, "123456789", 9), CERVER_HTTP_CLIENT_WRITE_FAILED, NULL
	);
	parts_ended (&longer, CERVER_HTTP_CLIENT_ERROR_SEND);

	test_check_unsigned_eq (parts_value (&server->bodies), 0, NULL);

	// the server answers with its head alone: the request ended, and its body goes nowhere
	PartsRun early = { 0 };
	request = parts_request (client, server, &early, REQUEST_METHOD_POST, PARTS_KIND_EARLY, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, parts_on_drained), 0, NULL);
	parts_send (&early);
	parts_wait (&early.done, 1);
	test_check_unsigned_eq (early.status, PARTS_STATUS_EARLY, NULL);

	// its loop leaves it right after its handler
	CerverHttpClientWrite result = CERVER_HTTP_CLIENT_WRITE_DONE;
	const double deadline = test_wait_now () + (double) (PARTS_WAIT * test_time_scale ());
	while ((result != CERVER_HTTP_CLIENT_WRITE_FAILED) && (test_wait_now () < deadline)) {
		result = cerver_http_client_request_write (early.request, "a", 1);
		(void) poll (NULL, 0, 1);
	}
	test_check_unsigned_eq (result, CERVER_HTTP_CLIENT_WRITE_FAILED, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write_end (early.request), 1, NULL);
	parts_ended (&early, CERVER_HTTP_CLIENT_ERROR_NONE);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// a body that ends before its length, with what waited of it already on its way: it never goes out as a whole one
static void test_parts_send_short (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	u8 *bytes = (u8 *) calloc (1, PARTS_LIMIT);
	test_check_ptr (bytes);

	PartsRun run = { 0 };
	CerverHttpClientRequest *request = parts_request (client, server, &run, REQUEST_METHOD_POST, PARTS_KIND_UPLOAD, 0);
	test_check_unsigned_eq (
		cerver_http_client_request_set_body_stream (request, NULL, PARTS_LIMIT * 2, parts_on_drained_short), 0, NULL
	);
	test_check_unsigned_eq (
		cerver_http_client_request_write (request, bytes, PARTS_LIMIT / 2), CERVER_HTTP_CLIENT_WRITE_DONE, NULL
	);
	test_check_unsigned_eq (
		cerver_http_client_request_write (request, bytes, PARTS_LIMIT), CERVER_HTTP_CLIENT_WRITE_FULL, NULL
	);
	parts_send (&run);
	parts_wait (&run.done, 1);
	(void) poll (NULL, 0, (int) test_milliseconds (PARTS_DRIP));

	test_check_unsigned_eq (run.error, CERVER_HTTP_CLIENT_ERROR_SEND, NULL);
	test_check_unsigned_eq (parts_value (&run.drained), 1, NULL);
	test_check_unsigned_eq (parts_value (&server->bodies), 0, "a short body went out as a whole one");
	cerver_http_client_request_release (run.request);

	// what the connection asks before it is kept
	request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, "http://localhost/");
	test_check_ptr (request);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, 8, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, "1234", 4), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write_end (request), 1, NULL);
	test_check_true (http_client_parts_next (request));
	http_client_parts_sent (request);
	test_check_false (http_client_parts_next (request));
	test_check_false (http_client_parts_are_done (&request->parts));
	cerver_http_client_request_delete (request);

	// it is told once that what waited was sent, when all of it was
	PartsRun waits = { 0 };
	request = cerver_http_client_request_create (client, REQUEST_METHOD_POST, "http://localhost/");
	test_check_ptr (request);
	request->data = &waits;
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, parts_on_drained), 0, NULL);
	test_check_unsigned_eq (
		cerver_http_client_request_write (request, bytes, PARTS_LIMIT / 2), CERVER_HTTP_CLIENT_WRITE_DONE, NULL
	);
	test_check_true (http_client_parts_next (request));
	test_check_unsigned_eq (
		cerver_http_client_request_write (request, bytes, PARTS_LIMIT / 2), CERVER_HTTP_CLIENT_WRITE_DONE, NULL
	);
	test_check_unsigned_eq (cerver_http_client_request_write (request, bytes, 1), CERVER_HTTP_CLIENT_WRITE_FULL, NULL);
	http_client_parts_sent (request);
	test_check_unsigned_eq (waits.drained, 0, NULL);
	test_check_true (http_client_parts_next (request));
	http_client_parts_sent (request);
	test_check_unsigned_eq (waits.drained, 1, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, bytes, 1), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
	test_check_true (http_client_parts_next (request));
	http_client_parts_sent (request);
	test_check_unsigned_eq (waits.drained, 1, NULL);

	// one that was cancelled takes nothing more, also before its loop knows
	cerver_http_client_request_cancel (request);
	test_check_unsigned_eq (cerver_http_client_request_write (request, bytes, 1), CERVER_HTTP_CLIENT_WRITE_FAILED, NULL);
	cerver_http_client_request_delete (request);

	free (bytes);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// a body that failed before the request was sent and that another one replaced
static void test_parts_send_replaced (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	const u8 first = parts_pattern (0);

	PartsRun run = { 0 };
	CerverHttpClientRequest *request = parts_request (client, server, &run, REQUEST_METHOD_POST, PARTS_KIND_UPLOAD, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, 3, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, "12345", 5), CERVER_HTTP_CLIENT_WRITE_FAILED, NULL);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, 1, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, &first, 1), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write_end (request), 0, NULL);
	parts_send (&run);
	parts_ended (&run, CERVER_HTTP_CLIENT_ERROR_NONE);
	test_check_unsigned_eq (parts_value (&server->bodies), 1, NULL);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// a body without bytes, that ended before its connection was seen closed: it is sent again with HTTP/2, and its end too
static void test_parts_send_empty_again (void) {

	PartsServer *server = parts_server_start (false);
	__atomic_store_n (&server->switches, true, __ATOMIC_SEQ_CST);

	CerverHttpClient *client = parts_client ();

	for (unsigned int idx = 0; idx < 2; idx++) {
		PartsRun run = { 0 };
		CerverHttpClientRequest *request = parts_request (client, server, &run, REQUEST_METHOD_PUT, PARTS_KIND_UPLOAD, 0);
		test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, 0, NULL), 0, NULL);
		test_check_unsigned_eq (cerver_http_client_request_write_end (request), 0, NULL);

		parts_send (&run);
		parts_ended (&run, CERVER_HTTP_CLIENT_ERROR_NONE);

		test_check_unsigned_eq (
			run.protocol, idx ? CERVER_HTTP_CLIENT_PROTOCOL_HTTP2 : CERVER_HTTP_CLIENT_PROTOCOL_HTTP1, NULL
		);
	}

	test_check_unsigned_eq (parts_value (&server->accepted), 2, NULL);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// what was written of a body is gone: its request is not sent again, also when its method and its server allow it
static void test_parts_send_once (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	// HTTP/2: the server says that it did not process it. HTTP/1.1: a connection that was kept ends with the request
	if (!parts_http2) {
		__atomic_store_n (&server->switches, true, __ATOMIC_SEQ_CST);

		PartsRun first = { 0 };
		(void) parts_request (client, server, &first, REQUEST_METHOD_GET, PARTS_KIND_BYTES, 1);
		parts_send (&first);
		parts_ended (&first, CERVER_HTTP_CLIENT_ERROR_NONE);
	}

	PartsRun run = { 0 };
	CerverHttpClientRequest *request = parts_request (client, server, &run, REQUEST_METHOD_PUT, PARTS_KIND_REFUSED, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, 8, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_write (request, "1234", 4), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
	parts_send (&run);

	parts_wait (&run.done, 1);
	test_check (run.error != CERVER_HTTP_CLIENT_ERROR_NONE, NULL);
	if (parts_http2) test_check_unsigned_eq (run.error, CERVER_HTTP_CLIENT_ERROR_REFUSED, NULL);
	cerver_http_client_request_release (run.request);

	(void) poll (NULL, 0, (int) test_milliseconds (PARTS_DRIP));
	test_check_unsigned_eq (parts_value (&server->accepted), 1, "a body that is gone was sent again");
	test_check_unsigned_eq (parts_value (&server->requests), 1, NULL);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// a request that ended takes no more of its body, from the moment that its handler is called
static void test_parts_send_ended (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	PartsRun run = { 0 };
	CerverHttpClientRequest *request = parts_request (client, server, &run, REQUEST_METHOD_POST, PARTS_KIND_EARLY, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_request_send (request, parts_on_done_write, &run), 0, NULL);
	parts_ended (&run, CERVER_HTTP_CLIENT_ERROR_NONE);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// a paused request waits for the only connection of its destination, that another one leaves around the moment when
// its time ends: it goes out, also without a resume
static void test_parts_pause_waiting (void) {

	const u32 inactivity = test_milliseconds (PARTS_INACTIVITY);

	for (u32 delay = 0; !parts_http2 && (delay <= PARTS_SWEEP); delay += PARTS_SWEEP_STEP) {
		PartsServer *server = parts_server_start (false);
		CerverHttpClient *client = parts_client ();
		cerver_http_client_set_max_connections (client, 1);

		PartsRun first = { 0 };
		(void) parts_request (client, server, &first, REQUEST_METHOD_GET, PARTS_KIND_GATE, 1);
		parts_send (&first);
		parts_wait (&first.heads, 1);

		PartsRun waits = { 0 };
		cerver_http_client_request_set_timeout (
			parts_request (client, server, &waits, REQUEST_METHOD_GET, PARTS_KIND_BYTES, 1), inactivity
		);
		cerver_http_client_request_pause (waits.request);
		parts_send (&waits);

		(void) poll (NULL, 0, (int) (inactivity + delay));
		__atomic_store_n (&server->opened, 1, __ATOMIC_SEQ_CST);
		parts_ended (&first, CERVER_HTTP_CLIENT_ERROR_NONE);

		test_check (
			test_wait_counter (&server->requests, 2, PARTS_WAKE * test_time_scale ()) == 2,
			"a paused request was left in the queue of its destination"
		);

		cerver_http_client_request_resume (waits.request);
		parts_ended (&waits, CERVER_HTTP_CLIENT_ERROR_NONE);

		cerver_http_client_delete (client);
		parts_server_stop (server);
	}

}

// what is written to a paused request whose time ended does not start its time: it still goes out when it is its turn
static void test_parts_pause_written (void) {

	if (!parts_http2) {
		const u32 inactivity = test_milliseconds (PARTS_INACTIVITY);

		PartsServer *server = parts_server_start (false);
		CerverHttpClient *client = parts_client ();
		cerver_http_client_set_max_connections (client, 1);

		PartsRun first = { 0 };
		(void) parts_request (client, server, &first, REQUEST_METHOD_GET, PARTS_KIND_GATE, 1);
		parts_send (&first);
		parts_wait (&first.heads, 1);

		PartsRun waits = { 0 };
		CerverHttpClientRequest *request = parts_request (client, server, &waits, REQUEST_METHOD_POST, PARTS_KIND_UPLOAD, 0);
		cerver_http_client_request_set_timeout (request, inactivity);
		test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, 8, NULL), 0, NULL);
		cerver_http_client_request_pause (request);
		parts_send (&waits);

		(void) poll (NULL, 0, (int) (inactivity * 2));
		test_check_unsigned_eq (cerver_http_client_request_write (waits.request, "1234", 4), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
		(void) poll (NULL, 0, (int) (inactivity * 2));

		__atomic_store_n (&server->opened, 1, __ATOMIC_SEQ_CST);
		parts_ended (&first, CERVER_HTTP_CLIENT_ERROR_NONE);

		test_check (
			test_wait_counter (&server->requests, 2, PARTS_WAKE * test_time_scale ()) == 2,
			"a paused request that was written was left in the queue of its destination"
		);

		cerver_http_client_request_resume (waits.request);
		test_check_unsigned_eq (cerver_http_client_request_write (waits.request, "5678", 4), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
		parts_ended (&waits, CERVER_HTTP_CLIENT_ERROR_NONE);

		cerver_http_client_delete (client);
		parts_server_stop (server);
	}

}

// a paused request that its server refused is sent again, also when its time ends before that
static void test_parts_pause_refused (void) {

	if (parts_http2) {
		PartsServer *server = parts_server_start (false);
		CerverHttpClient *client = parts_client ();

		// its connection is open: the time of the request is only the one of its stream
		PartsRun first = { 0 };
		(void) parts_request (client, server, &first, REQUEST_METHOD_GET, PARTS_KIND_BYTES, 1);
		parts_send (&first);
		parts_ended (&first, CERVER_HTTP_CLIENT_ERROR_NONE);

		PartsRun run = { 0 };
		cerver_http_client_request_set_timeout (
			parts_request (client, server, &run, REQUEST_METHOD_GET, PARTS_KIND_REFUSED, 0), PARTS_REFUSED_TIME
		);
		cerver_http_client_request_pause (run.request);
		parts_send (&run);

		parts_wait (&server->refused, 1);
		test_check (
			test_wait_counter (&server->requests, 3, PARTS_WAKE * test_time_scale ()) == 3,
			"a paused request that was refused was not sent again"
		);

		cerver_http_client_request_resume (run.request);
		parts_ended (&run, CERVER_HTTP_CLIENT_ERROR_NONE);

		cerver_http_client_delete (client);
		parts_server_stop (server);
	}

}

static long parts_memory (void) {

	long pages = 0;

	FILE *file = fopen ("/proc/self/statm", "r");
	test_check_ptr (file);
	test_check_int_eq (fscanf (file, "%*d %ld", &pages), 1, NULL);
	(void) fclose (file);

	return pages * sysconf (_SC_PAGESIZE);

}

// waits until a counter of bytes stops: the kernel makes the buffers of the sockets bigger while they fill
static u64 parts_settle (const u64 *counter) {

	const double deadline = test_wait_now () + (double) (PARTS_WAIT * test_time_scale ());

	u64 last = 0;
	u64 value = parts_value_64 (counter);

	do {
		last = value;

		(void) poll (NULL, 0, (int) test_milliseconds (PARTS_INACTIVITY));

		value = parts_value_64 (counter);
	} while ((value != last) && (test_wait_now () < deadline));

	test_check (value == last, "the server of a paused request goes on");

	return value;

}

// a long response whose destination is slow: its server stops, the memory does not grow, and the others go on
static void test_parts_pause (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();
	cerver_http_client_set_request_timeout (client, 0);

	PartsRun run = { .next_pause = PARTS_PAUSE_EVERY, .pauses_every = PARTS_PAUSE_EVERY };
	(void) parts_request (client, server, &run, REQUEST_METHOD_GET, PARTS_KIND_BYTES, PARTS_LONG_SIZE);
	parts_send (&run);

	parts_wait (&run.paused, 1);
	const long memory = parts_memory ();

	unsigned int pauses = 0;
	while (!parts_value (&run.done)) {
		if (parts_value (&run.paused) > pauses) {
			pauses += 1;

			// the first pause is looked at: nothing arrives in it once what was on its way did
			if (pauses == 1) {
				(void) poll (NULL, 0, (int) test_milliseconds (PARTS_INACTIVITY));

				const u64 received = parts_value_64 (&run.received);
				const u64 sent = parts_settle (&server->sent);

				test_check (parts_value_64 (&run.received) == received, "a paused request got more bytes");
				test_check (sent <= (received + PARTS_PAUSED_BYTES), NULL);

				// another request of the same destination, in HTTP/2 also of the same connection
				PartsRun other = { 0 };
				(void) parts_request (client, server, &other, REQUEST_METHOD_GET, PARTS_KIND_BYTES, PARTS_SOME_SIZE);
				parts_send (&other);
				parts_ended (&other, CERVER_HTTP_CLIENT_ERROR_NONE);
				test_check (other.received == PARTS_SOME_SIZE, NULL);
			}

			cerver_http_client_request_resume (run.request);
		}

		(void) poll (NULL, 0, 1);
	}

	const long growth = parts_memory () - memory;

	parts_ended (&run, CERVER_HTTP_CLIENT_ERROR_NONE);
	test_check (run.received == PARTS_LONG_SIZE, NULL);
	test_check (pauses > 4, "it was paused a few times only");

	// the sanitizers keep what is freed
	#ifndef PARTS_SANITIZER
	test_check (growth < PARTS_PAUSED_MEMORY, "the memory grew with a response in pieces");
	#endif
	(void) growth;

	test_check_unsigned_eq (cerver_http_client_get_connections (client), parts_http2 ? 1 : 2, NULL);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// the time of a request in pieces is the one without activity, and it does not count in a pause
static void test_parts_timeout (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	const u32 inactivity = test_milliseconds (PARTS_INACTIVITY);
	cerver_http_client_set_request_timeout (client, inactivity);

	// three times its inactivity in total, a byte at a time
	PartsRun slow = { 0 };
	(void) parts_request (client, server, &slow, REQUEST_METHOD_GET, PARTS_KIND_DRIP, PARTS_DRIPS);
	parts_send (&slow);
	parts_ended (&slow, CERVER_HTTP_CLIENT_ERROR_NONE);
	test_check (slow.received == PARTS_DRIPS, NULL);

	PartsRun stalled = { 0 };
	(void) parts_request (client, server, &stalled, REQUEST_METHOD_GET, PARTS_KIND_STALL, 8);
	parts_send (&stalled);
	parts_ended (&stalled, CERVER_HTTP_CLIENT_ERROR_TIMEOUT);
	test_check (stalled.received == 4, NULL);

	PartsRun paused = { .pauses_head = true };
	(void) parts_request (client, server, &paused, REQUEST_METHOD_GET, PARTS_KIND_STALL, 8);
	parts_send (&paused);
	parts_wait (&paused.paused, 1);
	(void) poll (NULL, 0, (int) (inactivity * 3));
	test_check_unsigned_eq (parts_value (&paused.done), 0, "a paused request ended by its time");
	cerver_http_client_request_resume (paused.request);
	parts_ended (&paused, CERVER_HTTP_CLIENT_ERROR_TIMEOUT);

	// each piece that is written counts
	PartsRun upload = { 0 };
	CerverHttpClientRequest *request = parts_request (client, server, &upload, REQUEST_METHOD_POST, PARTS_KIND_UPLOAD, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, NULL), 0, NULL);
	parts_send (&upload);
	for (unsigned int idx = 0; idx < PARTS_DRIPS; idx++) {
		const u8 byte = parts_pattern (idx);
		test_check_unsigned_eq (cerver_http_client_request_write (upload.request, &byte, 1), CERVER_HTTP_CLIENT_WRITE_DONE, NULL);
		(void) poll (NULL, 0, (int) test_milliseconds (PARTS_DRIP));
	}
	test_check_unsigned_eq (cerver_http_client_request_write_end (upload.request), 0, NULL);
	parts_ended (&upload, CERVER_HTTP_CLIENT_ERROR_NONE);

	// and one that nobody writes ends
	PartsRun idle = { 0 };
	request = parts_request (client, server, &idle, REQUEST_METHOD_POST, PARTS_KIND_UPLOAD, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, NULL), 0, NULL);
	parts_send (&idle);
	parts_ended (&idle, CERVER_HTTP_CLIENT_ERROR_TIMEOUT);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

static void parts_cancelled (PartsRun *run) {

	cerver_http_client_request_cancel (run->request);

	parts_ended (run, CERVER_HTTP_CLIENT_ERROR_CANCELLED);

}

// a request is cancelled wherever it is, and its destination goes on
static void test_parts_cancel (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();
	cerver_http_client_set_max_connections (client, 1);

	// before it is sent: it never goes out
	PartsRun before = { 0 };
	(void) parts_request (client, server, &before, REQUEST_METHOD_GET, PARTS_KIND_BYTES, 1);
	cerver_http_client_request_cancel (before.request);
	test_check_unsigned_eq (parts_value (&before.done), 0, NULL);
	parts_send (&before);
	parts_ended (&before, CERVER_HTTP_CLIENT_ERROR_CANCELLED);
	test_check_unsigned_eq (parts_value (&server->requests), 0, NULL);

	// without an answer, and the one that waits for its place in HTTP/1.1
	PartsRun silent = { 0 };
	(void) parts_request (client, server, &silent, REQUEST_METHOD_GET, PARTS_KIND_SILENT, 0);
	parts_send (&silent);
	parts_wait (&server->requests, 1);

	PartsRun waits = { 0 };
	(void) parts_request (client, server, &waits, REQUEST_METHOD_GET, PARTS_KIND_SILENT, 0);
	parts_send (&waits);
	(void) poll (NULL, 0, PARTS_POLL);
	parts_cancelled (&waits);

	parts_cancelled (&silent);

	// in the middle of a response, also of one that is paused
	PartsRun middle = { 0 };
	(void) parts_request (client, server, &middle, REQUEST_METHOD_GET, PARTS_KIND_STALL, 8);
	parts_send (&middle);
	parts_wait (&middle.pieces, 1);
	parts_cancelled (&middle);

	PartsRun paused = { .pauses_head = true };
	(void) parts_request (client, server, &paused, REQUEST_METHOD_GET, PARTS_KIND_BYTES, PARTS_LONG_SIZE);
	parts_send (&paused);
	parts_wait (&paused.paused, 1);
	(void) poll (NULL, 0, PARTS_POLL);
	parts_cancelled (&paused);

	// in the middle of a body that its server does not read: the send of its bytes did not end
	PartsRun upload = { 0 };
	CerverHttpClientRequest *request = parts_request (client, server, &upload, REQUEST_METHOD_POST, PARTS_KIND_SILENT, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, parts_on_drained), 0, NULL);
	char *big = (char *) calloc (1, PARTS_STUCK_SIZE);
	test_check_ptr (big);
	test_check_unsigned_eq (
		cerver_http_client_request_write (upload.request, big, PARTS_STUCK_SIZE), CERVER_HTTP_CLIENT_WRITE_DONE, NULL
	);
	free (big);
	parts_send (&upload);
	(void) poll (NULL, 0, (int) test_milliseconds (PARTS_DRIP));
	parts_cancelled (&upload);

	// the place of each one was left
	PartsRun last = { 0 };
	(void) parts_request (client, server, &last, REQUEST_METHOD_GET, PARTS_KIND_BYTES, PARTS_SOME_SIZE);
	parts_send (&last);
	parts_ended (&last, CERVER_HTTP_CLIENT_ERROR_NONE);
	test_check (last.received == PARTS_SOME_SIZE, NULL);

	if (parts_http2) {
		test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);
		test_check (parts_value (&server->cancelled) >= 4, "the streams were not cancelled");
	}

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// a request is cancelled while its connection is being opened: the one that waits for it goes on
static void test_parts_cancel_opening (void) {

	PartsServer *server = parts_server_start (true);
	CerverHttpClient *client = parts_client ();
	cerver_http_client_set_max_connections (client, 1);

	PartsRun first = { 0 };
	(void) parts_request (client, server, &first, REQUEST_METHOD_GET, PARTS_KIND_BYTES, 1);
	parts_send (&first);
	parts_wait (&server->accepted, 1);

	PartsRun second = { 0 };
	(void) parts_request (client, server, &second, REQUEST_METHOD_GET, PARTS_KIND_BYTES, 1);
	parts_send (&second);
	(void) poll (NULL, 0, PARTS_POLL);

	parts_cancelled (&first);

	test_check_unsigned_eq (parts_value (&second.done), 0, NULL);
	parts_cancelled (&second);

	// a handshake that did not end goes on with the next request
	if (parts_secure) test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);

	cerver_http_client_delete (client);
	parts_server_stop (server);

}

// the requests of the test of the threads, that ask everything of them at any time
typedef struct PartsRace {

	PartsRun *runs;
	unsigned int sent;
	unsigned int seed;

} PartsRace;

static void *parts_race_thread (void *race_ptr) {

	const PartsRace *race = (const PartsRace *) race_ptr;

	unsigned int seed = race->seed;

	for (unsigned int idx = 0; idx < PARTS_RACES; idx++) {
		while (parts_value (&race->sent) <= idx) (void) sched_yield ();

		CerverHttpClientRequest *request = race->runs[idx].request;

		// from the start of the request to a while after its end
		const unsigned int spins = (unsigned int) rand_r (&seed) % 20000;
		for (volatile unsigned int spin = 0; spin < spins; spin = spin + 1);

		cerver_http_client_request_pause (request);
		(void) cerver_http_client_request_write (request, "abcd", 4);
		if (rand_r (&seed) & 1) (void) cerver_http_client_request_write_end (request);
		cerver_http_client_request_resume (request);
		if (rand_r (&seed) & 1) cerver_http_client_request_cancel (request);
	}

	return NULL;

}

// the requests that nobody ended or that stayed in a pause go on until they end
static void parts_race_settle (const PartsRace *race, const unsigned int first, const unsigned int end) {

	for (unsigned int idx = first; idx < end; idx++) {
		PartsRun *run = &race->runs[idx];

		(void) cerver_http_client_request_write_end (run->request);

		const double deadline = test_wait_now () + (double) (PARTS_WAIT * test_time_scale ());
		while (!parts_value (&run->done) && (test_wait_now () < deadline)) {
			cerver_http_client_request_resume (run->request);
			(void) sched_yield ();
		}

		test_check_unsigned_eq (parts_value (&run->done), 1, "a request did not end");
	}

}

// other threads pause, write, resume and cancel requests that start and end: each one ends once
static void test_parts_race (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	PartsRace race = { 0 };
	race.runs = (PartsRun *) calloc (PARTS_RACES, sizeof (PartsRun));
	test_check_ptr (race.runs);

	PartsRace races[PARTS_RACE_THREADS];
	pthread_t threads[PARTS_RACE_THREADS];

	// each thread sees the requests through the same counter
	for (unsigned int idx = 0; idx < PARTS_RACE_THREADS; idx++) {
		races[idx] = race;
		races[idx].seed = idx + 1;
		test_check_int_eq (pthread_create (&threads[idx], NULL, parts_race_thread, &races[idx]), 0, NULL);
	}

	for (unsigned int idx = 0; idx < PARTS_RACES; idx++) {
		PartsRun *run = &race.runs[idx];

		// a name is looked for by another thread, that also gives the request back
		CerverHttpClientRequest *request = cerver_http_client_request_create (
			client, REQUEST_METHOD_POST,
			parts_url (
				((idx % 3) || parts_secure) ? "127.0.0.1" : "localhost", server->port,
				(idx & 1) ? PARTS_KIND_UPLOAD : PARTS_KIND_BYTES, 64
			)
		);
		test_check_ptr (request);

		cerver_http_client_request_set_body_handler (request, parts_on_body);
		cerver_http_client_request_set_head_handler (request, parts_on_head);

		if (idx & 1) {
			test_check_unsigned_eq (
				cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, parts_on_drained), 0, NULL
			);
		}

		run->request = cerver_http_client_request_reference (request);

		// some are asked before they are sent
		if (idx % 5) parts_send (run);

		for (unsigned int thread = 0; thread < PARTS_RACE_THREADS; thread++) test_counter_add (&races[thread].sent);

		if (!(idx % 5)) parts_send (run);

		if ((idx % PARTS_TOGETHER) == (PARTS_TOGETHER - 1)) parts_race_settle (&race, idx + 1 - PARTS_TOGETHER, idx + 1);
	}

	for (unsigned int idx = 0; idx < PARTS_RACE_THREADS; idx++) (void) pthread_join (threads[idx], NULL);

	parts_race_settle (&race, 0, PARTS_RACES);

	cerver_http_client_delete (client);

	// their references outlive the client
	for (unsigned int idx = 0; idx < PARTS_RACES; idx++) {
		PartsRun *run = &race.runs[idx];

		test_check_unsigned_eq (parts_value (&run->done), 1, NULL);
		test_check_unsigned_eq (parts_value (&run->late), 0, NULL);

		const bool expected = (run->error == CERVER_HTTP_CLIENT_ERROR_NONE) || (run->error == CERVER_HTTP_CLIENT_ERROR_CANCELLED);
		test_check (expected, cerver_http_client_error_to_string (run->error));

		cerver_http_client_request_cancel (run->request);
		cerver_http_client_request_release (run->request);
	}

	free (race.runs);

	parts_server_stop (server);

}

// a client is deleted with requests that are paused, that wait and that write: all of them are told
static void test_parts_delete (void) {

	PartsServer *server = parts_server_start (false);
	CerverHttpClient *client = parts_client ();

	PartsRun paused = { .pauses_head = true };
	(void) parts_request (client, server, &paused, REQUEST_METHOD_GET, PARTS_KIND_BYTES, PARTS_LONG_SIZE);
	parts_send (&paused);
	parts_wait (&paused.paused, 1);

	PartsRun upload = { 0 };
	CerverHttpClientRequest *request = parts_request (client, server, &upload, REQUEST_METHOD_POST, PARTS_KIND_UPLOAD, 0);
	test_check_unsigned_eq (cerver_http_client_request_set_body_stream (request, NULL, SIZE_MAX, parts_on_drained), 0, NULL);
	parts_send (&upload);
	parts_wait (&server->requests, 2);

	cerver_http_client_delete (client);

	parts_ended (&paused, CERVER_HTTP_CLIENT_ERROR_STOPPED);
	parts_ended (&upload, CERVER_HTTP_CLIENT_ERROR_STOPPED);

	parts_server_stop (server);

}

#pragma endregion

static void parts_tests_run (void) {

	static const struct { bool secure; bool http2; const char *name; } runs[] = {
		{ false, false, "HTTP/1.1" }, { false, true, "HTTP/2" },
		{ true, false, "HTTP/1.1 with TLS" }, { true, true, "HTTP/2 with TLS" }
	};

	for (size_t idx = 0; idx < (sizeof (runs) / sizeof (runs[0])); idx++) {
		parts_secure = runs[idx].secure;
		parts_http2 = runs[idx].http2;

		(void) printf ("%s\n", runs[idx].name);

		test_run (test_parts_arguments);
		test_run (test_parts_race);
		test_run (test_parts_receive);
		test_run (test_parts_receive_split);
		test_run (test_parts_refuse);
		test_run (test_parts_send);
		test_run (test_parts_send_broken);
		test_run (test_parts_send_short);
		test_run (test_parts_send_replaced);
		test_run (test_parts_send_once);
		test_run (test_parts_send_ended);
		if (parts_secure && !parts_http2) test_run (test_parts_send_empty_again);
		test_run (test_parts_pause);
		test_run (test_parts_pause_waiting);
		test_run (test_parts_pause_written);
		test_run (test_parts_pause_refused);
		test_run (test_parts_timeout);
		test_run (test_parts_cancel);
		test_run (test_parts_cancel_opening);
		test_run (test_parts_delete);
	}

}

static bool parts_uring_available (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_URING);

	const bool available = (client != NULL);

	if (available) cerver_http_client_delete (client);
	else (void) printf ("\nio_uring is not available, the tests of the HTTP client in pieces and it are skipped\n");

	return available;

}

void http_tests_client_parts (void) {

	(void) printf ("\nTesting the HTTP client in pieces...\n");

	test_certificates_create (&parts_certificates);

	if (!test_backend_is (TEST_BACKEND_URING)) {
		parts_backend = CERVER_EVENTS_BACKEND_EPOLL;

		(void) printf ("\nepoll\n");

		parts_tests_run ();
	}

	if (!test_backend_is (TEST_BACKEND_EPOLL) && (test_backend_is (TEST_BACKEND_URING) || parts_uring_available ())) {
		parts_backend = CERVER_EVENTS_BACKEND_URING;

		(void) printf ("\nio_uring\n");

		parts_tests_run ();
	}

	test_certificates_delete (&parts_certificates);

	(void) printf ("Done!\n");

}
