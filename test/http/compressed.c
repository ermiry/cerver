#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/content.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/compression.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "http.h"

// a body that cerver compresses in a connection that is kept: its response has the length of the compressed body,
// once, so its connection stays open for the next request; the ones that end with the close of their connection
// still say it

// the ports after the ones of the responses cache
#define COMPRESSED_PORT_BASE				((1 << 13) + (1 << 12) + (1 << 11) + (1 << 9) + (1 << 8))

#define COMPRESSED_THREADS					(1 << 2)
#define COMPRESSED_BODY_SIZE				(1 << 13)
#define COMPRESSED_RESPONSE_SIZE			(1 << 15)
#define COMPRESSED_REQUEST_SIZE				(1 << 9)
#define COMPRESSED_LISTEN_ATTEMPTS			(1 << 9)
#define COMPRESSED_LISTEN_INTERVAL			(1 << 12)
#define COMPRESSED_STATUS_OFFSET			9
#define COMPRESSED_TAG_SIZE					(1 << 7)

#define COMPRESSED_GZIP						"Accept-Encoding: gzip\r\n"
#define COMPRESSED_LENGTH					"\r\nContent-Length: "
#define COMPRESSED_CLOSE					"\r\nConnection: close\r\n"
#define COMPRESSED_KEEP						"\r\nConnection: keep-alive\r\n"
#define COMPRESSED_ENCODING					"\r\nContent-Encoding: gzip\r\n"
#define COMPRESSED_CHUNKED					"\r\nTransfer-Encoding: chunked\r\n"

#define COMPRESSED_HEADER_SIZE				(1 << 8)
#define COMPRESSED_BYTES_FORMAT				\
	"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %zu" COMPRESSED_CHUNKED "\r\n"
#define COMPRESSED_LAST_CHUNK				"\r\n0\r\n\r\n"

#define COMPRESSED_FILE						"./test/web/public/index.html"

typedef struct CompressedServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} CompressedServer;

typedef struct CompressedResponse {

	unsigned int status;
	char text[COMPRESSED_RESPONSE_SIZE];

	// the bytes of its header and the ones that came after it
	size_t header_size;
	size_t body_size;

	// how many lengths its header has, and the last one
	unsigned int lengths;
	size_t length;

	// its header says that its body comes in chunks
	bool chunked;

	// the connection ended before the bytes of its length
	bool ended;

} CompressedResponse;

static u16 compressed_port = COMPRESSED_PORT_BASE;

static char compressed_body[COMPRESSED_BODY_SIZE];

// the same body in one chunk and its last one
static char compressed_chunks[COMPRESSED_BODY_SIZE + COMPRESSED_TAG_SIZE];
static size_t compressed_chunks_size = 0;

#pragma region application

