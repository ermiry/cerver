#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/clients/client.h>
#include "cerver/http/clients/internal.h"
#include <cerver/http/http2/frame.h>
#include <cerver/http/requests/method.h>

// what a server sends to the HTTP/2 of a client that has requests: the first byte of the input has the number of
// requests and whether the server reads, the second one the bytes of each piece, and the rest arrives after its SETTINGS

#define FUZZ_SESSION_REQUESTS			0x0F
#define FUZZ_SESSION_READS				0x10
#define FUZZ_SESSION_ADDS				0x20
#define FUZZ_SESSION_CANCELS			0x40
#define FUZZ_SESSION_OPTIONS			2

#define FUZZ_SESSION_BODY_SIZE			(1 << 17)
#define FUZZ_SESSION_MAX_RESPONSE		(1 << 16)

static const char fuzz_session_body[FUZZ_SESSION_BODY_SIZE];

static const CerverHttpMethod fuzz_session_methods[] = { REQUEST_METHOD_GET, REQUEST_METHOD_POST, REQUEST_METHOD_HEAD };

static void fuzz_session_check (const bool valid) {

	if (!valid) abort ();

}

static void fuzz_session_add (CerverHttpClient *client, HttpClientSession *session, const unsigned int number) {

	if (http_client_session_room (session)) {
		const CerverHttpMethod method = fuzz_session_methods[number % 3];

		CerverHttpClientRequest *request = cerver_http_client_request_create (client, method, "http://localhost/");
		fuzz_session_check (request != NULL);

		if (method == REQUEST_METHOD_POST) {
			(void) cerver_http_client_request_set_body (request, NULL, fuzz_session_body, FUZZ_SESSION_BODY_SIZE);
		}

		http_client_response_start (request);
		http_client_session_add (session, request, 0);
	}

}

static void fuzz_session_read (HttpClientSession *session) {

	size_t length = 0;

	while (http_client_session_output (session, &length)) {
		http_client_session_delivered (session);
		http_client_session_sent (session, length);
	}

}

// every request ends in one way, with its response whole or with its error
static void fuzz_session_take (HttpClientSession *session) {

	CerverHttpClientRequest *request = http_client_session_take (session);

	while (request) {
		const CerverHttpClientResponse *response = &request->response;

		switch (request->stream.end) {
			case HTTP_CLIENT_STREAM_END_DONE:
				fuzz_session_check (response->complete && (cerver_http_client_response_status (response) >= 200));
				fuzz_session_check (cerver_http_client_response_body (response).length <= FUZZ_SESSION_MAX_RESPONSE);
				break;

			case HTTP_CLIENT_STREAM_END_FAILED:
				fuzz_session_check (response->error != CERVER_HTTP_CLIENT_ERROR_NONE);
				break;

			// what its server answered is never sent again
			case HTTP_CLIENT_STREAM_END_REFUSED:
			case HTTP_CLIENT_STREAM_END_UNPROCESSED:
				fuzz_session_check (!request->stream.answered);
				break;

			default: abort ();
		}

		cerver_http_client_request_delete (request);
		request = http_client_session_take (session);
	}

}

static void fuzz_session_invariants (const HttpClientSession *session) {

	const u64 window = (u64) session->receive_window + session->unacknowledged;

	fuzz_session_check (session->streams.count <= HTTP_CLIENT_SESSION_STREAMS);
	fuzz_session_check (session->failed || (window == HTTP_CLIENT_SESSION_WINDOW));
	fuzz_session_check (!session->failed || !session->streams.count);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < FUZZ_SESSION_OPTIONS) return 0;

	const uint8_t options = data[0];
	const size_t piece = (size_t) data[1] + 1;

	static CerverHttpClient client;
	client.http2 = CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE;
	client.max_response_size = FUZZ_SESSION_MAX_RESPONSE;

	HttpClientSession *session = http_client_session_create (0);
	fuzz_session_check (session != NULL);

	const uint8_t settings[HTTP2_FRAME_HEADER_SIZE] = { 0, 0, 0, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, 0, 0, 0 };
	http_client_session_received (session, settings, sizeof (settings), 0);

	unsigned int number = 0;
	while (number < (unsigned int) (options & FUZZ_SESSION_REQUESTS)) fuzz_session_add (&client, session, number++);

	fuzz_session_read (session);

	for (size_t offset = FUZZ_SESSION_OPTIONS; offset < size; offset += piece) {
		const size_t left = size - offset;

		http_client_session_received (session, data + offset, (left < piece) ? left : piece, 0);

		if ((options & FUZZ_SESSION_CANCELS) && session->streams.first) {
			CerverHttpClientRequest *request = session->streams.first;

			(void) http_client_session_cancel (session, request);
			cerver_http_client_request_delete (request);
		}

		fuzz_session_take (session);
		fuzz_session_invariants (session);

		if (options & FUZZ_SESSION_ADDS) fuzz_session_add (&client, session, number++);
		if (options & FUZZ_SESSION_READS) fuzz_session_read (session);
	}

	http_client_session_closed (session, 0);
	fuzz_session_take (session);

	http_client_session_delete (session);

	return 0;

}
