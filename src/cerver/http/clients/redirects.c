#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/requests/method.h"

// a request whose response is a redirection, of a client that follows them: the place that it says is looked at with
// its head, the rest of the response is thrown away, and the request is sent again when it ended

#define HTTP_CLIENT_LOCATION_NAME				"Location"

#define HTTP_CLIENT_STATUS_MOVED				301
#define HTTP_CLIENT_STATUS_FOUND				302
#define HTTP_CLIENT_STATUS_SEE_OTHER			303
#define HTTP_CLIENT_STATUS_TEMPORARY			307
#define HTTP_CLIENT_STATUS_PERMANENT			308

#define HTTP_CLIENT_SCHEME_CHARACTERS			"+-."
#define HTTP_CLIENT_SCHEME_END					':'

static const char *http_client_authority_start = { "//" };
#define HTTP_CLIENT_AUTHORITY_START_LENGTH		2

#define HTTP_CLIENT_PATH_START					'/'
#define HTTP_CLIENT_QUERY_START					'?'
#define HTTP_CLIENT_USER_END					'@'

// what ends the path of a url, and what ends the part of it that is sent
static const char *http_client_path_ends = { "?#" };
static const char *http_client_url_ends = { "#" };

// the headers that are only for the server that the request was made for
static const char *http_client_private_headers[] = {
	"Authorization", "Proxy-Authorization", "Cookie"
};

#define HTTP_CLIENT_PRIVATE_HEADERS				(sizeof (http_client_private_headers) / sizeof (const char *))

// the headers that say something of a body that is not sent anymore
static const char *http_client_body_headers[] = {
	"Content-Digest", "Content-Encoding", "Content-Language", "Content-Location", "Content-MD5", "Content-Range",
	"Digest", "Expect", "Last-Modified", "Repr-Digest", "Trailer"
};

#define HTTP_CLIENT_BODY_HEADERS				(sizeof (http_client_body_headers) / sizeof (const char *))

#pragma region url

// a segment of a path, with the '/' before it, is one of the ones that are not part of it
static bool http_client_segment_is (const char *segment, const size_t length, const char *dots) {

	return (length == strlen (dots)) && !memcmp (segment, dots, length);

}

// removes the "." and the ".." of a path, that goes on with its query (RFC 3986 section 5.2.4)
static void http_client_path_normalize (char *path) {

	const char *read = path;
	char *write = path;

	while (*read == HTTP_CLIENT_PATH_START) {
		const size_t length = 1 + strcspn (read + 1, "/?");

		const bool same = http_client_segment_is (read, length, "/.");
		const bool parent = http_client_segment_is (read, length, "/..");

		if (parent) {
			bool removed = false;
			while ((write > path) && !removed) {
				write -= 1;
				removed = (*write == HTTP_CLIENT_PATH_START);
			}
		}

		if (!same && !parent) {
			(void) memmove (write, read, length);
			write += length;
		}

		read += length;

		// what they leave at the end is a directory
		if ((same || parent) && (*read != HTTP_CLIENT_PATH_START)) *write++ = HTTP_CLIENT_PATH_START;
	}

	(void) memmove (write, read, strlen (read) + 1);

}

// the characters of a scheme before a ':'
static bool http_client_location_has_scheme (const char *location) {

	const char *ch = location;
	while (isalnum ((unsigned char) *ch) || (*ch && strchr (HTTP_CLIENT_SCHEME_CHARACTERS, *ch))) ch += 1;

	return (ch > location) && (*ch == HTTP_CLIENT_SCHEME_END);

}

// the bytes of the target of a request that go before a location that is relative to it
static size_t http_client_location_base (const CerverHttpClientRequest *request, const char *location) {

	size_t length = 0;

	const size_t path_length = strcspn (request->target, http_client_path_ends);

	if (*location == HTTP_CLIENT_QUERY_START) {
		length = path_length;
	}

	// only a fragment: it is the same place
	else if (strchr (http_client_url_ends, *location)) {
		length = strlen (request->target);
	}

	else if (*location != HTTP_CLIENT_PATH_START) {
		length = path_length;
		while (length && (request->target[length - 1] != HTTP_CLIENT_PATH_START)) length -= 1;
	}

	return length;

}

