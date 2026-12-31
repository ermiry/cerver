#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/network/network.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/compression.h>
#include <cerver/http/responses/conditional.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "../handler.h"
#include "../test.h"
#include "http.h"

// the ranges, the entity tags, the cache and the compressed files of the static paths

// nobody
#define FILES_TEST_USER					65534

#define FILES_TEST_PORT					((1 << 13) + (3 << 10) + (3 << 8))
#define FILES_TEST_ADDRESS				"127.0.0.1"

#define FILES_TEST_ROOT					"/tmp/cerver-test-http-files"
#define FILES_TEST_PLAIN				FILES_TEST_ROOT "/plain"
#define FILES_TEST_CACHED				FILES_TEST_ROOT "/cached"
#define FILES_TEST_FORMATS				FILES_TEST_ROOT "/formats"
#define FILES_TEST_OUTSIDE				FILES_TEST_ROOT "/outside.gz"
#define FILES_TEST_PIPE					FILES_TEST_ROOT "/pipe"
#define FILES_TEST_CLOSED				FILES_TEST_ROOT "/closed"

// the header of a frame with a window of 8 MB, and of another one with 16 MB
#define FILES_TEST_ZSTD					"\x28\xb5\x2f\xfd\x04\x68zstd"
#define FILES_TEST_ZSTD_WIDE			"\x28\xb5\x2f\xfd\x04\x70zstd"

#define FILES_TEST_PATH_SIZE			256
#define FILES_TEST_REQUEST_SIZE			(1 << 11)
#define FILES_TEST_RESPONSE_SIZE		(1 << 13)
#define FILES_TEST_VALUE_SIZE			256

// the body of a handler that says another length, larger than the smallest one that is compressed
#define FILES_TEST_WRONG_SIZE			(1 << 12)

#define FILES_TEST_CONNECT_RETRIES		(1 << 8)
// 2^22 ns
#define FILES_TEST_INTERVAL				4194304L
#define FILES_TEST_RECEIVE_TIMEOUT		16
#define FILES_TEST_JOIN_TIMEOUT			32

#define FILES_TEST_CACHE_CONTROL		"public, max-age=60"

// the descriptors of the process, and the files that are sent to count them again
#define FILES_TEST_DESCRIPTORS			"/proc/self/fd"
#define FILES_TEST_DESCRIPTOR_ROUNDS	(1 << 6)
#define FILES_TEST_DESCRIPTOR_PIPELINE	(1 << 3)
#define FILES_TEST_DESCRIPTOR_WAITS		(1 << 9)

// 2001-09-09T01:46:40Z
#define FILES_TEST_TIME					1000000000

static const char *files_test_content = { "0123456789abcdefghij" };
static const char *files_test_compressed = { "compressed" };

#pragma region files

static void files_test_write (const char *path, const char *content, const time_t seconds, const long nanoseconds) {

	FILE *file = fopen (path, "w");
	test_check_ptr (file);
	test_check_unsigned_eq (fwrite (content, sizeof (char), strlen (content), file), strlen (content), NULL);
	(void) fclose (file);

	const struct timespec times[2] = { { seconds, nanoseconds }, { seconds, nanoseconds } };
	test_check_int_eq (utimensat (AT_FDCWD, path, times, 0), 0, NULL);

}

static const char *const files_test_files[][2] = {
	{ FILES_TEST_PLAIN "/file.txt", "0123456789abcdefghij" },
	{ FILES_TEST_PLAIN "/empty.txt", "" },
	{ FILES_TEST_PLAIN "/file.txt.gz", "compressed" },

	{ FILES_TEST_CACHED "/page.html", "0123456789abcdefghij" },
	{ FILES_TEST_CACHED "/page.html.gz", "compressed" },
	{ FILES_TEST_CACHED "/alone.html", "0123456789abcdefghij" },
	{ FILES_TEST_CACHED "/old.html", "0123456789abcdefghij" },
	{ FILES_TEST_CACHED "/old.html.gz", "compressed" },
	{ FILES_TEST_CACHED "/route.html", "0123456789abcdefghij" },
	{ FILES_TEST_CACHED "/route.html.gz", "compressed" },
	{ FILES_TEST_CACHED "/linked.html", "0123456789abcdefghij" },
	{ FILES_TEST_CACHED "/hidden.html", "0123456789abcdefghij" },
	{ FILES_TEST_CACHED "/.secret.gz", "compressed" },
	{ FILES_TEST_CACHED "/orphan.html.gz", "compressed" },
	{ FILES_TEST_FORMATS "/all.html", "0123456789abcdefghij" },
	{ FILES_TEST_FORMATS "/all.html.gz", "gzip" },
	{ FILES_TEST_FORMATS "/all.html.br", "brotli" },
	{ FILES_TEST_FORMATS "/all.html.zst", FILES_TEST_ZSTD },
	{ FILES_TEST_FORMATS "/wide.html", "0123456789abcdefghij" },
	{ FILES_TEST_FORMATS "/wide.html.gz", "gzip" },
	{ FILES_TEST_FORMATS "/wide.html.zst", FILES_TEST_ZSTD_WIDE },

	{ FILES_TEST_OUTSIDE, "compressed" }
};

static const size_t files_test_n_files = sizeof (files_test_files) / sizeof (files_test_files[0]);

static void files_test_delete (void) {

	for (size_t i = 0; i < files_test_n_files; i++) (void) unlink (files_test_files[i][0]);
	(void) unlink (FILES_TEST_CACHED "/linked.html.gz");
	(void) unlink (FILES_TEST_CACHED "/hidden.html.gz");

	(void) unlink (FILES_TEST_PIPE);
	(void) chmod (FILES_TEST_CLOSED, 0755);
	(void) unlink (FILES_TEST_CLOSED "/file.txt");
	(void) rmdir (FILES_TEST_CLOSED);

	(void) rmdir (FILES_TEST_PLAIN);
	(void) rmdir (FILES_TEST_CACHED);
	(void) rmdir (FILES_TEST_FORMATS);
	(void) rmdir (FILES_TEST_ROOT);

}

