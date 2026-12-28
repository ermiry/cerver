#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/headers/fields.h>

#include "cerver/http/clients/reader.h"

// the responses of HTTP/1.1 that the client of requests reads (since 2.1b-28): the first byte says whether the
// request was a HEAD one (its low bit), the second one the size of the pieces in which the rest arrives; the sink
// checks that the head comes once before the data, that nothing comes after the end, and that a response is complete
// only with its end

#define FUZZ_RESPONSE_HEADER_SIZE			2

#define FUZZ_RESPONSE_HEAD_BIT				0x01

#define FUZZ_RESPONSE_MIN_PIECE				1

#define FUZZ_RESPONSE_STATUS_FINAL			200

typedef struct FuzzResponse {

	bool head;
	bool ended;
	unsigned int status;

} FuzzResponse;

static int fuzz_response_on_head (void *data, const unsigned int status, const HttpHeaders *headers, const bool interim) {

	FuzzResponse *response = (FuzzResponse *) data;

	(void) headers;

	// an interim head comes before the final one, and nothing comes after the end
	if (response->head || response->ended) abort ();
	if (interim && (status >= FUZZ_RESPONSE_STATUS_FINAL)) abort ();

	if (!interim) {
		response->head = true;
		response->status = status;
	}

	return 0;

}

static int fuzz_response_on_data (void *data, const u8 *bytes, const size_t length) {

	FuzzResponse *response = (FuzzResponse *) data;

	(void) bytes;

	// the data of a response comes after its head, and never after its end
	if (!response->head || response->ended || !length) abort ();

	return 0;

}

static int fuzz_response_on_trailers (void *data, const HttpHeaders *trailers) {

	FuzzResponse *response = (FuzzResponse *) data;

	(void) trailers;

	if (!response->head || response->ended) abort ();

	return 0;

}

static int fuzz_response_on_end (void *data) {

	FuzzResponse *response = (FuzzResponse *) data;

	if (!response->head || response->ended) abort ();

	response->ended = true;

	return 0;

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < FUZZ_RESPONSE_HEADER_SIZE) return 0;

	FuzzResponse response;
	(void) memset (&response, 0, sizeof (FuzzResponse));

	const HttpRequestClientSink sink = {
		&response, fuzz_response_on_head, fuzz_response_on_data, fuzz_response_on_trailers, fuzz_response_on_end
	};

	HttpRequestClientReader *reader = http_request_client_reader_create (&sink, data[0] & FUZZ_RESPONSE_HEAD_BIT);
	if (!reader) return 0;

	const size_t piece = data[1] ? data[1] : FUZZ_RESPONSE_MIN_PIECE;

	const u8 *bytes = data + FUZZ_RESPONSE_HEADER_SIZE;
	const size_t length = size - FUZZ_RESPONSE_HEADER_SIZE;

	HttpRequestClientReaderError error = HTTP_REQUEST_CLIENT_READER_ERROR_NONE;
	for (size_t offset = 0; (error == HTTP_REQUEST_CLIENT_READER_ERROR_NONE) && (offset < length); offset += piece) {
		const size_t left = length - offset;
		error = http_request_client_reader_feed (reader, (const char *) bytes + offset, (left < piece) ? left : piece);
	}

	if (error == HTTP_REQUEST_CLIENT_READER_ERROR_NONE) (void) http_request_client_reader_finish (reader);

	// a complete response had its head and its end
	const bool complete = http_request_client_reader_is_complete (reader);
	if (complete && (!response.head || !response.ended)) abort ();

	http_request_client_reader_delete (reader);

	return 0;

}
