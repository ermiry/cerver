#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/headers/fields.h>
#include <cerver/http/http2/bridge.h>

// the responses of HTTP/1.1 that the client of requests reads (since 2.1b-28): the first byte says whether the
// request was a HEAD one (its low bit) and whether it was the extended CONNECT of a WebSocket (its second bit), the
// second one the size of the pieces in which the rest arrives; the sink checks that the head comes once before the
// data, that nothing comes after the end, and that only the 101 of a WebSocket is complete without its end

#define FUZZ_RESPONSE_HEADER_SIZE			2

#define FUZZ_RESPONSE_HEAD_BIT				0x01
#define FUZZ_RESPONSE_TUNNEL_BIT			0x02

#define FUZZ_RESPONSE_MIN_PIECE				1

#define FUZZ_RESPONSE_STATUS_FINAL			200

typedef struct FuzzResponse {

	bool tunnel;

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
	response.tunnel = (data[0] & FUZZ_RESPONSE_TUNNEL_BIT);

	const Http2ResponseSink sink = {
		&response, fuzz_response_on_head, fuzz_response_on_data, fuzz_response_on_trailers, fuzz_response_on_end
	};

	Http2ResponseReader *reader = http2_response_reader_create (&sink, data[0] & FUZZ_RESPONSE_HEAD_BIT);
	if (!reader) return 0;

	if (response.tunnel) http2_response_reader_set_tunnel (reader);

	const size_t piece = data[1] ? data[1] : FUZZ_RESPONSE_MIN_PIECE;

	const u8 *bytes = data + FUZZ_RESPONSE_HEADER_SIZE;
	const size_t length = size - FUZZ_RESPONSE_HEADER_SIZE;

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;
	for (size_t offset = 0; (error == HTTP2_BRIDGE_ERROR_NONE) && (offset < length); offset += piece) {
		const size_t left = length - offset;
		error = http2_response_reader_feed (reader, (const char *) bytes + offset, (left < piece) ? left : piece);
	}

	if (error == HTTP2_BRIDGE_ERROR_NONE) (void) http2_response_reader_finish (reader);

	// a complete response had its head, and its end unless it is the 101 of a WebSocket
	const bool complete = http2_response_reader_is_complete (reader);
	if (complete && !response.head) abort ();
	if (complete && !response.ended && !response.tunnel) abort ();

	http2_response_reader_delete (reader);

	return 0;

}