static void files_test_create (void) {

	files_test_delete ();

	test_check_int_eq (mkdir (FILES_TEST_ROOT, 0755), 0, NULL);
	test_check_int_eq (mkdir (FILES_TEST_PLAIN, 0755), 0, NULL);
	test_check_int_eq (mkdir (FILES_TEST_CACHED, 0755), 0, NULL);
	test_check_int_eq (mkdir (FILES_TEST_FORMATS, 0755), 0, NULL);

	for (size_t i = 0; i < files_test_n_files; i++) {
		files_test_write (files_test_files[i][0], files_test_files[i][1], FILES_TEST_TIME, 0);
	}

	// the compressed file is one nanosecond older than its original
	files_test_write (FILES_TEST_CACHED "/old.html", files_test_content, FILES_TEST_TIME, 1);

	test_check_int_eq (symlink (FILES_TEST_OUTSIDE, FILES_TEST_CACHED "/linked.html.gz"), 0, NULL);
	test_check_int_eq (symlink (FILES_TEST_CACHED "/.secret.gz", FILES_TEST_CACHED "/hidden.html.gz"), 0, NULL);

	// what a handler can name and is not a file to send: a pipe that nobody writes, and a file of a directory
	// that its user can not enter
	test_check_int_eq (mkfifo (FILES_TEST_PIPE, 0644), 0, NULL);
	test_check_int_eq (mkdir (FILES_TEST_CLOSED, 0755), 0, NULL);
	files_test_write (FILES_TEST_CLOSED "/file.txt", files_test_content, FILES_TEST_TIME, 0);
	test_check_int_eq (chmod (FILES_TEST_CLOSED, 0), 0, NULL);

}

#pragma endregion

#pragma region cerver

typedef struct FilesTestResponse {

	char content[FILES_TEST_RESPONSE_SIZE];

	const char *body;
	size_t body_length;

} FilesTestResponse;

static void files_test_route_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send (context, "route", 5);

}

// a file that a handler sends also has ranges
static void files_test_send_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_file (context, FILES_TEST_PLAIN "/file.txt");

}

static void files_test_video_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_video (context, FILES_TEST_PLAIN "/file.txt");

}

static void files_test_empty_video_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_video (context, FILES_TEST_PLAIN "/empty.txt");

}

static void files_test_created_handler (CerverHttpContext *context) {

	cerver_http_response_set_status (context, HTTP_STATUS_CREATED);
	(void) cerver_http_response_send_file (context, FILES_TEST_PLAIN "/file.txt");

}

// a file that is not there is not sent, nor a directory, nor a pipe without a writer (that does not keep
// the thread), nor a file that its user can not reach, and their handler answers
static void files_test_missing_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_response_send_file (context, FILES_TEST_PLAIN "/none.txt"), 1, NULL);
	test_check_unsigned_eq (cerver_http_response_send_file (context, FILES_TEST_PLAIN "/file.txt/none"), 1, NULL);
	test_check_unsigned_eq (cerver_http_response_send_file (context, FILES_TEST_PLAIN), 1, NULL);
	test_check_unsigned_eq (cerver_http_response_send_file (context, FILES_TEST_PIPE), 1, NULL);
	test_check_unsigned_eq (cerver_http_response_send_file (context, FILES_TEST_CLOSED "/file.txt"), 1, NULL);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_NOT_FOUND);

}

// GET /api/bodies/:status/:kind, a response with a body whose status never has one
static void files_test_body_handler (CerverHttpContext *context) {

	unsigned int status = 0;
	(void) sscanf (cerver_http_request_param (context, "status").data, "%u", &status);
	const char *kind = cerver_http_request_param (context, "kind").data;

	cerver_http_response_set_status (context, (CerverHttpStatus) status);

	if (!strcmp (kind, "text")) (void) cerver_http_response_send_text (context, "body", 4);

	else if (!strcmp (kind, "message")) {
		(void) cerver_http_response_send_json_message (context, (CerverHttpStatus) status, "body");
	}

	else if (!strcmp (kind, "file")) (void) cerver_http_response_send_file (context, FILES_TEST_PLAIN "/file.txt");

	else if (!strcmp (kind, "prepared")) {
		CerverHttpPrepared *prepared = cerver_http_prepared_create (
			(CerverHttpStatus) status, HTTP_CONTENT_TYPE_TXT, "body", 4
		);
		test_check_unsigned_eq (cerver_http_response_send_prepared (context, prepared), 0, NULL);
		cerver_http_prepared_delete (prepared);
	}

	else if (!strcmp (kind, "length")) {
		(void) cerver_http_response_set_header (context, HTTP_HEADER_CONTENT_LENGTH, "4");
		(void) cerver_http_response_send (context, NULL, 0);
	}

	// two lengths, and one that is not a number
	else if (!strcmp (kind, "twice")) {
		(void) cerver_http_response_add_header (context, HTTP_HEADER_CONTENT_LENGTH, "4");
		(void) cerver_http_response_add_header (context, HTTP_HEADER_CONTENT_LENGTH, "5");
		(void) cerver_http_response_send (context, NULL, 0);
	}

	else if (!strcmp (kind, "letters")) {
		(void) cerver_http_response_set_header (context, HTTP_HEADER_CONTENT_LENGTH, "4, 4");
		(void) cerver_http_response_send (context, NULL, 0);
	}

	// a body with the length of another one
	else if (!strcmp (kind, "wrong")) {
		char body[FILES_TEST_WRONG_SIZE + 1];
		(void) snprintf (body, sizeof (body), "%0*d", FILES_TEST_WRONG_SIZE, 0);

		(void) cerver_http_response_set_header (context, HTTP_HEADER_CONTENT_TYPE, "text/plain");
		(void) cerver_http_response_set_header (context, HTTP_HEADER_CONTENT_LENGTH, "4");
		(void) cerver_http_response_send (context, body, FILES_TEST_WRONG_SIZE);
	}

	else {
		test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
		test_check_unsigned_eq (cerver_http_response_stream_write (context, "bo", 2), 0, NULL);
		test_check_unsigned_eq (cerver_http_response_stream_write (context, "dy", 2), 0, NULL);
		test_check_unsigned_eq (cerver_http_response_stream_end (context), 0, NULL);
	}

}

static void *files_test_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static int files_test_connect (void) {

	const struct timespec interval = { 0, FILES_TEST_INTERVAL };

	int fd = -1;
	for (unsigned int i = 0; (i < FILES_TEST_CONNECT_RETRIES) && (fd < 0); i++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);

		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (struct sockaddr_in));
		address.sin_family = AF_INET;
		address.sin_port = htons (FILES_TEST_PORT);
		(void) inet_pton (AF_INET, FILES_TEST_ADDRESS, &address.sin_addr);

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;
			(void) nanosleep (&interval, NULL);
		}
	}

	test_check (fd > -1, "failed to connect to the files cerver");
	(void) sock_set_timeout (fd, FILES_TEST_RECEIVE_TIMEOUT);

	return fd;

}

