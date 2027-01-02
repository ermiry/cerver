#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

// what a client sends in the streams of HTTP/3: the bytes are a list of steps, each one with a stream, what is done with
// it and how many bytes it gets. The owner of the requests takes, answers, refuses and leaves them as the steps say

#define FUZZ_HTTP3_STREAMS				8
#define FUZZ_HTTP3_STEPS				256
#define FUZZ_HTTP3_HEADER				3
#define FUZZ_HTTP3_DATA					65536
#define FUZZ_HTTP3_WINDOW				16384
#define FUZZ_HTTP3_SECTION				2048
#define FUZZ_HTTP3_TARGET				128
#define FUZZ_HTTP3_FIELDS				16
#define FUZZ_HTTP3_REQUESTS				64
#define FUZZ_HTTP3_FRAME				1024

// the bits of the second byte of a step
#define FUZZ_HTTP3_END					0x01
#define FUZZ_HTTP3_RESET				0x02
#define FUZZ_HTTP3_STOP					0x04
#define FUZZ_HTTP3_ANSWER				0x08
#define FUZZ_HTTP3_LEAVE				0x10
#define FUZZ_HTTP3_REFUSE				0x20
#define FUZZ_HTTP3_SLOW					0x40
#define FUZZ_HTTP3_GOAWAY				0x80

typedef struct FuzzHttp3 {

	QuicStreams quic;
	Http3Connection *http3;

	// where each stream of the client is
	u64 offsets[FUZZ_HTTP3_STREAMS];
	bool closed[FUZZ_HTTP3_STREAMS];

	// the requests that the owner has
	Http3Stream *requests[FUZZ_HTTP3_REQUESTS];
	bool ended[FUZZ_HTTP3_REQUESTS];
	u8 flags;

} FuzzHttp3;

static void fuzz_http3_check (const bool condition) {

	if (!condition) abort ();

}

static size_t fuzz_http3_find (const FuzzHttp3 *fuzz, const Http3Stream *stream) {

	size_t found = FUZZ_HTTP3_REQUESTS;
	for (size_t i = 0; (found == FUZZ_HTTP3_REQUESTS) && (i < FUZZ_HTTP3_REQUESTS); i++) {
		if (fuzz->requests[i] == stream) found = i;
	}

	return found;

}

static u8 fuzz_http3_request (
	void *owner, Http3Stream *stream, const CerverHttpHead *head, const Http2RequestError error, const bool ended
) {

	FuzzHttp3 *fuzz = (FuzzHttp3 *) owner;

	fuzz_http3_check (fuzz_http3_find (fuzz, stream) == FUZZ_HTTP3_REQUESTS);
	fuzz_http3_check ((head != NULL) == (error == HTTP2_REQUEST_ERROR_NONE));

	// all that the head says is in its bytes
	if (head) {
		unsigned int sum = 0;
		for (size_t i = 0; i < head->target.length; i++) sum += (unsigned int) head->base[head->target.offset + i];
		for (unsigned int i = 0; i < head->fields_count; i++) {
			for (size_t n = 0; n < head->fields[i].name.length; n++) sum += (unsigned int) head->base[head->fields[i].name.offset + n];
			for (size_t n = 0; n < head->fields[i].value.length; n++) sum += (unsigned int) head->base[head->fields[i].value.offset + n];
		}

		static volatile unsigned int used;
		used = sum;
		(void) used;
	}

	const bool refused = (fuzz->flags & FUZZ_HTTP3_REFUSE) != 0;
	if (!refused) {
		const size_t place = fuzz_http3_find (fuzz, NULL);
		fuzz_http3_check (place < FUZZ_HTTP3_REQUESTS);
		fuzz->requests[place] = stream;
		fuzz->ended[place] = ended;
	}

	return refused ? 1 : 0;

}

static size_t fuzz_http3_body (void *owner, Http3Stream *stream, const u8 *bytes, const size_t length) {

	const FuzzHttp3 *fuzz = (const FuzzHttp3 *) owner;

	const size_t place = fuzz_http3_find (fuzz, stream);
	fuzz_http3_check ((place < FUZZ_HTTP3_REQUESTS) && !fuzz->ended[place] && bytes && length);

	return (fuzz->flags & FUZZ_HTTP3_SLOW) ? (length / 2) : length;

}