// the url that a location means for a request (RFC 3986 section 5.2), NULL without memory. The fragment is not sent
static char *http_client_location_url (const CerverHttpClientRequest *request, const char *location) {

	const int location_length = (int) strcspn (location, http_client_url_ends);
	const char *scheme = request->secure ? CERVER_HTTP_CLIENT_SECURE_SCHEME : CERVER_HTTP_CLIENT_SCHEME;

	char host[HTTP_CLIENT_HOST_HEADER_SIZE] = { 0 };
	http_client_request_host_header (request, host);

	const size_t size = strlen (scheme) + strlen (host) + strlen (request->target) + (size_t) location_length + 2;

	char *url = (char *) malloc (size);
	if (url) {
		if (http_client_location_has_scheme (location)) {
			(void) snprintf (url, size, "%.*s", location_length, location);
		}

		// the scheme has the two slashes
		else if (!strncmp (location, http_client_authority_start, HTTP_CLIENT_AUTHORITY_START_LENGTH)) {
			(void) snprintf (
				url, size, "%s%.*s", scheme, location_length - HTTP_CLIENT_AUTHORITY_START_LENGTH,
				location + HTTP_CLIENT_AUTHORITY_START_LENGTH
			);
		}

		else {
			const int start = snprintf (url, size, "%s%s", scheme, host);

			(void) snprintf (
				url + start, size - (size_t) start, "%.*s%.*s",
				(int) http_client_location_base (request, location), request->target, location_length, location
			);

			http_client_path_normalize (url + start);
		}
	}

	return url;

}

#pragma endregion

#pragma region decide

static bool http_client_status_is_redirection (const unsigned int status) {

	return (status == HTTP_CLIENT_STATUS_MOVED) || (status == HTTP_CLIENT_STATUS_FOUND)
		|| (status == HTTP_CLIENT_STATUS_SEE_OTHER)
		|| (status == HTTP_CLIENT_STATUS_TEMPORARY) || (status == HTTP_CLIENT_STATUS_PERMANENT);

}

// a 303 is always asked for with a GET, and a POST that was moved too: it is what every browser does. The other ones
// keep their method and their body (RFC 9110 section 15.4)
static CerverHttpMethod http_client_redirect_method (const CerverHttpClientRequest *request, const unsigned int status) {

	CerverHttpMethod method = request->method;

	const bool moved = (status == HTTP_CLIENT_STATUS_MOVED) || (status == HTTP_CLIENT_STATUS_FOUND);

	if ((status == HTTP_CLIENT_STATUS_SEE_OTHER) && (method != REQUEST_METHOD_HEAD)) method = REQUEST_METHOD_GET;
	else if (moved && (method == REQUEST_METHOD_POST)) method = REQUEST_METHOD_GET;

	return method;

}

// a 303 is the place of another thing: also a GET that had a body asks for it without one
static bool http_client_redirect_drops_body (
	const CerverHttpClientRequest *request, const unsigned int status, const CerverHttpMethod method
) {

	return (status == HTTP_CLIENT_STATUS_SEE_OTHER) || (method != request->method);

}

// where a request goes next, NULL for a place that is not followed: one that is not http nor https, one with a user,
// and one in clear text for a request that was made with TLS
static CerverHttpClientRequest *http_client_redirect_next (
	const CerverHttpClientRequest *request, const char *url, const CerverHttpMethod method
) {

	CerverHttpClientRequest *next = cerver_http_client_request_create (request->client, method, url);

	const bool refused = next && ((request->secure && !next->secure) || strchr (next->host, HTTP_CLIENT_USER_END));

	if (refused) {
		cerver_http_client_request_delete (next);
		next = NULL;
	}

	return next;

}

bool http_client_redirect_take (CerverHttpClientRequest *request) {

	const unsigned int max_redirects = request->client->max_redirects;
	const unsigned int status = cerver_http_client_response_status (&request->response);

	bool taken = true;

	if (max_redirects && http_client_status_is_redirection (status)) {
		const CerverHttpView location = cerver_http_client_response_header (&request->response, HTTP_CLIENT_LOCATION_NAME);
		const CerverHttpMethod method = http_client_redirect_method (request, status);

		// the bytes of a body in pieces are not here to be sent again
		const bool gone = request->parts.used && !http_client_redirect_drops_body (request, status, method);

		const bool followed = location.length && !gone;

		char *url = followed ? http_client_location_url (request, location.data) : NULL;

		CerverHttpClientRequest *next = url ? http_client_redirect_next (request, url, method) : NULL;

		free (url);

		if (followed && !url) {
			http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_MEMORY, 0);

			taken = false;
		}

		else if (next && (request->n_redirects >= max_redirects)) {
			http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_REDIRECTS, 0);

			cerver_http_client_request_delete (next);

			taken = false;
		}

		else {
			request->next = next;
		}
	}

	return taken;

}