static void files_test_request (
	const char *method, const char *path, const char *headers, FilesTestResponse *response
) {

	char request[FILES_TEST_REQUEST_SIZE] = { 0 };
	const int length = snprintf (
		request, FILES_TEST_REQUEST_SIZE, "%s %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n%s\r\n", method, path, headers
	);

	const int fd = files_test_connect ();
	test_check (send (fd, request, (size_t) length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	(void) memset (response, 0, sizeof (FilesTestResponse));

	// until the cerver closes the connection
	size_t received = 0;
	ssize_t rc = 0;
	while ((rc = recv (fd, response->content + received, FILES_TEST_RESPONSE_SIZE - 1 - received, 0)) > 0) {
		received += (size_t) rc;
	}

	(void) close (fd);

	const char *end = strstr (response->content, "\r\n\r\n");
	test_check (end != NULL, "the response has no header");
	response->body = end + 4;
	response->body_length = received - (size_t) (response->body - response->content);

}

// returns false without the header, its value is only written when it is found
static bool files_test_header (const FilesTestResponse *response, const char *name, char *value) {

	char line[FILES_TEST_VALUE_SIZE] = { 0 };
	(void) snprintf (line, FILES_TEST_VALUE_SIZE, "\r\n%s: ", name);

	const char *start = strstr (response->content, line);
	const bool found = start && (start < response->body);
	if (found) {
		start += strlen (line);
		(void) snprintf (value, FILES_TEST_VALUE_SIZE, "%.*s", (int) strcspn (start, "\r"), start);
	}

	return found;

}

static void files_test_check_header (
	const FilesTestResponse *response, const char *name, const char *expected
) {

	char value[FILES_TEST_VALUE_SIZE] = { 0 };
	const bool found = files_test_header (response, name, value);

	if ((found != (expected != NULL)) || (expected && strcmp (value, expected))) {
		(void) fprintf (stderr, "%s: expected %s in:\n%s\n", name, expected ? expected : "none", response->content);
	}

	test_check_unsigned_eq (found, expected != NULL, NULL);
	if (expected) test_check_str_eq (value, expected, NULL);

}

static void files_test_check (
	const FilesTestResponse *response, const unsigned int status, const char *body
) {

	unsigned int current = 0;
	(void) sscanf (response->content, "HTTP/1.1 %u", &current);
	if (current != status) (void) fprintf (stderr, "%s\n", response->content);
	test_check_unsigned_eq (current, status, NULL);

	test_check_unsigned_eq (response->body_length, strlen (body), NULL);
	test_check_str_eq (response->body, body, NULL);

}

#pragma endregion

#pragma region ranges

typedef struct FilesTestRange {

	const char *path;
	const char *range;

	unsigned int status;
	const char *content_range;
	const char *body;

} FilesTestRange;

static const FilesTestRange files_test_ranges[] = {
	{ "/file.txt", "bytes=0-4", 206, "bytes 0-4/20", "01234" },
	{ "/file.txt", "bytes=5-5", 206, "bytes 5-5/20", "5" },
	{ "/file.txt", "bytes=15-", 206, "bytes 15-19/20", "fghij" },
	{ "/file.txt", "bytes=0-", 206, "bytes 0-19/20", "0123456789abcdefghij" },
	{ "/file.txt", "bytes=-3", 206, "bytes 17-19/20", "hij" },
	{ "/file.txt", "bytes=-100", 206, "bytes 0-19/20", "0123456789abcdefghij" },
	{ "/file.txt", "bytes=18-100", 206, "bytes 18-19/20", "ij" },
	{ "/file.txt", "bytes=18-99999999999999999999999999", 206, "bytes 18-19/20", "ij" },
	{ "/file.txt", "BYTES=0-0", 206, "bytes 0-0/20", "0" },

	{ "/file.txt", "bytes=20-", 416, "bytes */20", "" },
	{ "/file.txt", "bytes=20-30", 416, "bytes */20", "" },
	{ "/file.txt", "bytes=-0", 416, "bytes */20", "" },
	{ "/file.txt", "bytes=99999999999999999999999999-", 416, "bytes */20", "" },
	{ "/empty.txt", "bytes=0-", 416, "bytes */0", "" },
	{ "/empty.txt", "bytes=-5", 200, NULL, "" },

	// what is not valid, or has more than one range, is ignored
	{ "/file.txt", "bytes=5-4", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "bytes=0-1,3-4", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "bytes=-", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "bytes=", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "bytes=1", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "bytes=a-b", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "bytes=+1-2", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "bytes=1 - 2", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "bytes=--2", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "lines=0-4", 200, NULL, "0123456789abcdefghij" },
	{ "/file.txt", "0-4", 200, NULL, "0123456789abcdefghij" }
};

static void test_files_ranges (void) {

	FilesTestResponse response;
	char header[FILES_TEST_VALUE_SIZE] = { 0 };
	char length[FILES_TEST_VALUE_SIZE] = { 0 };

	for (size_t i = 0; i < (sizeof (files_test_ranges) / sizeof (FilesTestRange)); i++) {
		const FilesTestRange *test = &files_test_ranges[i];

		(void) snprintf (header, FILES_TEST_VALUE_SIZE, "Range: %s\r\n", test->range);
		files_test_request ("GET", test->path, header, &response);
		files_test_check (&response, test->status, test->body);
		files_test_check_header (&response, "Content-Range", test->content_range);

		(void) snprintf (length, FILES_TEST_VALUE_SIZE, "%zu", strlen (test->body));
		files_test_check_header (&response, "Content-Length", length);
		if (test->status != 416) files_test_check_header (&response, "Accept-Ranges", "bytes");
	}

	// the range is only of a GET
	files_test_request ("HEAD", "/file.txt", "Range: bytes=0-4\r\n", &response);
	files_test_check (&response, 200, "");
	files_test_check_header (&response, "Content-Length", "20");
	files_test_check_header (&response, "Accept-Ranges", "bytes");

	files_test_request ("GET", "/file.txt", "", &response);
	files_test_check (&response, 200, files_test_content);
	files_test_check_header (&response, "Accept-Ranges", "bytes");

	// a file of a handler has them with a 200, and not with another status
	files_test_request ("GET", "/api/send", "Range: bytes=0-4\r\n", &response);
	files_test_check (&response, 206, "01234");
	files_test_request ("GET", "/api/created", "Range: bytes=0-4\r\n", &response);
	files_test_check (&response, 201, files_test_content);
	files_test_check_header (&response, "Accept-Ranges", NULL);

}

// a range that the file does not have does not close the connection: the next request is answered in it
static void test_files_range_keep_alive (void) {

	static const char requests[] = {
		"GET /file.txt HTTP/1.1\r\nHost: localhost\r\nRange: bytes=100-\r\n\r\n"
		"GET /file.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
	};

	const int fd = files_test_connect ();
	test_check (send (fd, requests, sizeof (requests) - 1, MSG_NOSIGNAL) == (ssize_t) (sizeof (requests) - 1), "send () failed");

	char content[FILES_TEST_RESPONSE_SIZE] = { 0 };
	size_t received = 0;
	ssize_t rc = 0;
	while ((rc = recv (fd, content + received, FILES_TEST_RESPONSE_SIZE - 1 - received, 0)) > 0) received += (size_t) rc;
	(void) close (fd);

	test_check (!strncmp (content, "HTTP/1.1 416", 12), "the range must not be satisfiable");
	const char *second = strstr (content, "HTTP/1.1 200");
	test_check (second != NULL, "the connection was closed after the 416");
	test_check (strstr (second, files_test_content) != NULL, "the second response has no file");

}

// a download is only resumed with the same file
static void files_test_no_body (
	const char *method, const unsigned int minor, const unsigned int status, const char *kind
) {

	char requests[FILES_TEST_REQUEST_SIZE] = { 0 };
	const int length = snprintf (
		requests, FILES_TEST_REQUEST_SIZE,
		"%s /api/bodies/%u/%s HTTP/1.%u\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n"
		"GET /route.html.gz HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", method, status, kind, minor
	);

	const int fd = files_test_connect ();
	test_check (send (fd, requests, (size_t) length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	FilesTestResponse response;
	(void) memset (&response, 0, sizeof (FilesTestResponse));
	size_t received = 0;
	ssize_t rc = 0;
	while ((rc = recv (fd, response.content + received, FILES_TEST_RESPONSE_SIZE - 1 - received, 0)) > 0) {
		received += (size_t) rc;
	}

	(void) close (fd);

	unsigned int current = 0;
	(void) sscanf (response.content, "HTTP/1.1 %u", &current);
	test_check_unsigned_eq (current, status, NULL);

	const char *end = strstr (response.content, "\r\n\r\n");
	test_check_ptr (end);
	response.body = end + 4;

	// the next response of the connection starts right after its header
	if (strncmp (response.body, "HTTP/1.1 200", 12)) (void) fprintf (stderr, "%s:\n%s\n", kind, response.content);
	test_check (!strncmp (response.body, "HTTP/1.1 200", 12), "the response has a body");
	test_check (!strcmp (response.content + received - 5, "route"), "the next request was not answered");

	files_test_check_header (&response, "Transfer-Encoding", NULL);
	if ((status != HTTP_STATUS_NOT_MODIFIED) && (status != HTTP_STATUS_OK)) {
		files_test_check_header (&response, "Content-Length", NULL);
	}

}

// a 1xx, a 204 or a 304 never has the body that its handler gives it: the client would read it as the next response
static void test_files_no_body (void) {

	static const char *const kinds[] = { "text", "message", "file", "prepared", "length", "pieces" };
	static const unsigned int statuses[] = { HTTP_STATUS_PROCESSING, HTTP_STATUS_NO_CONTENT, HTTP_STATUS_NOT_MODIFIED };

	for (size_t i = 0; i < (sizeof (kinds) / sizeof (kinds[0])); i++) {
		for (size_t j = 0; j < (sizeof (statuses) / sizeof (statuses[0])); j++) {
			files_test_no_body ("GET", 1, statuses[j], kinds[i]);
			files_test_no_body ("GET", 0, statuses[j], kinds[i]);
			files_test_no_body ("HEAD", 1, statuses[j], kinds[i]);
		}
	}

}

// the response has one Content-Length
static void files_test_check_one_length (const FilesTestResponse *response, const char *expected) {

	files_test_check_header (response, "Content-Length", expected);

	const char *first = strstr (response->content, "\r\nContent-Length: ");
	test_check_ptr (first);

	const char *second = strstr (first + 1, "\r\nContent-Length: ");
	test_check (!second || (second >= response->body), "the response has two lengths");

}

// the length that a handler sets: the one of the body that is sent wins, compressed or not, and a response without its
// body keeps it
static void test_files_own_length (void) {

	FilesTestResponse response;
	char length[FILES_TEST_VALUE_SIZE] = { 0 };

	files_test_request ("GET", "/api/bodies/200/wrong", "", &response);
	test_check_unsigned_eq (response.body_length, FILES_TEST_WRONG_SIZE, NULL);
	(void) snprintf (length, FILES_TEST_VALUE_SIZE, "%zu", response.body_length);
	files_test_check_one_length (&response, length);

	if (cerver_http_compression_available ()) {
		files_test_request ("GET", "/api/bodies/200/wrong", "Accept-Encoding: gzip\r\n", &response);
		files_test_check_header (&response, "Content-Encoding", "gzip");
		test_check (response.body_length < FILES_TEST_WRONG_SIZE, "the body is not compressed");
		(void) snprintf (length, FILES_TEST_VALUE_SIZE, "%zu", response.body_length);
		files_test_check_one_length (&response, length);
	}

	files_test_request ("GET", "/api/bodies/304/length", "", &response);
	test_check_unsigned_eq (response.body_length, 0, NULL);
	files_test_check_one_length (&response, "4");

	files_test_request ("HEAD", "/api/bodies/200/length", "", &response);
	test_check_unsigned_eq (response.body_length, 0, NULL);
	files_test_check_one_length (&response, "4");

	// its connection is kept
	files_test_no_body ("HEAD", 1, HTTP_STATUS_OK, "length");

	// a length that its client could not read is the one of cerver
	files_test_request ("HEAD", "/api/bodies/200/twice", "", &response);
	files_test_check_one_length (&response, "0");

	files_test_request ("HEAD", "/api/bodies/200/letters", "", &response);
	files_test_check_one_length (&response, "0");

	// the body of the handler says the length better than its header, and without any of them it is 0
	files_test_request ("HEAD", "/api/bodies/200/wrong", "", &response);
	test_check_unsigned_eq (response.body_length, 0, NULL);
	(void) snprintf (length, FILES_TEST_VALUE_SIZE, "%d", FILES_TEST_WRONG_SIZE);
	files_test_check_one_length (&response, length);

	files_test_request ("GET", "/api/bodies/200/length", "", &response);
	test_check_unsigned_eq (response.body_length, 0, NULL);
	files_test_check_one_length (&response, "0");

}

static void test_files_if_range (void) {

	FilesTestResponse response;
	char etag[FILES_TEST_VALUE_SIZE] = { 0 };
	char other[FILES_TEST_VALUE_SIZE] = { 0 };
	char header[FILES_TEST_VALUE_SIZE * 4] = { 0 };

	files_test_request ("GET", "/file.txt", "", &response);
	test_check (files_test_header (&response, "ETag", etag), "the file has no entity tag");
	test_check (etag[0] == '"', "the entity tag of an old file must be strong");

	(void) snprintf (header, sizeof (header), "Range: bytes=10-\r\nIf-Range: %s\r\n", etag);
	files_test_request ("GET", "/file.txt", header, &response);
	files_test_check (&response, 206, "abcdefghij");
	files_test_check_header (&response, "ETag", etag);

	(void) snprintf (header, sizeof (header), "Range: bytes=10-\r\nIf-Range: W/%s\r\n", etag);
	files_test_request ("GET", "/file.txt", header, &response);
	files_test_check (&response, 200, files_test_content);

	files_test_request (
		"GET", "/file.txt", "Range: bytes=10-\r\nIf-Range: Sun, 09 Sep 2001 01:46:40 GMT\r\n", &response
	);
	files_test_check (&response, 200, files_test_content);

	// an old If-Range also ignores a range that the file does not have
	files_test_request ("GET", "/file.txt", "Range: bytes=100-\r\nIf-Range: \"old\"\r\n", &response);
	files_test_check (&response, 200, files_test_content);

	// a condition that is not checked can not get a part of a file that changed
	files_test_request ("GET", "/file.txt", "Range: bytes=10-\r\nIf-Match: \"old\"\r\n", &response);
	files_test_check (&response, 200, files_test_content);

	files_test_request (
		"GET", "/file.txt", "Range: bytes=10-\r\nif-unmodified-since: Mon, 01 Jan 1990 00:00:00 GMT\r\n", &response
	);
	files_test_check (&response, 200, files_test_content);

	// If-None-Match is checked before the range
	(void) snprintf (header, sizeof (header), "Range: bytes=100-\r\nIf-None-Match: %s\r\n", etag);
	files_test_request ("GET", "/file.txt", header, &response);
	files_test_check (&response, 304, "");
	files_test_check_header (&response, "Content-Range", NULL);

	// the file changes in the same second, with the same size
	files_test_write (FILES_TEST_PLAIN "/file.txt", "ABCDEFGHIJ0123456789", FILES_TEST_TIME, 1);
	(void) snprintf (header, sizeof (header), "Range: bytes=10-\r\nIf-Range: %s\r\nIf-None-Match: %s\r\n", etag, etag);
	files_test_request ("GET", "/file.txt", header, &response);
	files_test_check (&response, 200, "ABCDEFGHIJ0123456789");
	test_check (files_test_header (&response, "ETag", other), "the file has no entity tag");
	test_check (strcmp (etag, other), "a file that changed must have another entity tag");

	files_test_write (FILES_TEST_PLAIN "/file.txt", files_test_content, FILES_TEST_TIME, 0);

}

// a file that just changed can change again without another time: a client can not resume it, but can keep it
static void test_files_recent (void) {

	FilesTestResponse response;
	char etag[FILES_TEST_VALUE_SIZE] = { 0 };
	char header[FILES_TEST_VALUE_SIZE * 4] = { 0 };

	// a time in the future is also recent, and does not depend on how long the test takes
	const time_t future = time (NULL) + 3600;
	files_test_write (FILES_TEST_PLAIN "/file.txt", files_test_content, future, 0);

	files_test_request ("GET", "/file.txt", "", &response);
	test_check (files_test_header (&response, "ETag", etag), "the file has no entity tag");
	test_check (!strncmp (etag, "W/\"", 3), "the entity tag of a recent file must be weak");

	(void) snprintf (header, sizeof (header), "Range: bytes=10-\r\nIf-Range: %s\r\n", etag);
	files_test_request ("GET", "/file.txt", header, &response);
	files_test_check (&response, 200, files_test_content);

	(void) snprintf (header, sizeof (header), "If-None-Match: %s\r\n", etag);
	files_test_request ("GET", "/file.txt", header, &response);
	files_test_check (&response, 304, "");

	files_test_write (FILES_TEST_PLAIN "/file.txt", files_test_content, FILES_TEST_TIME, 0);

}

#pragma endregion

#pragma region cache

static void test_files_cache_control (void) {

	FilesTestResponse response;
	char etag[FILES_TEST_VALUE_SIZE] = { 0 };
	char header[FILES_TEST_VALUE_SIZE * 4] = { 0 };

	files_test_request ("GET", "/page.html", "", &response);
	files_test_check (&response, 200, files_test_content);
	files_test_check_header (&response, "Cache-Control", FILES_TEST_CACHE_CONTROL);
	test_check (files_test_header (&response, "ETag", etag), "the file has no entity tag");

	files_test_request ("GET", "/page.html", "Range: bytes=0-4\r\n", &response);
	files_test_check (&response, 206, "01234");
	files_test_check_header (&response, "Cache-Control", FILES_TEST_CACHE_CONTROL);

	(void) snprintf (header, sizeof (header), "If-None-Match: %s\r\n", etag);
	files_test_request ("GET", "/page.html", header, &response);
	files_test_check (&response, 304, "");
	files_test_check_header (&response, "Cache-Control", FILES_TEST_CACHE_CONTROL);
	files_test_check_header (&response, "Vary", "Accept-Encoding");

	// an error is never kept by a cache
	files_test_request ("GET", "/page.html", "Range: bytes=100-\r\n", &response);
	files_test_check (&response, 416, "");
	files_test_check_header (&response, "Cache-Control", NULL);

	files_test_request ("GET", "/missing.html", "", &response);
	files_test_check_header (&response, "Cache-Control", NULL);

	// the other static path has nothing of this
	files_test_request ("GET", "/file.txt", "Accept-Encoding: gzip\r\n", &response);
	files_test_check (&response, 200, files_test_content);
	files_test_check_header (&response, "Cache-Control", NULL);
	files_test_check_header (&response, "Vary", "X-Tenant");
	files_test_check_header (&response, "Content-Encoding", NULL);

}

static void test_files_precompressed (void) {

	FilesTestResponse response;
	char original[FILES_TEST_VALUE_SIZE] = { 0 };
	char compressed[FILES_TEST_VALUE_SIZE] = { 0 };
	char type[FILES_TEST_VALUE_SIZE] = { 0 };

	files_test_request ("GET", "/page.html", "", &response);
	files_test_check (&response, 200, files_test_content);
	files_test_check_header (&response, "Content-Encoding", NULL);
	files_test_check_header (&response, "Vary", "Accept-Encoding");
	(void) files_test_header (&response, "ETag", original);
	(void) files_test_header (&response, "Content-Type", type);

	files_test_request ("GET", "/page.html", "Accept-Encoding: br, gzip\r\n", &response);
	files_test_check (&response, 200, files_test_compressed);
	files_test_check_header (&response, "Content-Encoding", "gzip");
	files_test_check_header (&response, "Content-Type", type);
	files_test_check_header (&response, "Vary", "Accept-Encoding");
	files_test_check_header (&response, "Cache-Control", FILES_TEST_CACHE_CONTROL);
	test_check (strstr (response.content, "\r\nVary: X-Tenant\r\n") != NULL, "the Vary of the application was lost");
	(void) files_test_header (&response, "ETag", compressed);
	test_check (strcmp (original, compressed), "both files must have their own entity tag");

	files_test_request ("HEAD", "/page.html", "Accept-Encoding: gzip\r\n", &response);
	files_test_check (&response, 200, "");
	files_test_check_header (&response, "Content-Encoding", "gzip");
	files_test_check_header (&response, "Content-Length", "10");

	// the range is the one of the compressed file
	files_test_request ("GET", "/page.html", "Accept-Encoding: gzip\r\nRange: bytes=-3\r\n", &response);
	files_test_check (&response, 206, "sed");
	files_test_check_header (&response, "Content-Range", "bytes 7-9/10");

	files_test_request ("GET", "/page.html", "Accept-Encoding: gzip;q=0\r\n", &response);
	files_test_check (&response, 200, files_test_content);

	// absent, older, of a route, a link to the outside and a link to a hidden file
	static const char *const originals[] = { "/alone.html", "/old.html", "/route.html", "/linked.html", "/hidden.html" };
	for (size_t i = 0; i < (sizeof (originals) / sizeof (const char *)); i++) {
		files_test_request ("GET", originals[i], "Accept-Encoding: gzip\r\n", &response);
		files_test_check (&response, 200, files_test_content);
		files_test_check_header (&response, "Content-Encoding", NULL);
		files_test_check_header (&response, "Vary", "Accept-Encoding");
	}

	// a compressed file that the cerver can not read
	test_check_int_eq (chmod (FILES_TEST_CACHED "/page.html.gz", 0), 0, NULL);
	files_test_request ("GET", "/page.html", "Accept-Encoding: gzip\r\n", &response);
	test_check_int_eq (chmod (FILES_TEST_CACHED "/page.html.gz", 0644), 0, NULL);
	files_test_check (&response, 200, files_test_content);
	files_test_check_header (&response, "Content-Encoding", NULL);
	files_test_check_header (&response, "Vary", "Accept-Encoding");
	files_test_check_header (&response, "ETag", original);

	files_test_request ("GET", "/orphan.html", "Accept-Encoding: gzip\r\n", &response);
	test_check (!strncmp (response.content, "HTTP/1.1 404", 12), "a file without its original must not be found");

	// a compressed file can also be requested by its name
	files_test_request ("GET", "/page.html.gz", "", &response);
	files_test_check (&response, 200, files_test_compressed);
	files_test_check_header (&response, "Content-Encoding", NULL);

}

typedef struct FilesTestFormat {

	const char *path;
	const char *accept_encoding;

	const char *encoding;
	const char *body;

} FilesTestFormat;

static const FilesTestFormat files_test_formats[] = {
	// between equal ones
	{ "/all.html", "gzip, deflate, br, zstd", "br", "brotli" },
	{ "/all.html", "gzip, zstd", "zstd", FILES_TEST_ZSTD },
	{ "/all.html", "x-gzip", "gzip", "gzip" },
	{ "/all.html", "*", "br", "brotli" },

	// the one that the request prefers
	{ "/all.html", "br;q=0.5, zstd;q=0.7, gzip;q=0.9", "gzip", "gzip" },
	{ "/all.html", "br;q=0.5, zstd;q=0.7, gzip;q=0.6", "zstd", FILES_TEST_ZSTD },
	{ "/all.html", "*;q=0.5, gzip", "gzip", "gzip" },
	{ "/all.html", "br;q=0, *", "zstd", FILES_TEST_ZSTD },
	{ "/all.html", "identity, br;q=0.5", NULL, "0123456789abcdefghij" },
	{ "/all.html", "br;q=0", NULL, "0123456789abcdefghij" },
	{ "/all.html", "deflate", NULL, "0123456789abcdefghij" },

	// one that does not exist or that a client could not read is not used
	{ "/wide.html", "br, zstd, gzip;q=0.1", "gzip", "gzip" },
	{ "/wide.html", "zstd", NULL, "0123456789abcdefghij" }
};

static void test_files_formats (void) {

	FilesTestResponse response;
	char header[FILES_TEST_VALUE_SIZE] = { 0 };

	for (size_t i = 0; i < (sizeof (files_test_formats) / sizeof (FilesTestFormat)); i++) {
		const FilesTestFormat *test = &files_test_formats[i];

		(void) snprintf (header, FILES_TEST_VALUE_SIZE, "Accept-Encoding: %s\r\n", test->accept_encoding);
		files_test_request ("GET", test->path, header, &response);
		files_test_check (&response, 200, test->body);
		files_test_check_header (&response, "Content-Encoding", test->encoding);
		files_test_check_header (&response, "Vary", "Accept-Encoding");
	}

	// only the formats that the application chose
	files_test_request ("GET", "/page.html", "Accept-Encoding: br, zstd\r\n", &response);
	files_test_check (&response, 200, files_test_content);
	files_test_check_header (&response, "Content-Encoding", NULL);

}

static void test_files_zstd_window (void) {

	// a single segment has the size of its content: 8 MB, and one more byte
	const u8 content[] = { 0x28, 0xb5, 0x2f, 0xfd, 0xa0, 0x00, 0x00, 0x80, 0x00 };
	const u8 bigger[] = { 0x28, 0xb5, 0x2f, 0xfd, 0xa0, 0x01, 0x00, 0x80, 0x00 };
	const u8 empty[] = { 0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x00 };
	const u8 dictionary[] = { 0x28, 0xb5, 0x2f, 0xfd, 0x01, 0x58, 0x01 };
	const u8 skippable[] = { 0x50, 0x2a, 0x4d, 0x18, 0x04, 0x00, 0x00, 0x00 };

	test_check_true (cerver_http_compression_zstd_is_readable (content, sizeof (content)));
	test_check_false (cerver_http_compression_zstd_is_readable (content, sizeof (content) - 1));
	test_check_false (cerver_http_compression_zstd_is_readable (bigger, sizeof (bigger)));
	test_check_true (cerver_http_compression_zstd_is_readable (empty, sizeof (empty)));
	test_check_false (cerver_http_compression_zstd_is_readable (dictionary, sizeof (dictionary)));
	test_check_false (cerver_http_compression_zstd_is_readable (skippable, sizeof (skippable)));
	test_check_false (cerver_http_compression_zstd_is_readable (NULL, 0));

}

static void test_files_settings (void) {

	Cerver *cerver = cerver_create_web ("files-test", FILES_TEST_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	HttpStaticPath *path = cerver_http_static_path_add ((HttpCerver *) cerver->cerver_data, FILES_TEST_PLAIN);
	test_check_ptr (path);
	test_check_null_ptr (path->cache_control);
	test_check_unsigned_eq (path->precompressed, CERVER_HTTP_PRECOMPRESSED_NONE, NULL);

	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (NULL, "no-store"), 1, NULL);
	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (path, "no-store"), 0, NULL);
	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (path, ""), 1, NULL);
	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (path, "a\r\nSet-Cookie: b"), 1, NULL);

	char value[HTTP_STATIC_PATH_CACHE_CONTROL_SIZE + 1] = { 0 };
	(void) memset (value, 'a', HTTP_STATIC_PATH_CACHE_CONTROL_SIZE);
	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (path, value), 1, NULL);
	test_check_str_eq (path->cache_control->str, "no-store", NULL);
	value[HTTP_STATIC_PATH_CACHE_CONTROL_SIZE - 1] = '\0';
	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (path, value), 0, NULL);

	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (path, "no-cache"), 0, NULL);
	test_check_str_eq (path->cache_control->str, "no-cache", NULL);
	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (path, NULL), 0, NULL);
	test_check_null_ptr (path->cache_control);

	test_check_unsigned_eq (cerver_http_static_path_set_precompressed (NULL, CERVER_HTTP_PRECOMPRESSED_GZIP), 1, NULL);
	test_check_unsigned_eq (cerver_http_static_path_set_precompressed (path, CERVER_HTTP_PRECOMPRESSED_GZIP), 0, NULL);
	test_check_unsigned_eq (cerver_http_static_path_set_precompressed (path, 1 << 3), 1, NULL);
	test_check_unsigned_eq (path->precompressed, CERVER_HTTP_PRECOMPRESSED_GZIP, NULL);
	test_check_unsigned_eq (cerver_http_static_path_set_precompressed (path, CERVER_HTTP_PRECOMPRESSED_NONE), 0, NULL);

	(void) cerver_teardown (cerver);

}

