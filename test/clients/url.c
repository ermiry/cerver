#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/requests/url.h>

#include "../test.h"
#include "clients.h"

// a url whose host and target fill their buffers, one more byte of each is rejected
#define URL_TEST_LONG_SIZE			(HTTP_URL_TARGET_SIZE + HTTP_URL_HOST_SIZE)

#define URL_TEST_AUTHORITY_SIZE		(HTTP_URL_HOST_SIZE + 8)

static void url_test_check (
	const char *text, const HttpUrlScheme scheme, const char *host, const u16 port, const char *target
) {

	HttpUrl url;
	test_check_unsigned_eq (http_url_parse (&url, text), 0, text);

	test_check_unsigned_eq (url.scheme, scheme, text);
	test_check_str_eq (url.host, host, text);
	test_check_unsigned_eq (url.port, port, text);
	test_check_str_eq (url.target, target, text);

}

static void url_test_rejected (const char *text) {

	HttpUrl url;
	(void) memset (&url, 0, sizeof (HttpUrl));
	url.port = 1;

	test_check_unsigned_eq (http_url_parse (&url, text), 1, text);

	// a url that is rejected does not change the one of the caller
	test_check_unsigned_eq (url.port, 1, text);

}

static void test_url_parse (void) {

	url_test_check ("http://example.com", HTTP_URL_SCHEME_HTTP, "example.com", 80, "/");
	url_test_check ("https://example.com/", HTTP_URL_SCHEME_HTTPS, "example.com", 443, "/");
	url_test_check ("HTTPS://Example.com:8443/a/b?c=d&e", HTTP_URL_SCHEME_HTTPS, "Example.com", 8443, "/a/b?c=d&e");
	url_test_check ("ws://127.0.0.1:7000/chat", HTTP_URL_SCHEME_WS, "127.0.0.1", 7000, "/chat");
	url_test_check ("wss://host?room=1", HTTP_URL_SCHEME_WSS, "host", 443, "/?room=1");
	url_test_check ("http://[::1]:8080/x", HTTP_URL_SCHEME_HTTP, "::1", 8080, "/x");
	url_test_check ("http://[fe80::1]", HTTP_URL_SCHEME_HTTP, "fe80::1", 80, "/");

	HttpUrl url;
	test_check_unsigned_eq (http_url_parse (&url, "http://[::1]:8080/x"), 0, NULL);
	test_check (url.ipv6, "a host in brackets is an IPv6");
	test_check (url.has_port, "the url had a port");
	test_check (url.secure == false, NULL);

	test_check_unsigned_eq (http_url_parse (&url, "https://a"), 0, NULL);
	test_check (url.secure, "an https:// url uses TLS");
	test_check (!url.has_port, "the url did not have a port");

}

static void test_url_rejected (void) {

	url_test_rejected (NULL);
	url_test_rejected ("");
	url_test_rejected ("example.com");
	url_test_rejected ("ftp://example.com");
	url_test_rejected ("http://");
	url_test_rejected ("http:///path");
	url_test_rejected ("http://host:");
	url_test_rejected ("http://host:0");
	url_test_rejected ("http://host:65536");
	url_test_rejected ("http://host:80a");
	url_test_rejected ("http://host:-1");
	url_test_rejected ("http://host/a#fragment");
	url_test_rejected ("http://user@host/");
	url_test_rejected ("http://host/a b");
	url_test_rejected ("http://host/a\r\nX: y");
	url_test_rejected ("http://[::1/");
	url_test_rejected ("http://[]/");
	url_test_rejected ("http://[::1]x/");

	test_check_unsigned_eq (http_url_parse (NULL, "http://host"), 1, NULL);

}

// the target of a url without a path: its query, of a length with its '?'
static void url_test_query_fill (char *text, const size_t length) {

	(void) strcpy (text, "http://h?");

	const size_t start = strlen (text);
	(void) memset (text + start, 'q', length - 1);
	text[start + length - 1] = '\0';

}

