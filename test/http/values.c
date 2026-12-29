#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <dirent.h>

#include <malloc.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/collections/arena.h>
#include <cerver/collections/dlist.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pairs.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/requests/content.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "http.h"

// the values of a query and of a form: a request can have as many pairs as http_pairs_set_max () says and not one
// more; and an arena that is reset keeps up to a mebibyte of its chunks

// the ports after the ones of the requests that are handled again
#define VALUES_PORT_BASE					((1 << 13) + (1 << 12) + (1 << 11) + (1 << 9) + (1 << 8) + (1 << 7))

#define VALUES_THREADS						(1 << 2)
#define VALUES_LISTEN_ATTEMPTS				(1 << 9)
#define VALUES_LISTEN_INTERVAL				(1 << 12)
#define VALUES_STATUS_OFFSET				9
#define VALUES_RESPONSE_SIZE				(1 << 12)
#define VALUES_PAIR_SIZE					(1 << 4)
#define VALUES_HEAD_SIZE					(1 << 9)
// the params that the header of a part can have, and the size of a request with a part
#define VALUES_PARAMS_MAX					(1 << 4)
#define VALUES_PARTS_SIZE					(1 << 13)
// the time that the files of a request that ended take to be removed, and how many times it is waited for them
#define VALUES_UPLOADS_PAUSE				(1 << 18)
#define VALUES_UPLOADS_ATTEMPTS				(1 << 4)

// a limit that fits in the target of a request
#define VALUES_QUERY_MAX					(1 << 6)
// pieces without a pair, many more than the pairs that a request can have
#define VALUES_EMPTY_PIECES					(HTTP_PAIRS_DEFAULT_MAX << 4)

// the queries of random bytes, and a limit that some of them pass
#define VALUES_FUZZ_ROUNDS					(1 << 16)
#define VALUES_FUZZ_SIZE					(1 << 6)
#define VALUES_FUZZ_MAX						(1 << 3)
#define VALUES_FUZZ_SEED					20261228u

// what an arena takes, and what it can keep of it
#define VALUES_ARENA_SIZE					((size_t) 1 << 24)
#define VALUES_ARENA_PIECE					(1 << 8)
#define VALUES_ARENA_KEPT					((size_t) 1 << 21)

typedef struct ValuesServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} ValuesServer;

static u16 values_port = VALUES_PORT_BASE;

// how many times the handler ran
static unsigned int values_runs = 0;

// the folder of the files of the uploads, and how many entries it has
static char values_uploads[VALUES_HEAD_SIZE] = { 0 };

static unsigned int values_uploads_walk (const char *path) {

	unsigned int count = 0;

	DIR *folder = opendir (path);
	if (folder) {
		for (struct dirent *entry = readdir (folder); entry; entry = readdir (folder)) {
			if (strcmp (entry->d_name, ".") && strcmp (entry->d_name, "..")) {
				char inner[VALUES_HEAD_SIZE * 2];
				(void) snprintf (inner, sizeof (inner), "%s/%s", path, entry->d_name);

				count += 1 + values_uploads_walk (inner);
			}
		}

		(void) closedir (folder);
	}

	return count;

}

static unsigned int values_uploads_count (void) { return values_uploads_walk (values_uploads); }

// whether the cerver of the test deletes the files of its requests when they are done
static bool values_delete = false;

// what the last handler found in the folder
static unsigned int values_uploads_seen = 0;

// removes the folder and what it has, when the tests end
static void values_uploads_remove (const char *path) {

	DIR *folder = opendir (path);
	if (folder) {
		for (struct dirent *entry = readdir (folder); entry; entry = readdir (folder)) {
			if (strcmp (entry->d_name, ".") && strcmp (entry->d_name, "..")) {
				char inner[VALUES_HEAD_SIZE * 2];
				(void) snprintf (inner, sizeof (inner), "%s/%s", path, entry->d_name);

				values_uploads_remove (inner);
			}
		}

		(void) closedir (folder);
		(void) rmdir (path);
	}

	else (void) unlink (path);

}

#pragma region text

// count pairs with the keys k0, k1, ... and their numbers as values, and a last piece when it is asked for
static char *values_text (const size_t count, const char *last, size_t *length) {

	char *text = (char *) calloc ((count * VALUES_PAIR_SIZE) + (last ? strlen (last) : 0) + 1, sizeof (char));
	test_check_ptr (text);

	size_t used = 0;
	for (size_t idx = 0; idx < count; idx++) {
		used += (size_t) snprintf (text + used, VALUES_PAIR_SIZE, "%sk%zu=%zu", idx ? "&" : "", idx, idx);
	}

	if (last) used += (size_t) sprintf (text + used, "%s", last);

	if (length) *length = used;

	return text;

}