bool http_client_redirect_skip (CerverHttpClientRequest *request, const size_t length) {

	const bool fits = length <= (request->client->max_response_size - request->skipped);

	if (fits) request->skipped += length;
	else http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_SIZE, 0);

	return fits;

}

#pragma endregion

#pragma region follow

static void http_client_redirect_forget (
	CerverHttpClientRequest *request, const char *const *names, const size_t count
) {

	size_t kept = 0;
	size_t offset = 0;
	size_t start = 0;
	HttpClientHeader header = { NULL, 0, NULL, 0 };

	while (http_client_request_header_next (request, &offset, &header)) {
		bool forgotten = false;
		for (size_t idx = 0; !forgotten && (idx < count); idx++) {
			forgotten = (header.name_length == strlen (names[idx]))
				&& !strncasecmp (header.name, names[idx], header.name_length);
		}

		if (!forgotten) {
			(void) memmove (request->headers + kept, request->headers + start, offset - start);
			kept += offset - start;
		}

		start = offset;
	}

	request->headers_length = kept;

}

// the request has no body anymore: what is written of one in pieces is not taken. Its memory stays until the request
// ends, the backend can still read it
static void http_client_redirect_forget_body (CerverHttpClientRequest *request) {

	http_client_redirect_forget (request, http_client_body_headers, HTTP_CLIENT_BODY_HEADERS);

	free (request->content_type);
	request->content_type = NULL;

	free (request->body);
	request->body = NULL;
	request->body_length = 0;
	request->has_body = false;

	// nothing of what it sends now was taken: it can be sent again
	request->parts.taken = false;

	(void) pthread_mutex_lock (&request->mutex);

	request->parts.used = false;
	request->parts.ended = true;

	// who waited for it to drain is only told that a write fails
	request->parts.full = false;

	request->asked &= ~((unsigned int) HTTP_CLIENT_ASK_WRITE | (unsigned int) HTTP_CLIENT_ASK_BROKEN);

	(void) pthread_mutex_unlock (&request->mutex);

}

// the destination of a request is the one of the next one
static void http_client_redirect_move (CerverHttpClientRequest *request, CerverHttpClientRequest *next) {

	(void) memcpy (request->host, next->host, sizeof (request->host));
	(void) memcpy (request->destination, next->destination, sizeof (request->destination));
	(void) memcpy (request->addresses, next->addresses, sizeof (request->addresses));

	request->ipv6 = next->ipv6;
	request->port = next->port;
	request->secure = next->secure;
	request->n_addresses = next->n_addresses;
	request->next_address = 0;
	request->resolve_code = 0;

	char *target = request->target;
	request->target = next->target;
	next->target = target;

}

u8 http_client_redirect_follow (CerverHttpClientRequest *request) {

	CerverHttpClientRequest *next = request->next;
	request->next = NULL;

	// other server, other port or other scheme: what the request had for the first one is not told to it
	if (strcasecmp (request->destination, next->destination)) {
		http_client_redirect_forget (request, http_client_private_headers, HTTP_CLIENT_PRIVATE_HEADERS);

		free (request->host_header);
		request->host_header = NULL;
	}

	const unsigned int status = cerver_http_client_response_status (&request->response);

	if (http_client_redirect_drops_body (request, status, next->method)) http_client_redirect_forget_body (request);

	request->method = next->method;

	http_client_redirect_move (request, next);

	cerver_http_client_request_delete (next);

	request->n_redirects += 1;
	request->skipped = 0;

	request->retried = false;
	request->stalled = false;
	request->n_repeats = 0;
	request->n_refusals = 0;
	request->arrival = 0;

	request->sent = 0;
	request->encrypted = 0;

	free (request->output);
	request->output = NULL;
	request->sending = NULL;
	request->output_length = 0;

	http_client_response_end (&request->response);
	(void) memset (&request->response, 0, sizeof (CerverHttpClientResponse));

	return http_client_request_prepare (request);

}

#pragma endregion
