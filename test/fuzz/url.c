#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/requests/url.h>

// the percent-decoding of a whole value (query and urlencoded bodies) and of a path segment, and the parts of an
// absolute url (since 2.1b-28): a url that is taken has a host and a target that end with '\0' inside their
// buffers, a target that starts with '/', a port, and an authority that fits its buffer

#define FUZZ_URL_AUTHORITY_SIZE			(HTTP_URL_HOST_SIZE + 8)

static const char fuzz_url_path_start = '/';

static void fuzz_url_parse (const char *value) {

	HttpUrl url;
	if (http_url_parse (&url, value)) return;

	if (!memchr (url.host, '\0', HTTP_URL_HOST_SIZE) || !url.host[0]) abort ();
	if (!memchr (url.target, '\0', HTTP_URL_TARGET_SIZE) || (url.target[0] != fuzz_url_path_start)) abort ();
	if (!url.port) abort ();

	char authority[FUZZ_URL_AUTHORITY_SIZE];
	const size_t length = http_url_authority (&url, authority, sizeof (authority));
	if (!length || (length != strlen (authority))) abort ();

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	char *value = (char *) malloc (size + 1);
	if (!value) return 0;

	(void) memcpy (value, data, size);
	value[size] = '\0';

	char *decoded = http_url_decode (value);
	free (decoded);

	fuzz_url_parse (value);

	// a destination of the exact size, a path segment never grows when it is decoded
	char *segment = (char *) malloc (size ? size : 1);
	if (segment) {
		const size_t decoded_len = http_url_decode_path (segment, (const char *) data, size);
		if (decoded_len > size) abort ();

		free (segment);
	}

	free (value);

	return 0;

}