#pragma endregion

#pragma region unit

static size_t values_list_size (const char *text) {

	DoubleList *pairs = http_parse_query_into_pairs (text, text + strlen (text));

	const size_t size = pairs ? dlist_size (pairs) : SIZE_MAX;

	dlist_delete (pairs);

	return size;

}

// the list of a query: the limit, one more, the pieces that are not pairs, and a limit that is changed
static void values_test_list (void) {

	test_check_unsigned_eq (http_pairs_get_max (), HTTP_PAIRS_DEFAULT_MAX, NULL);

	char *exact = values_text (HTTP_PAIRS_DEFAULT_MAX, NULL, NULL);
	char *more = values_text (HTTP_PAIRS_DEFAULT_MAX + 1, NULL, NULL);
	char *piece = values_text (HTTP_PAIRS_DEFAULT_MAX, "&last", NULL);

	test_check_true (values_list_size (exact) == HTTP_PAIRS_DEFAULT_MAX);
	test_check_true (values_list_size (more) == SIZE_MAX);

	// a piece without a '=' is not a pair
	test_check_true (values_list_size (piece) == HTTP_PAIRS_DEFAULT_MAX);

	// a query without pairs has an empty list, that is not the NULL of one that was refused
	test_check_true (values_list_size ("") == 0);
	test_check_true (values_list_size ("only") == 0);

	char *empty = (char *) calloc (VALUES_EMPTY_PIECES + 1, sizeof (char));
	test_check_ptr (empty);
	(void) memset (empty, '&', VALUES_EMPTY_PIECES);
	test_check_true (values_list_size (empty) == 0);

	http_pairs_set_max (VALUES_QUERY_MAX);
	test_check_unsigned_eq (http_pairs_get_max (), VALUES_QUERY_MAX, NULL);
	test_check_true (values_list_size (exact) == SIZE_MAX);
	test_check_true (values_list_size ("a=1&b=2") == 2);

	http_pairs_set_max (0);
	test_check_true (values_list_size (more) == HTTP_PAIRS_DEFAULT_MAX + 1);

	http_pairs_set_max (HTTP_PAIRS_DEFAULT_MAX);

	free (empty);
	free (piece);
	free (more);
	free (exact);

}

// what a query of random bytes of the ones that split it must give: the pieces with a '=', counted here by hand
static size_t values_fuzz_pairs (const char *text, const size_t length) {

	size_t pairs = 0;
	bool found = false;

	for (size_t idx = 0; idx <= length; idx++) {
		if ((idx == length) || (text[idx] == '&')) {
			if (found) pairs += 1;

			found = false;
		}

		else if (text[idx] == '=') found = true;
	}

	return pairs;

}

// many short queries made of the bytes that split them: the list has the pairs that were counted by hand, or it is
// refused when they are more than the limit, and never anything else
static void values_test_fuzz (void) {

	static const char alphabet[] = { '&', '&', '=', '=', 'a', 'b', '%', '+' };

	char text[VALUES_FUZZ_SIZE + 1];

	unsigned int state = VALUES_FUZZ_SEED;

	http_pairs_set_max (VALUES_FUZZ_MAX);

	for (unsigned int round = 0; round < VALUES_FUZZ_ROUNDS; round++) {
		state = (state * 1103515245u) + 12345u;
		const size_t length = (state >> 16) % (VALUES_FUZZ_SIZE + 1);

		for (size_t idx = 0; idx < length; idx++) {
			state = (state * 1103515245u) + 12345u;
			text[idx] = alphabet[(state >> 16) % sizeof (alphabet)];
		}

		text[length] = '\0';

		const size_t expected = values_fuzz_pairs (text, length);
		const size_t size = values_list_size (text);

		if (expected > VALUES_FUZZ_MAX) test_check_true (size == SIZE_MAX);
		else test_check_true (size == expected);
	}

	http_pairs_set_max (HTTP_PAIRS_DEFAULT_MAX);

}

static size_t values_allocated (void) {

	const struct mallinfo2 info = mallinfo2 ();

	return info.uordblks + info.hblkhd;

}