#pragma endregion

// the descriptors that the process has open; the directory has its own while it is read, in every count
static size_t files_test_descriptors (void) {

	size_t count = 0;

	DIR *directory = opendir (FILES_TEST_DESCRIPTORS);
	test_check_ptr (directory);

	if (directory) {
		while (readdir (directory)) count += 1;

		(void) closedir (directory);
	}

	return count;

}

// the descriptors once the connections of before are closed
static size_t files_test_descriptors_settled (void) {

	const struct timespec interval = { 0, FILES_TEST_INTERVAL };

	size_t before = files_test_descriptors ();
	for (size_t wait = 0; wait < FILES_TEST_DESCRIPTOR_WAITS; wait++) {
		(void) nanosleep (&interval, NULL);

		const size_t now = files_test_descriptors ();
		if (now == before) break;

		before = now;
	}

	return before;

}

// the cerver closes the last connections after their responses left
static void files_test_descriptors_check (const size_t before) {

	const struct timespec interval = { 0, FILES_TEST_INTERVAL };

	size_t after = files_test_descriptors ();
	for (size_t wait = 0; (after != before) && (wait < FILES_TEST_DESCRIPTOR_WAITS); wait++) {
		(void) nanosleep (&interval, NULL);

		after = files_test_descriptors ();
	}

	test_check_unsigned_eq (after, before, NULL);

}