// a query without a path has a '/' before it in the target, that also has to fit
static void test_url_query_limits (void) {

	static char text[URL_TEST_LONG_SIZE + HTTP_URL_HOST_SIZE];

	url_test_query_fill (text, HTTP_URL_TARGET_SIZE - 2);

	HttpUrl url;
	test_check_unsigned_eq (http_url_parse (&url, text), 0, NULL);
	test_check_unsigned_eq (strlen (url.target), HTTP_URL_TARGET_SIZE - 1, NULL);
	test_check (!strncmp (url.target, "/?q", strlen ("/?q")), "the target starts with its path");

	for (size_t length = HTTP_URL_TARGET_SIZE - 1; length <= HTTP_URL_TARGET_SIZE; length++) {
		url_test_query_fill (text, length);
		url_test_rejected (text);
	}

	// a url with a fragment is rejected with any length
	for (size_t length = HTTP_URL_TARGET_SIZE - 2; length <= HTTP_URL_TARGET_SIZE; length++) {
		url_test_query_fill (text, length);
		(void) strcat (text, "#f");
		url_test_rejected (text);
	}

}

static void test_url_limits (void) {

	static char text[URL_TEST_LONG_SIZE + HTTP_URL_HOST_SIZE];
	HttpUrl url;

	// a host of HTTP_URL_HOST_SIZE - 1 bytes fits, one more does not
	(void) strcpy (text, "http://");
	(void) memset (text + strlen (text), 'h', HTTP_URL_HOST_SIZE - 1);
	text[strlen ("http://") + HTTP_URL_HOST_SIZE - 1] = '\0';
	test_check_unsigned_eq (http_url_parse (&url, text), 0, NULL);
	test_check_unsigned_eq (strlen (url.host), HTTP_URL_HOST_SIZE - 1, NULL);

	(void) strcat (text, "h");
	test_check_unsigned_eq (http_url_parse (&url, text), 1, NULL);

	// a target of HTTP_URL_TARGET_SIZE - 1 bytes fits, one more does not
	(void) strcpy (text, "http://h/");
	(void) memset (text + strlen (text), 't', HTTP_URL_TARGET_SIZE - 2);
	text[strlen ("http://h/") + HTTP_URL_TARGET_SIZE - 2] = '\0';
	test_check_unsigned_eq (http_url_parse (&url, text), 0, NULL);
	test_check_unsigned_eq (strlen (url.target), HTTP_URL_TARGET_SIZE - 1, NULL);

	(void) strcat (text, "t");
	test_check_unsigned_eq (http_url_parse (&url, text), 1, NULL);

}

static void test_url_authority (void) {

	char authority[URL_TEST_AUTHORITY_SIZE];
	HttpUrl url;

	test_check_unsigned_eq (http_url_parse (&url, "http://host/"), 0, NULL);
	test_check_unsigned_eq (http_url_authority (&url, authority, sizeof (authority)), strlen ("host"), NULL);
	test_check_str_eq (authority, "host", NULL);

	// the port of the scheme is not written
	test_check_unsigned_eq (http_url_parse (&url, "https://host:443/"), 0, NULL);
	(void) http_url_authority (&url, authority, sizeof (authority));
	test_check_str_eq (authority, "host", NULL);

	test_check_unsigned_eq (http_url_parse (&url, "http://host:8080/"), 0, NULL);
	(void) http_url_authority (&url, authority, sizeof (authority));
	test_check_str_eq (authority, "host:8080", NULL);

	test_check_unsigned_eq (http_url_parse (&url, "http://[::1]/"), 0, NULL);
	(void) http_url_authority (&url, authority, sizeof (authority));
	test_check_str_eq (authority, "[::1]", NULL);

	test_check_unsigned_eq (http_url_parse (&url, "http://[::1]:9000/"), 0, NULL);
	(void) http_url_authority (&url, authority, sizeof (authority));
	test_check_str_eq (authority, "[::1]:9000", NULL);

	// it does not fit
	test_check_unsigned_eq (http_url_authority (&url, authority, strlen ("[::1]:9000")), 0, NULL);
	test_check_unsigned_eq (http_url_authority (NULL, authority, sizeof (authority)), 0, NULL);
	test_check_unsigned_eq (http_url_authority (&url, NULL, sizeof (authority)), 0, NULL);

}

static void test_url_scheme_strings (void) {

	test_check_str_eq (http_url_scheme_to_string (HTTP_URL_SCHEME_HTTP), "Http", NULL);
	test_check_str_eq (http_url_scheme_to_string (HTTP_URL_SCHEME_WSS), "Wss", NULL);
	test_check_str_eq (http_url_scheme_to_string ((HttpUrlScheme) 99), "None", NULL);

}

void clients_tests_url (void) {

	(void) printf ("Testing the urls of the clients...\n");

	test_run (test_url_parse);
	test_run (test_url_rejected);
	test_run (test_url_limits);
	test_run (test_url_query_limits);
	test_run (test_url_authority);
	test_run (test_url_scheme_strings);

	(void) printf ("Done!\n");

}