// an arena that is reset keeps up to a mebibyte of its chunks, and it still works after that
static void values_test_arena (void) {

	Arena *arena = arena_create (0);
	test_check_ptr (arena);

	const size_t before = values_allocated ();

	// an allocator that does not count (the one of a sanitizer) only runs the arena
	const bool counts = before > 0;

	for (unsigned int round = 0; round < 3; round++) {
		for (size_t taken = 0; taken < VALUES_ARENA_SIZE; taken += VALUES_ARENA_PIECE) {
			test_check_ptr (arena_alloc (arena, VALUES_ARENA_PIECE));
		}

		if (counts) test_check_true (values_allocated () >= (before + VALUES_ARENA_SIZE));

		arena_reset (arena);

		// what it keeps is far from what it took
		if (counts) test_check_true (values_allocated () < (before + VALUES_ARENA_KEPT));
	}

	// the requests that take little keep their chunks: nothing is released, and nothing is taken again
	for (size_t taken = 0; taken < (VALUES_ARENA_KEPT / 4); taken += VALUES_ARENA_PIECE) {
		test_check_ptr (arena_alloc (arena, VALUES_ARENA_PIECE));
	}

	arena_reset (arena);

	const size_t kept = values_allocated ();

	for (unsigned int round = 0; round < (1 << 4); round++) {
		for (size_t taken = 0; taken < (VALUES_ARENA_KEPT / 4); taken += VALUES_ARENA_PIECE) {
			test_check_ptr (arena_alloc (arena, VALUES_ARENA_PIECE));
		}

		arena_reset (arena);

		if (counts) test_check_true (values_allocated () == kept);
	}

	arena_delete (arena);

}

#pragma endregion

#pragma region server

// answers with how many values it found of the first and of the last key of its query and of its body
static void values_handler (const HttpReceive *receive, const HttpRequest *request) {

	char body[VALUES_HEAD_SIZE];

	test_counter_add (&values_runs);

	// the files of its request are in their folder while it runs
	if (values_uploads[0]) __atomic_store_n (&values_uploads_seen, values_uploads_count (), __ATOMIC_SEQ_CST);

	const String *last = http_request_query_params_get_value (request, "last");
	const String *query_first = http_request_query_params_get_value (request, "k0");
	const String *query_last = last ? http_request_query_params_get_value (request, last->str) : NULL;
	const String *body_first = http_request_body_get_value (request, "k0");
	const String *body_last = last ? http_request_body_get_value (request, last->str) : NULL;

	const int length = snprintf (
		body, sizeof (body), "query=%s,%s;body=%s,%s;",
		query_first ? query_first->str : "-", query_last ? query_last->str : "-",
		body_first ? body_first->str : "-", body_last ? body_last->str : "-"
	);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_content_length_header (response, (size_t) length);
	(void) http_response_set_data_ref (response, body, (size_t) length);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// answers the request, so its handler never runs
static HttpMiddlewareResult values_refuse_before (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_send (bad_auth_error, receive);

	return HTTP_MIDDLEWARE_RESULT_STOP;

}

// answers the request too, and its files are the ones that it wanted
static HttpMiddlewareResult values_take_before (const HttpReceive *receive, const HttpRequest *request) {

	http_request_multi_part_keep_files ((HttpRequest *) request);

	(void) http_response_send (oki_doki, receive);

	return HTTP_MIDDLEWARE_RESULT_STOP;

}

// asks for the files of the request, and lets it continue to its handler
static HttpMiddlewareResult values_keep_before (const HttpReceive *receive, const HttpRequest *request) {

	(void) receive;

	http_request_multi_part_keep_files ((HttpRequest *) request);

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

// lets the request continue to its handler
static HttpMiddlewareResult values_pass_before (const HttpReceive *receive, const HttpRequest *request) {

	(void) receive;
	(void) request;

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

static void *values_thread (void *server_ptr) {

	test_check_start (cerver_start (((ValuesServer *) server_ptr)->cerver));

	return NULL;

}

static int values_connect (const u16 port) {

	int fd = -1;
	for (unsigned int attempt = 0; (fd < 0) && (attempt < VALUES_LISTEN_ATTEMPTS); attempt++) {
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

			(void) usleep (VALUES_LISTEN_INTERVAL);
		}
	}

	test_check_int_gt (fd, -1);

	struct timeval timeout = { (time_t) (TEST_WAIT_SECONDS * test_time_scale ()), 0 };
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)), 0, NULL);

	return fd;

}

