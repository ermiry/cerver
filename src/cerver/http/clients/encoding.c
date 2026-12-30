#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>

#include "cerver/types/types.h"

#include "cerver/compression/gzip.h"
#include "cerver/compression/inflate.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/requests/method.h"

// the body of a response that its server compressed because its client asked for it: it is decompressed while it
// arrives, before it goes to the memory of the response or to the handler of its pieces

#define HTTP_CLIENT_CONTENT_ENCODING_NAME		"Content-Encoding"

#define HTTP_CLIENT_ENCODING_GZIP				"gzip"
// the name that it had in HTTP/1.0 (RFC 9110 section 8.4.1.3)
#define HTTP_CLIENT_ENCODING_OLD_GZIP			"x-gzip"

// the bytes that are decompressed at once
#define HTTP_CLIENT_PLAIN_SIZE					(1 << 14)

bool http_client_encoding_begin (CerverHttpClientRequest *request) {

	bool ready = true;

	if (request->gzip && (request->method != REQUEST_METHOD_HEAD)) {
		CerverHttpClientResponse *response = &request->response;

		const CerverHttpView encoding = cerver_http_client_response_header (response, HTTP_CLIENT_CONTENT_ENCODING_NAME);

		// any other coding, that nobody asked for, is given as it is
		const bool compressed = encoding.length
			&& (!strcasecmp (encoding.data, HTTP_CLIENT_ENCODING_GZIP) || !strcasecmp (encoding.data, HTTP_CLIENT_ENCODING_OLD_GZIP));

		if (compressed) {
			response->gzip = cerver_gzip_inflate_create ();

			if (!response->gzip) {
				http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_MEMORY, 0);

				ready = false;
			}
		}
	}

	return ready;

}

bool http_client_encoding_piece (CerverHttpClientRequest *request, const char *piece, const size_t length) {

	CerverHttpClientResponse *response = &request->response;

	u8 plain[HTTP_CLIENT_PLAIN_SIZE];

	const u8 *input = (const u8 *) piece;
	size_t left = length;

	bool taken = true;
	bool reading = true;
	while (taken && reading) {
		// a body can have many members, one after the other (RFC 1952 section 2.2)
		if (response->gzip_ended) {
			cerver_gzip_inflate_reset (response->gzip);

			response->gzip_ended = false;
		}

		size_t produced = 0;
		const CerverInflateResult result = cerver_gzip_inflate_run (
			response->gzip, &input, &left, plain, sizeof (plain), &produced
		);

		response->gzip_started = true;

		if (produced) taken = http_client_response_plain (request, (const char *) plain, produced);

		switch (result) {
			case CERVER_INFLATE_RESULT_OK:
				reading = left || (produced == sizeof (plain));
				break;

			case CERVER_INFLATE_RESULT_END:
				response->gzip_ended = true;
				reading = (left > 0);
				break;

			default:
				if (taken) {
					http_client_request_error (
						request, (result == CERVER_INFLATE_RESULT_MEMORY) ?
							CERVER_HTTP_CLIENT_ERROR_MEMORY : CERVER_HTTP_CLIENT_ERROR_ENCODING, 0
					);
				}

				taken = false;
				break;
		}
	}

	return taken;

}

bool http_client_encoding_end (CerverHttpClientRequest *request) {

	const CerverHttpClientResponse *response = &request->response;

	// a response without a body has nothing to decompress, whatever its head says
	const bool whole = !response->gzip || !response->gzip_started || response->gzip_ended;

	if (!whole) http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_ENCODING, 0);

	return whole;

}