static void fuzz_http3_ended (void *owner, Http3Stream *stream) {

	FuzzHttp3 *fuzz = (FuzzHttp3 *) owner;

	const size_t place = fuzz_http3_find (fuzz, stream);
	fuzz_http3_check ((place < FUZZ_HTTP3_REQUESTS) && !fuzz->ended[place]);
	fuzz->ended[place] = true;

}

static void fuzz_http3_left (void *owner, Http3Stream *stream) {

	FuzzHttp3 *fuzz = (FuzzHttp3 *) owner;

	const size_t place = fuzz_http3_find (fuzz, stream);
	fuzz_http3_check (place < FUZZ_HTTP3_REQUESTS);
	fuzz->requests[place] = NULL;

}

// the owner does something with the oldest request that it has
static void fuzz_http3_owner (FuzzHttp3 *fuzz) {

	size_t place = 0;
	while ((place < FUZZ_HTTP3_REQUESTS) && !fuzz->requests[place]) place += 1;

	if (place < FUZZ_HTTP3_REQUESTS) {
		static const u8 body[FUZZ_HTTP3_DATA];
		static const Http2HpackField field = { ":status", 7, "200", 3, false };

		if (fuzz->flags & FUZZ_HTTP3_ANSWER) {
			(void) http3_stream_fields_send (fuzz->requests[place], &field, 1, false);
			(void) http3_stream_data_send (fuzz->requests[place], body, sizeof (body), (fuzz->flags & FUZZ_HTTP3_LEAVE) != 0);
		}

		if (fuzz->flags & FUZZ_HTTP3_LEAVE) {
			if (fuzz->flags & FUZZ_HTTP3_ANSWER) http3_stream_finish (fuzz->requests[place]);
			else http3_stream_reset (fuzz->requests[place], HTTP3_ERROR_INTERNAL_ERROR);
			fuzz->requests[place] = NULL;
		}
	}

}

// what cerver has to send arrives to the client, that gives the credit back
static void fuzz_http3_sends (FuzzHttp3 *fuzz) {

	unsigned int turns = 0;
	while (quic_streams_wait (&fuzz->quic) && (turns < FUZZ_HTTP3_STEPS)) {
		u8 bytes[FUZZ_HTTP3_FRAME];
		QuicSentPacket packet;
		(void) memset (&packet, 0, sizeof (QuicSentPacket));
		QuicWriter writer;
		quic_writer_init (&writer, bytes, sizeof (bytes));
		quic_streams_write (&fuzz->quic, &writer, &packet);
		for (unsigned int i = 0; i < packet.n_frames; i++) (void) quic_streams_done (&fuzz->quic, &packet.frames[i], false);
		turns += 1;
	}

}

static bool fuzz_http3_give (FuzzHttp3 *fuzz, const QuicFrame *frame) {

	bool refused = false;

	return quic_streams_receive (&fuzz->quic, frame, &refused) == QUIC_ERROR_NONE;

}