static void values_server_start (ValuesServer *server, const CerverHandlerType type) {

	__atomic_store_n (&values_runs, 0, __ATOMIC_SEQ_CST);

	server->port = values_port++;
	server->cerver = cerver_create_web ("test-values", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, VALUES_THREADS);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_keep_alive (http_cerver, true);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	test_check_ptr (http_group_get (root, "values", values_handler));
	test_check_ptr (http_group_post (root, "values", values_handler));

	// its files are saved in a folder of the test
	if (!values_uploads[0]) {
		(void) snprintf (values_uploads, sizeof (values_uploads), "/tmp/cerver-values-XXXXXX");
		test_check_ptr (mkdtemp (values_uploads));
	}

	http_cerver_set_uploads_path (http_cerver, values_uploads);
	http_cerver_set_uploads_delete_when_done (http_cerver, values_delete);

	// the one that takes the parts of a form
	HttpEndpoint *multipart = http_group_post (root, "upload", values_handler);
	test_check_ptr (multipart);
	http_endpoint_set_modifier (multipart, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpEndpoint *parts = http_group_post (root, "parts", values_handler);
	test_check_ptr (parts);
	http_endpoint_set_body_streaming (parts, true);

	// the ones whose requests pass through a middleware before their handler: it refuses them, takes them, asks for
	// their files or only lets them go
	HttpEndpoint *refused = http_group_post (root, "refused", values_handler);
	test_check_ptr (refused);
	http_endpoint_set_modifier (refused, HTTP_ROUTE_MODIFIER_MULTI_PART);
	test_check_unsigned_eq (http_endpoint_add_before (refused, values_refuse_before), 0, NULL);

	HttpEndpoint *taken = http_group_post (root, "taken", values_handler);
	test_check_ptr (taken);
	http_endpoint_set_modifier (taken, HTTP_ROUTE_MODIFIER_MULTI_PART);
	test_check_unsigned_eq (http_endpoint_add_before (taken, values_take_before), 0, NULL);

	HttpEndpoint *kept = http_group_post (root, "kept", values_handler);
	test_check_ptr (kept);
	http_endpoint_set_modifier (kept, HTTP_ROUTE_MODIFIER_MULTI_PART);
	test_check_unsigned_eq (http_endpoint_add_before (kept, values_keep_before), 0, NULL);

	HttpEndpoint *passed = http_group_post (root, "passed", values_handler);
	test_check_ptr (passed);
	http_endpoint_set_modifier (passed, HTTP_ROUTE_MODIFIER_MULTI_PART);
	test_check_unsigned_eq (http_endpoint_add_before (passed, values_pass_before), 0, NULL);

	test_check_int_eq (pthread_create (&server->thread, NULL, values_thread, server), 0, NULL);
	(void) close (values_connect (server->port));

}

static void values_server_stop (ValuesServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region client

// a request with a query and a form, and its whole response in text; its status, 0 without one
static unsigned int values_exchange (
	const int fd, const char *query, const char *form, const size_t form_length, char *text
) {

	const size_t size = VALUES_HEAD_SIZE + strlen (query);
	char *request = (char *) calloc (size, sizeof (char));
	test_check_ptr (request);

	const size_t length = (size_t) snprintf (
		request, size,
		"%s /values?%s HTTP/1.1\r\nHost: localhost\r\n%sContent-Length: %zu\r\n\r\n",
		form ? "POST" : "GET", query,
		form ? "Content-Type: application/x-www-form-urlencoded\r\n" : "", form_length
	);

	test_check_true (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length);
	if (form_length) test_check_true (send (fd, form, form_length, MSG_NOSIGNAL) == (ssize_t) form_length);

	free (request);

	(void) memset (text, 0, VALUES_RESPONSE_SIZE);

	size_t received = 0;
	size_t expected = VALUES_RESPONSE_SIZE - 1;
	const char *body = NULL;

	while ((received < expected) && (recv (fd, text + received, sizeof (char), 0) > 0)) {
		received += 1;

		const char *end = body ? NULL : strstr (text, "\r\n\r\n");
		if (end) {
			const char *declared = strstr (text, "Content-Length: ");

			body = end + strlen ("\r\n\r\n");
			expected = received + (declared ? (size_t) atoi (declared + strlen ("Content-Length: ")) : 0);
		}
	}

	return (body && (received == expected)) ? (unsigned int) atoi (text + VALUES_STATUS_OFFSET) : 0;

}

// the request is refused before its handler, its response says that its connection is closed, and it is
static void values_check_refused (const ValuesServer *server, const char *query, const char *form, const size_t form_length) {

	char text[VALUES_RESPONSE_SIZE];
	char byte = 0;

	const unsigned int before = __atomic_load_n (&values_runs, __ATOMIC_SEQ_CST);

	const int fd = values_connect (server->port);

	test_check_unsigned_eq (values_exchange (fd, query, form, form_length, text), HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_ptr (strstr (text, "\r\nConnection: close\r\n"));
	test_check_true (recv (fd, &byte, sizeof (byte), 0) == 0);

	(void) close (fd);

	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), before, "its handler did not run");

}

// sends the text and returns how many responses came before the end of the connection, with the status of the first
static unsigned int values_responses (const ValuesServer *server, const char *request, unsigned int *status, bool *closes) {

	char text[VALUES_RESPONSE_SIZE] = { 0 };

	const int fd = values_connect (server->port);

	const size_t length = strlen (request);
	test_check_true (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length);

	size_t received = 0;
	ssize_t part = 0;
	while (
		(received < (sizeof (text) - 1))
		&& ((part = recv (fd, text + received, sizeof (text) - 1 - received, 0)) > 0)
	) received += (size_t) part;

	// the connection ended, it did not only stay without bytes
	test_check_true (part == 0);

	(void) close (fd);

	unsigned int responses = 0;
	for (const char *found = strstr (text, "HTTP/1.1 "); found; found = strstr (found + 1, "HTTP/1.1 ")) responses += 1;

	*status = responses ? (unsigned int) atoi (text + VALUES_STATUS_OFFSET) : 0;
	*closes = strstr (text, "\r\nConnection: close\r\n") != NULL;

	return responses;

}

// a request that is refused with another one behind it in the same bytes: only the first one is answered
static void values_check_pipelined (const ValuesServer *server, const char *query_more) {

	unsigned int status = 0;
	bool closes = false;

	const size_t size = (VALUES_HEAD_SIZE * 2) + strlen (query_more);
	char *request = (char *) calloc (size, sizeof (char));
	test_check_ptr (request);

	(void) snprintf (
		request, size,
		"GET /values?%s HTTP/1.1\r\nHost: localhost\r\n\r\n"
		"GET /values?last=k0&k0=a HTTP/1.1\r\nHost: localhost\r\n\r\n",
		query_more
	);

	const unsigned int before = __atomic_load_n (&values_runs, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (values_responses (server, request, &status, &closes), 1, "only the refused one is answered");
	test_check_unsigned_eq (status, HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_true (closes);

	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), before, "no handler ran");

	free (request);

}

// a route that reads its body in parts, with too many pairs in its query and a body that does not get there whole
static void values_check_parts (const ValuesServer *server, const char *query_more) {

	unsigned int status = 0;
	bool closes = false;

	const size_t size = (VALUES_HEAD_SIZE * 2) + strlen (query_more);
	char *request = (char *) calloc (size, sizeof (char));
	test_check_ptr (request);

	(void) snprintf (
		request, size,
		"POST /parts?%s HTTP/1.1\r\nHost: localhost\r\nContent-Length: %d\r\n\r\nsome of it",
		query_more, VALUES_RESPONSE_SIZE
	);

	const unsigned int before = __atomic_load_n (&values_runs, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (values_responses (server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_true (closes);

	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), before, "its handler did not run");

	free (request);

}

static void values_check_answer (
	const ValuesServer *server, const int fd, const char *query, const char *form, const size_t form_length,
	const char *expected
) {

	char text[VALUES_RESPONSE_SIZE];

	(void) server;

	test_check_unsigned_eq (values_exchange (fd, query, form, form_length, text), HTTP_STATUS_OK, expected);
	test_check_ptr (strstr (text, expected));

}

#pragma endregion

#pragma region tests

static void values_test_requests (const CerverHandlerType type) {

	ValuesServer server;

	char expected[VALUES_HEAD_SIZE];
	char query[VALUES_HEAD_SIZE];

	size_t exact_length = 0;
	size_t more_length = 0;
	size_t empty_length = VALUES_EMPTY_PIECES;

	char *exact = values_text (HTTP_PAIRS_DEFAULT_MAX, NULL, &exact_length);
	char *more = values_text (HTTP_PAIRS_DEFAULT_MAX + 1, NULL, &more_length);

	char *empty = (char *) calloc (VALUES_EMPTY_PIECES + 1, sizeof (char));
	test_check_ptr (empty);
	(void) memset (empty, '&', VALUES_EMPTY_PIECES);

	values_server_start (&server, type);

	int fd = values_connect (server.port);

	// a form with exactly the pairs that it can have: the first and the last value are there
	(void) snprintf (query, sizeof (query), "last=k%d", HTTP_PAIRS_DEFAULT_MAX - 1);
	(void) snprintf (expected, sizeof (expected), "body=0,%d;", HTTP_PAIRS_DEFAULT_MAX - 1);
	values_check_answer (&server, fd, query, exact, exact_length, expected);

	// the pieces that are not pairs do not count
	values_check_answer (&server, fd, "last=k0", empty, empty_length, "body=-,-;");

	// the connection of a request that was handled is the same one for the next
	values_check_answer (&server, fd, "last=k1&k0=a&k1=b", "k0=c&k1=d", strlen ("k0=c&k1=d"), "query=a,b;body=c,d;");

	(void) close (fd);

	// one pair more, in a form
	values_check_refused (&server, "last=k0", more, more_length);

	// and in a query, with a limit that fits in the target of a request
	http_pairs_set_max (VALUES_QUERY_MAX);

	char *query_exact = values_text (VALUES_QUERY_MAX, NULL, NULL);
	char *query_more = values_text (VALUES_QUERY_MAX + 1, NULL, NULL);

	fd = values_connect (server.port);

	(void) snprintf (expected, sizeof (expected), "query=0,-;");
	values_check_answer (&server, fd, query_exact, NULL, 0, expected);

	(void) close (fd);

	values_check_refused (&server, query_more, NULL, 0);
	values_check_pipelined (&server, query_more);
	values_check_parts (&server, query_more);
	values_check_refused (&server, "last=k0", query_more, strlen (query_more));

	// the request after a refused one, in a connection of its own, is handled like any other
	fd = values_connect (server.port);
	values_check_answer (&server, fd, "last=k1&k0=a&k1=b", "k0=c&k1=d", strlen ("k0=c&k1=d"), "query=a,b;body=c,d;");
	(void) close (fd);

	http_pairs_set_max (HTTP_PAIRS_DEFAULT_MAX);

	values_server_stop (&server);

	free (query_more);
	free (query_exact);
	free (empty);
	free (more);
	free (exact);

}

static void values_test_requests_events (void) { values_test_requests (CERVER_HANDLER_TYPE_EVENTS); }

static void values_test_requests_threads (void) { values_test_requests (CERVER_HANDLER_TYPE_THREADS); }

// a request with the parts that it is given, and that many params more in its content type
static char *values_parts_request_of_type (const char *parts, const unsigned int params) {

	char *type = (char *) calloc (VALUES_PARTS_SIZE, sizeof (char));
	char *request = (char *) calloc (VALUES_PARTS_SIZE * 2, sizeof (char));
	test_check_ptr (type);
	test_check_ptr (request);

	size_t used = 0;
	for (unsigned int idx = 0; idx < params; idx++) {
		used += (size_t) snprintf (type + used, VALUES_PARTS_SIZE - used, "; t%u=%u", idx, idx);
	}

	(void) snprintf (
		request, VALUES_PARTS_SIZE * 2,
		"POST /upload HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
		"Content-Type: multipart/form-data; boundary=parts%s\r\nContent-Length: %zu\r\n\r\n%s",
		type, strlen (parts), parts
	);

	free (type);

	return request;

}

// a request with one part, with the header that it is given
static char *values_parts_request_with (const char *header) {

	char *body = (char *) calloc (VALUES_PARTS_SIZE, sizeof (char));
	char *request = (char *) calloc (VALUES_PARTS_SIZE * 2, sizeof (char));
	test_check_ptr (body);
	test_check_ptr (request);

	const int length = snprintf (body, VALUES_PARTS_SIZE, "--parts\r\n%s\r\n\r\nvalue\r\n--parts--\r\n", header);

	(void) snprintf (
		request, VALUES_PARTS_SIZE * 2,
		"POST /upload HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
		"Content-Type: multipart/form-data; boundary=parts\r\nContent-Length: %d\r\n\r\n%s",
		length, body
	);

	free (body);

	return request;

}

// a request with one part, whose header has that many params: its name and the others, with a value or without one
static char *values_parts_request_of (const unsigned int params, const bool valued) {

	char *header = (char *) calloc (VALUES_PARTS_SIZE, sizeof (char));
	test_check_ptr (header);

	size_t used = (size_t) snprintf (header, VALUES_PARTS_SIZE, "Content-Disposition: form-data; name=\"first\"");
	for (unsigned int idx = 1; idx < params; idx++) {
		used += valued ?
			(size_t) snprintf (header + used, VALUES_PARTS_SIZE - used, "; p%u=%u", idx, idx) :
			(size_t) snprintf (header + used, VALUES_PARTS_SIZE - used, ";=");
	}

	char *request = values_parts_request_with (header);

	free (header);

	return request;

}

static char *values_parts_request (const unsigned int params) {

	return values_parts_request_of (params, true);

}

// the header of a part can have as many params as HTTP_MULTI_PART_PARAMS_MAX says and not one more: the request of
// the one that has more is answered with 400 before its handler, and its connection is closed
static void values_test_parts (const CerverHandlerType type) {

	ValuesServer server;

	unsigned int status = 0;
	bool closes = false;

	values_server_start (&server, type);

	char *request = values_parts_request (VALUES_PARAMS_MAX);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_OK, "as many as a header can have");
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 1, NULL);
	free (request);

	request = values_parts_request (VALUES_PARAMS_MAX + 1);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_BAD_REQUEST, "one more");
	test_check_true (closes);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 1, "its handler did not run");
	free (request);

	// many more
	request = values_parts_request (VALUES_PARAMS_MAX << 4);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 1, NULL);
	free (request);

	// the ones without a name and without a value are params too
	request = values_parts_request_of (VALUES_PARAMS_MAX + 1, false);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 1, NULL);
	free (request);

	request = values_parts_request_of (VALUES_PARAMS_MAX, false);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 2, NULL);
	free (request);

	// the file of an upload like any browser sends it: its name with quotes and separators, and the one of RFC 5987
	const unsigned int empty = values_uploads_count ();
	request = values_parts_request_with (
		"Content-Disposition: form-data; name=\"file\"; filename=\"the \\\"big\\\" one; of = two.txt\"; "
		"filename*=UTF-8''the%20big%20one.txt\r\nContent-Type: text/plain; charset=utf-8"
	);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_OK, "a normal upload");
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 3, NULL);
	test_check_true (__atomic_load_n (&values_uploads_seen, __ATOMIC_SEQ_CST) > empty);
	free (request);

	// the content type of the request has its params too: its boundary and the others
	static const char *one = "--parts\r\nContent-Disposition: form-data; name=\"first\"\r\n\r\nvalue\r\n--parts--\r\n";

	request = values_parts_request_of_type (one, VALUES_PARAMS_MAX - 1);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_OK, "as many as a content type can have");
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 4, NULL);
	free (request);

	request = values_parts_request_of_type (one, VALUES_PARAMS_MAX);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_BAD_REQUEST, "one more");
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 4, "its handler did not run");
	free (request);

	// a file in the first part and too many params in the second one: nothing of the file is left
	char *two = (char *) calloc (VALUES_PARTS_SIZE, sizeof (char));
	test_check_ptr (two);

	size_t used = (size_t) snprintf (
		two, VALUES_PARTS_SIZE,
		"--parts\r\nContent-Disposition: form-data; name=\"file\"; filename=\"kept.txt\"\r\n\r\nthe file\r\n"
		"--parts\r\nContent-Disposition: form-data; name=\"second\""
	);
	for (unsigned int idx = 0; idx < VALUES_PARAMS_MAX; idx++) {
		used += (size_t) snprintf (two + used, VALUES_PARTS_SIZE - used, "; p%u=%u", idx, idx);
	}
	(void) snprintf (two + used, VALUES_PARTS_SIZE - used, "\r\n\r\nvalue\r\n--parts--\r\n");

	const unsigned int files = values_uploads_count ();

	request = values_parts_request_of_type (two, 0);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 4, NULL);
	free (request);
	free (two);

	// its connection ended: its request and its files ended with it
	(void) usleep (VALUES_UPLOADS_PAUSE);
	test_check_unsigned_eq (values_uploads_count (), files, "no file of the refused request is left");

	// and the request after them is handled like any other
	request = values_parts_request (1);
	test_check_unsigned_eq (values_responses (&server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 5, NULL);
	free (request);

	values_server_stop (&server);

}

