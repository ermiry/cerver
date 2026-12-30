#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/http/gateway/internal.h"

#include "../../test.h"

#include "gateway.h"

static const char *test_plain_paths[] = {
	"/", "/api", "/api/", "/api/items/5", "/a.b", "/.well-known/x", "/...", "/a..b", "/..a", "/a..",
	"/caf%C3%A9", "/a%3Bb", "/a%20b", "/100%25", "/%252F", "/a+b", "/a:b@c,d=e&f'(g)*!$", "/~user/-_", "/\xc3\xa9",
	"/\xc3%A9", "/%E2%82%AC/x", "/\xf0\x9f\x98\x80"
};

static const char *test_changed_paths[] = {
	"", "api", "*", "http://other/api", "//", "//a", "/a//b", "/a//", "/.", "/..", "/./a", "/../a",
	"/a/.", "/a/..", "/a/../b",
	"/a/./b", "/..;/a", "/a/..;x=1/b", "/.;/a", "/;/a", "/a/;x", "/a\\b", "/a\\..\\b", "/a b", "/a\tb", "/a\x7f", "/a\x01",
	"/a#b", "/a%2Fb", "/a%2fb", "/a%5Cb", "/a%5cb", "/%2e%2e/a", "/%2E./a", "/.%2e/a", "/a%2ejson", "/a%00",
	"/a%0d%0aX", "/a%09",
	"/a%7f", "/a%7F", "/a%", "/a%2", "/a%zz",
	"/a;v=1/b", "/admin;x", "/%61dmin", "/a%2Db", "/a%5f",
	"/%7Euser", "/%c0%ae", "/%E0%80%AE", "/%F0%80%80%AE", "/\xc0\xae", "/\xe0%80\xae/a", "/%F5", "/%E9", "/caf%C3/x",
	"/%C3", "/\xc3", "/%C3a", "/%ED%A0%80", "/%F4%90%80%80", "/a%2/b", "/a%/bc", "/%u002e"
};

// the bytes of a failure are printed: they are an array in the tests
static void path_check (const bool expected, const char *bytes) {

	test_check (expected, bytes);

}

static void test_gateway_paths (void) {

	for (size_t idx = 0; idx < (sizeof (test_plain_paths) / sizeof (char *)); idx++) {
		const char *path = test_plain_paths[idx];

		test_check (http_gateway_path_is_plain (path, strlen (path)), path);
	}

	for (size_t idx = 0; idx < (sizeof (test_changed_paths) / sizeof (char *)); idx++) {
		test_check (
			!http_gateway_path_is_plain (test_changed_paths[idx], strlen (test_changed_paths[idx])), test_changed_paths[idx]
		);
	}

	test_check_false (http_gateway_path_is_plain (NULL, 0));

	// a '\0' inside of the path, and an escape that ends out of it
	test_check_false (http_gateway_path_is_plain ("/a\0b", 4));
	test_check_false (http_gateway_path_is_plain ("/a%20", 4));
	test_check_true (http_gateway_path_is_plain ("/a%20", 5));

}

static const char upper_digits[] = { "0123456789ABCDEF" };

// every escape, in the two cases of its digits: only what can not change a path passes
static void test_gateway_path_escapes (void) {

	static const char digits[] = { "0123456789abcdef" };

	for (unsigned int byte = 0; byte < 256; byte++) {
		const char lower[] = { '/', 'a', '%', digits[byte >> 4], digits[byte & 15], 'b' };
		const char upper[] = { '/', 'a', '%', upper_digits[byte >> 4], upper_digits[byte & 15], 'b' };

		const bool unreserved = ((byte >= '0') && (byte <= '9')) || ((byte >= 'A') && (byte <= 'Z'))
			|| ((byte >= 'a') && (byte <= 'z')) || (byte == '-') || (byte == '.') || (byte == '_') || (byte == '~');
		const bool plain = (byte >= 0x20) && (byte < 0x7f) && (byte != '/') && (byte != '\\') && !unreserved;

		path_check (http_gateway_path_is_plain (lower, sizeof (lower)) == plain, lower);
		path_check (http_gateway_path_is_plain (upper, sizeof (upper)) == plain, upper);
	}

}

static bool path_characters_plain (const unsigned char *bytes, const size_t length) {

	char escaped[16] = { 0 };
	char raw[8] = { '/' };

	(void) memcpy (raw + 1, bytes, length);

	size_t written = 0;
	escaped[written++] = '/';
	for (size_t idx = 0; idx < length; idx++) {
		escaped[written++] = '%';
		escaped[written++] = upper_digits[bytes[idx] >> 4];
		escaped[written++] = upper_digits[bytes[idx] & 15];
	}

	const bool plain = http_gateway_path_is_plain (raw, length + 1);

	test_check_true (http_gateway_path_is_plain (escaped, written) == plain);

	return plain;

}

// how many forms of each length pass, as they are and in escapes: the ones of UTF-8, and no other
static void test_gateway_path_characters (void) {

	static const unsigned char edges[] = { 0x80, 0x8f, 0xbf, 0xc0, 0xff };

	unsigned int two = 0, three = 0, four = 0;

	for (unsigned int first = 0x80; first < 256; first++) {
		for (unsigned int second = 0x80; second < 256; second++) {
			const unsigned char bytes[] = { (unsigned char) first, (unsigned char) second };

			two += path_characters_plain (bytes, sizeof (bytes));

			for (unsigned int third = 0x80; (first >= 0xe0) && (third < 256); third++) {
				const unsigned char more[] = { (unsigned char) first, (unsigned char) second, (unsigned char) third };

				three += path_characters_plain (more, sizeof (more));
			}

			for (size_t idx = 0; idx < (sizeof (edges) * sizeof (edges)); idx++) {
				const unsigned char all[] = {
					(unsigned char) first, (unsigned char) second,
					edges[idx / sizeof (edges)], edges[idx % sizeof (edges)]
				};

				four += (first >= 0xe0) && path_characters_plain (all, sizeof (all));
			}
		}
	}

	// U+0080 to U+07FF; U+0800 to U+FFFF without the surrogates; the ones of 256 pairs with the 3 edges that go on
	test_check_unsigned_eq (two, 1920, NULL);
	test_check_unsigned_eq (three, 61440, NULL);
	test_check_unsigned_eq (four, 256 * 3 * 3, NULL);

}

static void test_gateway_query (void) {

	test_check_true (http_gateway_query_is_plain ("", 0));
	test_check_true (http_gateway_query_is_plain ("a=1&b=../../c&d=%2F%00//", 24));

	test_check_false (http_gateway_query_is_plain ("a b", 3));
	test_check_false (http_gateway_query_is_plain ("a\r\nX: 1", 7));
	test_check_false (http_gateway_query_is_plain ("a#b", 3));
	test_check_false (http_gateway_query_is_plain ("a\0b", 3));

}

void http_tests_gateway_path (void) {

	test_gateway_paths ();

	test_gateway_path_escapes ();

	test_gateway_path_characters ();

	test_gateway_query ();

}