// returns whether the connection goes on
static bool fuzz_http3_step (FuzzHttp3 *fuzz, const u8 *header, const u8 *bytes, const size_t length) {

	const size_t place = header[0] % FUZZ_HTTP3_STREAMS;
	fuzz->flags = header[1];

	// the even ones are requests, and the other ones only go to the server
	QuicFrame frame;
	(void) memset (&frame, 0, sizeof (QuicFrame));
	const u64 id = ((u64) (place / 2) << QUIC_STREAM_INDEX_SHIFT) | ((place & 1) ? QUIC_STREAM_UNI_BIT : 0);

	bool good = true;
	if (!fuzz->closed[place]) {
		frame.type = QUIC_FRAME_TYPE_STREAM;
		frame.as.data.stream = id;
		frame.as.data.offset = fuzz->offsets[place];
		frame.as.data.data = bytes;
		frame.as.data.length = length;
		frame.as.data.end = (header[1] & FUZZ_HTTP3_END) != 0;
		good = fuzz_http3_give (fuzz, &frame);
		fuzz->offsets[place] += length;
		fuzz->closed[place] = frame.as.data.end;

		if (good && (header[1] & FUZZ_HTTP3_RESET)) {
			(void) memset (&frame, 0, sizeof (QuicFrame));
			frame.type = QUIC_FRAME_TYPE_RESET_STREAM;
			frame.as.value.stream = id;
			frame.as.value.value = HTTP3_ERROR_REQUEST_CANCELLED;
			frame.as.value.size = fuzz->offsets[place];
			good = fuzz_http3_give (fuzz, &frame);
			fuzz->closed[place] = true;
		}
	}

	if (good && !(place & 1) && (header[1] & FUZZ_HTTP3_STOP)) {
		(void) memset (&frame, 0, sizeof (QuicFrame));
		frame.type = QUIC_FRAME_TYPE_STOP_SENDING;
		frame.as.value.stream = id;
		frame.as.value.value = HTTP3_ERROR_REQUEST_CANCELLED;
		good = fuzz_http3_give (fuzz, &frame);
	}

	if (good) {
		const Http3Error error = http3_connection_receive (fuzz->http3);
		fuzz_http3_check (http3_connection_receive (fuzz->http3) == ((error == HTTP3_ERROR_NONE) ? fuzz->http3->error : error));
		fuzz_http3_owner (fuzz);
		if (header[1] & FUZZ_HTTP3_GOAWAY) (void) http3_connection_goaway (fuzz->http3, (header[0] & 0x80) != 0);
		good = (http3_connection_receive (fuzz->http3) == HTTP3_ERROR_NONE);
	}

	size_t requests = 0;
	for (size_t i = 0; i < FUZZ_HTTP3_REQUESTS; i++) requests += (fuzz->requests[i] != NULL);
	fuzz_http3_check (requests == fuzz->http3->requests);

	fuzz_http3_sends (fuzz);

	return good;

}

static void fuzz_http3_create (FuzzHttp3 *fuzz) {

	(void) memset (fuzz, 0, sizeof (FuzzHttp3));

	QuicParameters parameters;
	quic_parameters_init (&parameters);
	parameters.data = FUZZ_HTTP3_DATA;
	parameters.stream_data_bidi_local = FUZZ_HTTP3_WINDOW;
	parameters.stream_data_bidi_remote = FUZZ_HTTP3_WINDOW;
	parameters.stream_data_uni = FUZZ_HTTP3_WINDOW;
	parameters.streams_bidi = FUZZ_HTTP3_STREAMS;
	parameters.streams_uni = FUZZ_HTTP3_STREAMS;
	quic_streams_init (&fuzz->quic, true, &parameters);
	quic_streams_start (&fuzz->quic, &parameters);

	Http3Options options;
	(void) memset (&options, 0, sizeof (Http3Options));
	options.limits.target_size = FUZZ_HTTP3_TARGET;
	options.limits.fields_size = FUZZ_HTTP3_SECTION;
	options.limits.fields = FUZZ_HTTP3_FIELDS;
	options.max_field_section_size = FUZZ_HTTP3_SECTION;
	options.websockets = true;
	options.owner.request = fuzz_http3_request;
	options.owner.body = fuzz_http3_body;
	options.owner.ended = fuzz_http3_ended;
	options.owner.left = fuzz_http3_left;
	options.owner_data = fuzz;
	fuzz->http3 = http3_connection_create (&fuzz->quic, &options);
	fuzz_http3_check (fuzz->http3 != NULL);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	FuzzHttp3 fuzz;
	fuzz_http3_create (&fuzz);

	size_t position = 0;
	bool good = true;
	for (unsigned int i = 0; good && (i < FUZZ_HTTP3_STEPS) && ((position + FUZZ_HTTP3_HEADER) <= size); i++) {
		const u8 *header = data + position;
		position += FUZZ_HTTP3_HEADER;

		const size_t left = size - position;
		const size_t length = (header[2] < left) ? header[2] : left;
		good = fuzz_http3_step (&fuzz, header, data + position, length);
		position += length;
	}

	http3_connection_delete (fuzz.http3);
	for (size_t i = 0; i < FUZZ_HTTP3_REQUESTS; i++) fuzz_http3_check (!fuzz.requests[i]);
	quic_streams_end (&fuzz.quic);

	return 0;

}