// a request with the file of an upload, for the route that it is given
static char *values_file_request (const char *route) {

	static const char *file = "--parts\r\nContent-Disposition: form-data; name=\"file\"; filename=\"one.txt\"\r\n\r\n"
		"the file\r\n--parts--\r\n";

	char *request = (char *) calloc (VALUES_PARTS_SIZE, sizeof (char));
	test_check_ptr (request);

	(void) snprintf (
		request, VALUES_PARTS_SIZE,
		"POST /%s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
		"Content-Type: multipart/form-data; boundary=parts\r\nContent-Length: %zu\r\n\r\n%s",
		route, strlen (file), file
	);

	return request;

}

// sends the file of an upload to the route and returns how many entries more its folder has when its request ended:
// the ones that it should leave, or the ones that it still has after the time that it was given
static unsigned int values_file_left (
	const ValuesServer *server, const char *route, const unsigned int expected, const unsigned int runs,
	const unsigned int left
) {

	unsigned int status = 0;
	bool closes = false;

	const unsigned int files = values_uploads_count ();

	char *request = values_file_request (route);
	test_check_unsigned_eq (values_responses (server, request, &status, &closes), 1, NULL);
	test_check_unsigned_eq (status, expected, route);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), runs, route);
	free (request);

	// its connection ended, and its request with it: a machine with a lot of work takes longer
	unsigned int attempt = 0;
	do {
		(void) usleep (VALUES_UPLOADS_PAUSE);
	} while ((values_uploads_count () != (files + left)) && (++attempt < VALUES_UPLOADS_ATTEMPTS));

	return values_uploads_count () - files;

}