// the handler sets the length of its body
static void compressed_own (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_content_length_header (response, COMPRESSED_BODY_SIZE);
	(void) http_response_set_data_ref (response, compressed_body, COMPRESSED_BODY_SIZE);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// cerver sets it
static void compressed_helper (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_render_text (receive, HTTP_STATUS_OK, compressed_body, COMPRESSED_BODY_SIZE);

}

// a response without a body
static void compressed_empty (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_NO_CONTENT);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// a body without its length ends when its connection is closed
static void compressed_unframed (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_create_and_send (HTTP_STATUS_OK, compressed_body, COMPRESSED_BODY_SIZE, receive);

}

// a body that can be compressed, without its length
static void compressed_unknown (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_set_data_ref (response, compressed_body, COMPRESSED_BODY_SIZE);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// a body that its handler sends in chunks, with its own Transfer-Encoding
static void compressed_chunked (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_header (response, HTTP_HEADER_TRANSFER_ENCODING, "chunked");
	(void) http_response_set_data_ref (response, compressed_chunks, compressed_chunks_size);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// the same chunks, with both the Transfer-Encoding and the Content-Length of its handler
static void compressed_encoded (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_header (response, HTTP_HEADER_TRANSFER_ENCODING, "chunked");
	(void) http_response_add_content_length_header (response, compressed_chunks_size);
	(void) http_response_set_data_ref (response, compressed_chunks, compressed_chunks_size);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// the same one, whose header is the bytes that its handler wrote
static void compressed_bytes (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	char header[COMPRESSED_HEADER_SIZE] = { 0 };
	const int length = snprintf (header, sizeof (header), COMPRESSED_BYTES_FORMAT, compressed_chunks_size);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	http_response_set_header (response, strdup (header), (size_t) length);
	(void) http_response_set_data_ref (response, compressed_chunks, compressed_chunks_size);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// a stream, that cerver sends in chunks, with the Transfer-Encoding of its handler too
static void compressed_stream (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_header (response, HTTP_HEADER_TRANSFER_ENCODING, "chunked");
	(void) http_response_stream_begin (receive, response);
	(void) http_response_stream_write (receive, compressed_body, COMPRESSED_BODY_SIZE);
	(void) http_response_stream_end (receive);
	http_response_return (response);

}

// a file, that cerver sends after its header
static void compressed_file (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_send_file (receive, HTTP_STATUS_OK, COMPRESSED_FILE);

}

// the same file as a video, whole for a request without a range
static void compressed_video (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_handle_video (receive, COMPRESSED_FILE);

}

#pragma endregion

#pragma region server

static void *compressed_thread (void *server_ptr) {

	test_check_start (cerver_start (((CompressedServer *) server_ptr)->cerver));

	return NULL;

}

static int compressed_connect (const u16 port) {

	int fd = -1;
	for (unsigned int attempt = 0; (fd < 0) && (attempt < COMPRESSED_LISTEN_ATTEMPTS); attempt++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check_int_gt (fd, -1);

		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (address));
		address.sin_family = AF_INET;
		address.sin_port = htons (port);
		address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

		if (connect (fd, (struct sockaddr *) &address, sizeof (address))) {
			(void) close (fd);
			fd = -1;

			(void) usleep (COMPRESSED_LISTEN_INTERVAL);
		}
	}

	test_check_int_gt (fd, -1);

	// a response that never comes fails the read
	struct timeval timeout = { (time_t) (TEST_WAIT_SECONDS * test_time_scale ()), 0 };
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)), 0, NULL);

	return fd;

}

// the encoding is a default header of all its responses, NULL for none
static void compressed_server_start_with (
	CompressedServer *server, const CerverHandlerType type, const char *encoding
) {

	server->port = compressed_port++;
	server->cerver = cerver_create_web ("test-compressed", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, COMPRESSED_THREADS);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_keep_alive (http_cerver, true);

	if (encoding) {
		test_check_unsigned_eq (
			http_cerver_add_responses_header (http_cerver, HTTP_HEADER_TRANSFER_ENCODING, encoding), 0, NULL
		);
	}

	HttpGroup *group = http_cerver_group_create (http_cerver, "compressed");
	http_group_set_compression (group, true);

	test_check_ptr (http_group_get (group, "own", compressed_own));
	test_check_ptr (http_group_get (group, "helper", compressed_helper));
	test_check_ptr (http_group_get (group, "empty", compressed_empty));
	test_check_ptr (http_group_get (group, "unframed", compressed_unframed));
	test_check_ptr (http_group_get (group, "unknown", compressed_unknown));
	test_check_ptr (http_group_get (group, "chunked", compressed_chunked));
	test_check_ptr (http_group_get (group, "encoded", compressed_encoded));
	test_check_ptr (http_group_get (group, "bytes", compressed_bytes));
	test_check_ptr (http_group_get (group, "stream", compressed_stream));
	test_check_ptr (http_group_get (group, "file", compressed_file));
	test_check_ptr (http_group_get (group, "video", compressed_video));

	HttpEndpoint *tagged = http_group_get (group, "tagged", compressed_own);
	test_check_ptr (tagged);
	http_endpoint_set_etag (tagged, true);

	// the same body without the compression
	HttpGroup *plain = http_cerver_group_create (http_cerver, "plain");
	test_check_ptr (http_group_get (plain, "own", compressed_own));

	test_check_int_eq (pthread_create (&server->thread, NULL, compressed_thread, server), 0, NULL);
	(void) close (compressed_connect (server->port));

}

static void compressed_server_start (CompressedServer *server, const CerverHandlerType type) {

	compressed_server_start_with (server, type, NULL);

}

static void compressed_server_stop (CompressedServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region client

// reads a response byte by byte: the bytes of its length, none for a HEAD or a status without a body, or all of
// them until its connection is closed when it has no length
static void compressed_read (const int fd, const bool head, CompressedResponse *response) {

	size_t size = 0;
	size_t expected = sizeof (response->text) - 1;

	(void) memset (response, 0, sizeof (CompressedResponse));

	while ((size < expected) && (recv (fd, response->text + size, sizeof (char), 0) > 0)) {
		size += 1;

		const char *end = response->header_size ? NULL : strstr (response->text, "\r\n\r\n");
		if (end) {
			response->header_size = (size_t) (end - response->text) + strlen ("\r\n\r\n");
			response->status = (unsigned int) atoi (response->text + COMPRESSED_STATUS_OFFSET);

			for (const char *line = strstr (response->text, COMPRESSED_LENGTH); line; line = strstr (line + 1, COMPRESSED_LENGTH)) {
				response->lengths += 1;
				response->length = (size_t) atoi (line + strlen (COMPRESSED_LENGTH));
			}

			const bool without_body = head
				|| (response->status == HTTP_STATUS_NO_CONTENT) || (response->status == HTTP_STATUS_NOT_MODIFIED);

			response->chunked = strstr (response->text, COMPRESSED_CHUNKED) != NULL;

			if (without_body) expected = size;
			else if (response->lengths) expected = size + response->length;
		}

		// the last chunk ends a body without a length
		else if (
			response->chunked && !response->lengths && (size >= strlen (COMPRESSED_LAST_CHUNK))
			&& !memcmp (response->text + size - strlen (COMPRESSED_LAST_CHUNK), COMPRESSED_LAST_CHUNK, strlen (COMPRESSED_LAST_CHUNK))
		) {
			expected = size;
		}
	}

	response->body_size = response->header_size ? (size - response->header_size) : 0;
	response->ended = (size < expected);

}

static void compressed_exchange (
	const int fd, const char *method, const char *path, const char *version, const char *more,
	CompressedResponse *response
) {

	char request[COMPRESSED_REQUEST_SIZE];

	const size_t length = (size_t) snprintf (
		request, sizeof (request), "%s /%s HTTP/%s\r\nHost: localhost\r\n%s\r\n", method, path, version, more ? more : ""
	);

	test_check_true (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length);

	compressed_read (fd, !strcmp (method, "HEAD"), response);

}

static bool compressed_has (const CompressedResponse *response, const char *line) {

	const char *found = strstr (response->text, line);

	return found && ((size_t) (found - response->text) < response->header_size);

}

// the connection is open: it answers another request, without the compression
static void compressed_check_kept (const int fd) {

	CompressedResponse response;

	compressed_exchange (fd, "GET", "plain/own", "1.1", NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, "the next request of the connection");
	test_check_unsigned_eq (response.body_size, COMPRESSED_BODY_SIZE, NULL);
	test_check_false (compressed_has (&response, COMPRESSED_ENCODING));

}

// the connection was closed: nothing else comes from it
static void compressed_check_closed (const int fd) {

	char byte = 0;

	test_check_true (recv (fd, &byte, sizeof (byte), 0) == 0);

}

// a response with a compressed body: one length, the one of the bytes that came, less than the ones of the handler
static void compressed_check_body (const CompressedResponse *response) {

	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_true (compressed_has (response, COMPRESSED_ENCODING));
	test_check_unsigned_eq (response->lengths, 1, "one Content-Length");
	test_check_unsigned_eq (response->length, response->body_size, "the length of the compressed body");
	test_check_true (response->length > 0);
	test_check_true (response->length < COMPRESSED_BODY_SIZE);
	test_check_false (response->ended);

}

#pragma endregion

#pragma region tests

static void compressed_test_kept (const CerverHandlerType type) {

	static const char *paths[] = { "compressed/own", "compressed/helper", "compressed/tagged" };

	CompressedServer server;
	CompressedResponse response;

	compressed_server_start (&server, type);

	const int fd = compressed_connect (server.port);

	// the body that cerver compressed does not close its connection
	for (unsigned int idx = 0; idx < (sizeof (paths) / sizeof (paths[0])); idx++) {
		compressed_exchange (fd, "GET", paths[idx], "1.1", COMPRESSED_GZIP, &response);
		compressed_check_body (&response);
		test_check_false (compressed_has (&response, COMPRESSED_CLOSE));

		compressed_check_kept (fd);
	}

	// neither does the one of a request that does not accept it
	compressed_exchange (fd, "GET", "compressed/own", "1.1", NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_false (compressed_has (&response, COMPRESSED_ENCODING));
	test_check_unsigned_eq (response.lengths, 1, NULL);
	test_check_unsigned_eq (response.body_size, COMPRESSED_BODY_SIZE, NULL);
	test_check_false (compressed_has (&response, COMPRESSED_CLOSE));

	// the responses without a body: a HEAD, a 204 and a 304
	compressed_exchange (fd, "HEAD", "compressed/own", "1.1", COMPRESSED_GZIP, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_true (response.lengths <= 1);
	test_check_false (compressed_has (&response, COMPRESSED_CLOSE));
	compressed_check_kept (fd);

	compressed_exchange (fd, "GET", "compressed/empty", "1.1", COMPRESSED_GZIP, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_NO_CONTENT, NULL);
	test_check_unsigned_eq (response.lengths, 0, NULL);
	test_check_false (compressed_has (&response, COMPRESSED_ENCODING));
	test_check_false (compressed_has (&response, COMPRESSED_CLOSE));
	compressed_check_kept (fd);

	compressed_exchange (fd, "GET", "compressed/tagged", "1.1", COMPRESSED_GZIP, &response);
	compressed_check_body (&response);

	char tag[COMPRESSED_TAG_SIZE] = { 0 };
	char conditional[COMPRESSED_REQUEST_SIZE / 2];
	const char *found = strstr (response.text, "\r\nETag: ");
	test_check_ptr (found);
	(void) sscanf (found + strlen ("\r\nETag: "), "%127[^\r]", tag);
	(void) snprintf (conditional, sizeof (conditional), COMPRESSED_GZIP "If-None-Match: %s\r\n", tag);

	compressed_exchange (fd, "GET", "compressed/tagged", "1.1", conditional, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_NOT_MODIFIED, NULL);
	test_check_unsigned_eq (response.body_size, 0, NULL);
	test_check_false (compressed_has (&response, COMPRESSED_CLOSE));
	compressed_check_kept (fd);

	(void) close (fd);

	compressed_server_stop (&server);

}

static void compressed_test_closed (const CerverHandlerType type) {

	CompressedServer server;
	CompressedResponse response;

	compressed_server_start (&server, type);

	// a body without a length still ends with the close of its connection, and its response says it
	int fd = compressed_connect (server.port);

	static const char *unframed[] = { "compressed/unframed", "compressed/unknown" };

	for (unsigned int idx = 0; idx < (sizeof (unframed) / sizeof (unframed[0])); idx++) {
		compressed_exchange (fd, "GET", unframed[idx], "1.1", NULL, &response);
		test_check_unsigned_eq (response.status, HTTP_STATUS_OK, unframed[idx]);
		test_check_unsigned_eq (response.lengths, 0, unframed[idx]);
		test_check_false (compressed_has (&response, COMPRESSED_ENCODING));
		test_check_true (compressed_has (&response, COMPRESSED_CLOSE));
		test_check_unsigned_eq (response.body_size, COMPRESSED_BODY_SIZE, unframed[idx]);
		compressed_check_closed (fd);

		(void) close (fd);

		fd = compressed_connect (server.port);
	}

	// the one that cerver compresses gets the length that it did not have, and keeps its connection
	compressed_exchange (fd, "GET", "compressed/unknown", "1.1", COMPRESSED_GZIP, &response);
	compressed_check_body (&response);
	test_check_false (compressed_has (&response, COMPRESSED_CLOSE));
	compressed_check_kept (fd);

	// the body that its handler sends in chunks is not compressed: a response never has a Transfer-Encoding and a
	// length. Cerver does not look at the chunks of a handler, so its connection is closed after them
	compressed_exchange (fd, "GET", "compressed/chunked", "1.1", COMPRESSED_GZIP, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_true (response.chunked);
	test_check_unsigned_eq (response.lengths, 0, "no Content-Length with a Transfer-Encoding");
	test_check_false (compressed_has (&response, COMPRESSED_ENCODING));
	test_check_unsigned_eq (response.body_size, compressed_chunks_size, NULL);
	test_check_true (!memcmp (response.text + response.header_size, compressed_chunks, compressed_chunks_size));
	test_check_true (compressed_has (&response, COMPRESSED_CLOSE));
	compressed_check_closed (fd);

	(void) close (fd);

	// the request that asks for the close of its connection gets it, with its compressed body
	fd = compressed_connect (server.port);

	compressed_exchange (fd, "GET", "compressed/own", "1.1", COMPRESSED_GZIP "Connection: close\r\n", &response);
	compressed_check_body (&response);
	test_check_true (compressed_has (&response, COMPRESSED_CLOSE));
	compressed_check_closed (fd);

	(void) close (fd);

	// a client of HTTP/1.0 does not keep its connection
	fd = compressed_connect (server.port);

	compressed_exchange (fd, "GET", "compressed/own", "1.0", COMPRESSED_GZIP, &response);
	compressed_check_body (&response);
	test_check_true (compressed_has (&response, COMPRESSED_CLOSE));
	compressed_check_closed (fd);

	(void) close (fd);

	// unless it asks for it: the response says that it is kept
	fd = compressed_connect (server.port);

	compressed_exchange (fd, "GET", "compressed/own", "1.0", COMPRESSED_GZIP "Connection: keep-alive\r\n", &response);
	compressed_check_body (&response);
	test_check_true (compressed_has (&response, COMPRESSED_KEEP));
	compressed_check_kept (fd);

	(void) close (fd);

	compressed_server_stop (&server);

}

// a handler that sets a Transfer-Encoding and a Content-Length: only one of them is sent, the one that its client reads
static void compressed_test_encoded (const CerverHandlerType type) {

	CompressedServer server;
	compressed_server_start (&server, type);

	CompressedResponse response;

	static const char *paths[] = { "compressed/encoded", "compressed/bytes" };

	for (unsigned int idx = 0; idx < (sizeof (paths) / sizeof (paths[0])); idx++) {
		// HTTP/1.1 reads the chunks of the handler, and cerver does not know if they have their end
		int fd = compressed_connect (server.port);

		compressed_exchange (fd, "GET", paths[idx], "1.1", COMPRESSED_GZIP, &response);
		test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
		test_check_true (response.chunked);
		test_check_unsigned_eq (response.lengths, 0, "a Content-Length with a Transfer-Encoding");
		test_check_false (compressed_has (&response, COMPRESSED_ENCODING));
		test_check_unsigned_eq (response.body_size, compressed_chunks_size, NULL);
		test_check_true (!memcmp (response.text + response.header_size, compressed_chunks, compressed_chunks_size));
		test_check_true (compressed_has (&response, COMPRESSED_CLOSE));
		compressed_check_closed (fd);

		(void) close (fd);

		// HTTP/1.0 does not have a Transfer-Encoding: the length is the one that it reads
		fd = compressed_connect (server.port);

		compressed_exchange (fd, "GET", paths[idx], "1.0", "Connection: keep-alive\r\n", &response);
		test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
		test_check_false (response.chunked);
		test_check_unsigned_eq (response.lengths, 1, "the length of a client of HTTP/1.0");
		test_check_unsigned_eq (response.body_size, compressed_chunks_size, NULL);
		test_check_true (compressed_has (&response, COMPRESSED_KEEP));
		compressed_check_kept (fd);

		// without its encoding cerver can compress the body, and the one of the handler does not come back with it
		if (http_compression_available ()) {
			compressed_exchange (fd, "GET", paths[idx], "1.0", COMPRESSED_GZIP "Connection: keep-alive\r\n", &response);
			compressed_check_body (&response);
			test_check_false (response.chunked);
			compressed_check_kept (fd);
		}

		(void) close (fd);
	}

	// the head is the one of the GET, and it ends with its header
	int fd = compressed_connect (server.port);

	compressed_exchange (fd, "HEAD", "compressed/encoded", "1.1", NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_true (response.chunked);
	test_check_unsigned_eq (response.lengths, 0, NULL);
	compressed_check_kept (fd);

	// the chunks of a stream are the ones of cerver: its encoding is sent once, and its connection is kept
	compressed_exchange (fd, "HEAD", "compressed/stream", "1.1", NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	const char *encoding = strstr (response.text, COMPRESSED_CHUNKED);
	test_check_ptr (encoding);
	test_check (!strstr (encoding + 1, COMPRESSED_CHUNKED), "the encoding of a stream was sent twice");
	compressed_check_kept (fd);

	compressed_exchange (fd, "GET", "compressed/stream", "1.1", NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_true (response.chunked);
	test_check_unsigned_eq (response.lengths, 0, NULL);
	test_check_true (response.body_size > COMPRESSED_BODY_SIZE);
	compressed_check_kept (fd);

	(void) close (fd);

	compressed_server_stop (&server);

}

// the bytes of a file are not in chunks, whatever the default headers of its cerver say: it is sent with its length only,
// a HEAD gets the same header, and its connection is kept
static void compressed_test_file (const CerverHandlerType type) {

	struct stat status;
	test_check_int_eq (stat (COMPRESSED_FILE, &status), 0, NULL);

	CompressedServer server;
	compressed_server_start_with (&server, type, "chunked");

	static const char *paths[] = { "compressed/file", "compressed/video" };
	static const char *versions[] = { "1.1", "1.0" };
	static const char *methods[] = { "GET", "HEAD", "GET" };

	for (unsigned int path = 0; path < (sizeof (paths) / sizeof (paths[0])); path++) {
		for (unsigned int version = 0; version < (sizeof (versions) / sizeof (versions[0])); version++) {
			const int fd = compressed_connect (server.port);

			for (unsigned int method = 0; method < (sizeof (methods) / sizeof (methods[0])); method++) {
				CompressedResponse response;
				compressed_exchange (
					fd, methods[method], paths[path], versions[version], "Connection: keep-alive\r\n", &response
				);

				test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
				test_check_false (response.chunked);
				test_check_unsigned_eq (response.lengths, 1, "one Content-Length");
				test_check_unsigned_eq (response.length, (size_t) status.st_size, NULL);
				test_check_unsigned_eq (
					response.body_size, strcmp (methods[method], "HEAD") ? response.length : 0, NULL
				);
				test_check_false (response.ended);
			}

			(void) close (fd);
		}
	}

	compressed_server_stop (&server);

}

static void compressed_test_file_events (void) { compressed_test_file (CERVER_HANDLER_TYPE_EVENTS); }

static void compressed_test_file_threads (void) { compressed_test_file (CERVER_HANDLER_TYPE_THREADS); }

static void compressed_test_encoded_events (void) { compressed_test_encoded (CERVER_HANDLER_TYPE_EVENTS); }

static void compressed_test_encoded_threads (void) { compressed_test_encoded (CERVER_HANDLER_TYPE_THREADS); }

static void compressed_test_kept_events (void) { compressed_test_kept (CERVER_HANDLER_TYPE_EVENTS); }

static void compressed_test_kept_threads (void) { compressed_test_kept (CERVER_HANDLER_TYPE_THREADS); }

static void compressed_test_closed_events (void) { compressed_test_closed (CERVER_HANDLER_TYPE_EVENTS); }

static void compressed_test_closed_threads (void) { compressed_test_closed (CERVER_HANDLER_TYPE_THREADS); }

#pragma endregion

void http_tests_compressed (void) {

	(void) printf ("Testing HTTP compressed responses in kept connections...\n");

	(void) memset (compressed_body, 'a', sizeof (compressed_body));

	compressed_chunks_size = (size_t) snprintf (compressed_chunks, sizeof (compressed_chunks), "%x\r\n", (unsigned int) COMPRESSED_BODY_SIZE);
	(void) memset (compressed_chunks + compressed_chunks_size, 'a', COMPRESSED_BODY_SIZE);
	compressed_chunks_size += COMPRESSED_BODY_SIZE;
	compressed_chunks_size += (size_t) snprintf (
		compressed_chunks + compressed_chunks_size, sizeof (compressed_chunks) - compressed_chunks_size, COMPRESSED_LAST_CHUNK
	);

	// without zlib nothing is compressed
	if (http_compression_available ()) {
		test_run (compressed_test_kept_events);
		test_run (compressed_test_kept_threads);
		test_run (compressed_test_closed_events);
		test_run (compressed_test_closed_threads);
	}

	test_run (compressed_test_encoded_events);
	test_run (compressed_test_encoded_threads);
	test_run (compressed_test_file_events);
	test_run (compressed_test_file_threads);

	(void) printf ("Done!\n");

}