// the responses of a connection that sent its requests together, counted by their status lines
static size_t files_test_pipeline (const char *path, const size_t n_requests) {

	char requests[FILES_TEST_REQUEST_SIZE] = { 0 };
	size_t length = 0;
	for (size_t i = 0; i < n_requests; i++) {
		length += (size_t) snprintf (
			requests + length, FILES_TEST_REQUEST_SIZE - length,
			"GET %s HTTP/1.1\r\nHost: localhost\r\n%s\r\n",
			path, ((i + 1) == n_requests) ? "Connection: close\r\n" : ""
		);
	}

	const int fd = files_test_connect ();
	test_check (send (fd, requests, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	char content[FILES_TEST_RESPONSE_SIZE] = { 0 };
	size_t received = 0;
	ssize_t rc = 0;
	while ((rc = recv (fd, content + received, FILES_TEST_RESPONSE_SIZE - 1 - received, 0)) > 0) received += (size_t) rc;
	(void) close (fd);

	size_t responses = 0;
	for (const char *found = strstr (content, "HTTP/1.1 200"); found; found = strstr (found + 1, "HTTP/1.1 200")) {
		test_check (strstr (found, files_test_content) != NULL, "a response of the pipeline has no file");

		responses += 1;
	}

	return responses;

}

// every file that is sent is closed once: after many of them, alone in their connection and together in
// one, and after files that are not there, the process has the descriptors that it had
static void test_files_descriptors (void) {

	FilesTestResponse response;

	// the first response leaves what a cerver keeps from then on
	files_test_request ("GET", "/api/send", "", &response);
	test_check (!strncmp (response.content, "HTTP/1.1 200", 12), "the file was not sent");

	const size_t before = files_test_descriptors_settled ();

	for (size_t round = 0; round < FILES_TEST_DESCRIPTOR_ROUNDS; round++) {
		files_test_request ("GET", "/api/send", "", &response);
		test_check (!strncmp (response.content, "HTTP/1.1 200", 12), "the file was not sent");
		test_check_unsigned_eq (response.body_length, strlen (files_test_content), NULL);
		test_check (!memcmp (response.body, files_test_content, response.body_length), "the body is not the file");

		test_check_unsigned_eq (
			files_test_pipeline ("/api/send", FILES_TEST_DESCRIPTOR_PIPELINE), FILES_TEST_DESCRIPTOR_PIPELINE, NULL
		);

		files_test_request ("GET", "/api/missing", "", &response);
		test_check (!strncmp (response.content, "HTTP/1.1 404", 12), "the file that is not there was answered");

		files_test_request ("HEAD", "/api/send", "", &response);
		test_check (!strncmp (response.content, "HTTP/1.1 200", 12), "the head of the file was not sent");
		test_check_unsigned_eq (response.body_length, 0, NULL);
	}

	files_test_descriptors_check (before);

}

// the video that its connection takes is closed by it, and the one of a response without its bytes by its handler: a
// HEAD, a range that starts after its end and an empty one
static void test_files_descriptors_video (void) {

	FilesTestResponse response;

	files_test_request ("GET", "/api/video", "", &response);
	test_check (!strncmp (response.content, "HTTP/1.1 200", 12), "the video was not sent");

	const size_t before = files_test_descriptors_settled ();

	for (size_t round = 0; round < FILES_TEST_DESCRIPTOR_ROUNDS; round++) {
		files_test_request ("GET", "/api/video", "", &response);
		test_check (!strncmp (response.content, "HTTP/1.1 200", 12), "the video was not sent");
		test_check_unsigned_eq (response.body_length, strlen (files_test_content), NULL);
		test_check (!memcmp (response.body, files_test_content, response.body_length), "the body is not the video");

		files_test_request ("GET", "/api/video", "Range: bytes=4-7\r\n", &response);
		test_check (!strncmp (response.content, "HTTP/1.1 206", 12), "the range of the video was not sent");
		test_check_unsigned_eq (response.body_length, 4, NULL);
		test_check (!memcmp (response.body, files_test_content + 4, 4), "the body is not the range of the video");

		files_test_request ("HEAD", "/api/video", "", &response);
		test_check (!strncmp (response.content, "HTTP/1.1 200", 12), "the head of the video was not sent");
		test_check_unsigned_eq (response.body_length, 0, NULL);

		files_test_request ("GET", "/api/video", "Range: bytes=20-\r\n", &response);
		test_check (!strncmp (response.content, "HTTP/1.1 416", 12), "a range after the end of the video was answered");
		test_check_unsigned_eq (response.body_length, 0, NULL);

		files_test_request ("GET", "/api/video/empty", "", &response);
		test_check (!strncmp (response.content, "HTTP/1.1 200", 12), "the empty video was not answered");
		test_check_unsigned_eq (response.body_length, 0, NULL);
	}

	files_test_descriptors_check (before);

}

void http_tests_files (void) {

	(void) printf ("Testing HTTP files...\n");

	test_run (test_files_settings);
	test_run (test_files_zstd_window);

	files_test_delete ();

	// root can read every file. The user changes while no cerver runs: it sends a signal to all the threads, that ends it
	const uid_t user = geteuid ();
	if (!user) test_check_int_eq (seteuid (FILES_TEST_USER), 0, NULL);

	files_test_create ();

	Cerver *cerver = cerver_create_web ("files-test", FILES_TEST_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, 2);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_not_found_handler (http_cerver);
	test_check_unsigned_eq (cerver_http_add_responses_header_with_name (http_cerver, "Vary", "X-Tenant"), 0, NULL);
	test_check_ptr (cerver_http_static_path_add (http_cerver, FILES_TEST_PLAIN));

	HttpStaticPath *cached = cerver_http_static_path_add (http_cerver, FILES_TEST_CACHED);
	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (cached, FILES_TEST_CACHE_CONTROL), 0, NULL);
	test_check_unsigned_eq (cerver_http_static_path_set_precompressed (cached, CERVER_HTTP_PRECOMPRESSED_GZIP), 0, NULL);

	HttpStaticPath *formats = cerver_http_static_path_add (http_cerver, FILES_TEST_FORMATS);
	test_check_unsigned_eq (cerver_http_static_path_set_precompressed (
		formats, CERVER_HTTP_PRECOMPRESSED_GZIP | CERVER_HTTP_PRECOMPRESSED_BROTLI | CERVER_HTTP_PRECOMPRESSED_ZSTD
	), 0, NULL);

	HttpGroup *root = cerver_http_group_create (http_cerver, "");
	test_check_ptr (cerver_http_group_get (root, "route.html.gz", files_test_route_handler));

	HttpGroup *api = cerver_http_group_create (http_cerver, "api");
	test_check_ptr (cerver_http_group_get (api, "send", files_test_send_handler));
	test_check_ptr (cerver_http_group_get (api, "video", files_test_video_handler));
	test_check_ptr (cerver_http_group_get (api, "video/empty", files_test_empty_video_handler));
	test_check_ptr (cerver_http_group_get (api, "created", files_test_created_handler));
	test_check_ptr (cerver_http_group_get (api, "missing", files_test_missing_handler));

	CerverHttpEndpoint *bodies = cerver_http_group_get (api, "bodies/:status/:kind", files_test_body_handler);
	test_check_ptr (bodies);
	cerver_http_endpoint_set_compression (bodies, true);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, files_test_thread, cerver), 0, NULL);

	test_run (test_files_ranges);
	test_run (test_files_range_keep_alive);
	test_run (test_files_no_body);
	test_run (test_files_own_length);
	test_run (test_files_if_range);
	test_run (test_files_recent);
	test_run (test_files_cache_control);
	test_run (test_files_precompressed);
	test_run (test_files_formats);
	test_run (test_files_descriptors);
	test_run (test_files_descriptors_video);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += FILES_TEST_JOIN_TIMEOUT;
	test_check_int_eq (pthread_timedjoin_np (thread, NULL, &deadline), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	files_test_delete ();

	if (!user) {
		test_check_int_eq (seteuid (user), 0, NULL);

		// the change of user leaves the process as one that others can not trace, and the check of the leaks traces it
		test_check_int_eq (prctl (PR_SET_DUMPABLE, 1), 0, NULL);
	}

	(void) printf ("Done!\n");

}