// the files of an upload are of the one that handles its request: the ones of a request that a before middleware
// stops are removed with it, unless the middleware asked for them
static void values_test_stopped (const CerverHandlerType type) {

	ValuesServer server;

	values_server_start (&server, type);

	// the handler of the request got its file, and it stays
	test_check_unsigned_eq (values_file_left (&server, "upload", HTTP_STATUS_OK, 1, 1), 1, "the files of a handler stay");

	// the same with a middleware that lets the request go
	test_check_unsigned_eq (values_file_left (&server, "passed", HTTP_STATUS_OK, 2, 1), 1, "a middleware let them go");

	// the middleware answered and nobody got the files
	test_check_unsigned_eq (
		values_file_left (&server, "refused", HTTP_STATUS_UNAUTHORIZED, 2, 0), 0, "no file of the stopped request is left"
	);

	// the middleware answered and asked for the files
	test_check_unsigned_eq (values_file_left (&server, "taken", HTTP_STATUS_OK, 2, 1), 1, "the files of a middleware stay");

	// and the request after them is handled like any other
	test_check_unsigned_eq (values_file_left (&server, "upload", HTTP_STATUS_OK, 3, 1), 1, NULL);

	// a cerver that deletes the files of its requests when they are done deletes all of them
	values_server_stop (&server);

	values_delete = true;
	values_server_start (&server, type);

	test_check_unsigned_eq (values_file_left (&server, "upload", HTTP_STATUS_OK, 1, 0), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_uploads_seen, __ATOMIC_SEQ_CST) > 0, 1, "its handler had them");
	test_check_unsigned_eq (values_file_left (&server, "passed", HTTP_STATUS_OK, 2, 0), 0, NULL);
	test_check_unsigned_eq (values_file_left (&server, "refused", HTTP_STATUS_UNAUTHORIZED, 2, 0), 0, NULL);

	// but the ones that were asked for: by the middleware that answered, and by one that let its request go
	test_check_unsigned_eq (values_file_left (&server, "taken", HTTP_STATUS_OK, 2, 1), 1, NULL);
	test_check_unsigned_eq (values_file_left (&server, "kept", HTTP_STATUS_OK, 3, 1), 1, "a middleware asked for them");

	values_delete = false;
	values_server_stop (&server);

}

static void values_test_stopped_events (void) { values_test_stopped (CERVER_HANDLER_TYPE_EVENTS); }

static void values_test_stopped_threads (void) { values_test_stopped (CERVER_HANDLER_TYPE_THREADS); }

static void values_test_parts_events (void) { values_test_parts (CERVER_HANDLER_TYPE_EVENTS); }

static void values_test_parts_threads (void) { values_test_parts (CERVER_HANDLER_TYPE_THREADS); }

#pragma endregion

void http_tests_values (void) {

	(void) printf ("Testing HTTP values of queries and forms...\n");

	test_run (values_test_list);
	test_run (values_test_fuzz);
	test_run (values_test_arena);
	test_run (values_test_requests_events);
	test_run (values_test_requests_threads);
	test_run (values_test_parts_events);
	test_run (values_test_parts_threads);
	test_run (values_test_stopped_events);
	test_run (values_test_stopped_threads);

	// the folder of the uploads of the test
	if (values_uploads[0]) values_uploads_remove (values_uploads);
	values_uploads[0] = '\0';

	(void) printf ("Done!\n");

}
