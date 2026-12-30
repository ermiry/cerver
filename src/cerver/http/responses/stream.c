#include <stdio.h>
#include <string.h>

#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"

#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/connection.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/parser/api.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/stream.h"

#include "cerver/utils/log.h"

static const char http_stream_chunk_end[] = { "\r\n" };
static const size_t http_stream_chunk_end_length = 2;

static const char http_stream_last_chunk[] = { HTTP_STREAM_LAST_CHUNK };
static const size_t http_stream_last_chunk_length = sizeof (HTTP_STREAM_LAST_CHUNK) - 1;

static const char http_stream_trailers_chunk[] = { HTTP_STREAM_TRAILERS_CHUNK };
static const size_t http_stream_trailers_chunk_length = sizeof (HTTP_STREAM_TRAILERS_CHUNK) - 1;

#define HTTP_STREAM_CHUNK_HEADER_FORMAT		"%zx\r\n"

// HTTP/1.1 is the version that has the chunked transfer coding: a receive that did not parse a request
// has no version, and the data of a stream of HTTP/2 is not chunked
static bool http_stream_is_chunked (const HttpReceive *http_receive) {

	return !http_receive->http2 && (http_receive->message.version == HTTP_PROTOCOL_VERSION_1_1);

}

// only the header of the response is sent
static bool http_stream_is_header_only (const HttpReceive *http_receive) {

	return http_receive->head || http_receive->stream.without_body
		|| (http_receive->request && (http_receive->request->method == REQUEST_METHOD_HEAD));

}

u8 http_response_stream_begin (
	const HttpReceive *http_receive, HttpResponse *response
) {

	u8 retval = 1;

	HttpReceive *receive = (HttpReceive *) http_receive;
	if (receive && response && receive->cr->connection) {
		if (receive->stream.state != HTTP_STREAM_STATE_NONE) {
			cerver_log_error ("http_response_stream_begin () - The stream was already started");
		}

		else if (http_response_header_count (response, HTTP_HEADER_CONTENT_LENGTH)) {
			cerver_log_error ("http_response_stream_begin () - A stream can not have a Content-Length");
		}

		else {
			// with the default headers of the cerver of the request
			if (!response->header) http_response_compile_header_with_cerver (response, receive->http_cerver);

			if (response->header) {
				const http_status sent = http_response_sent_status (
					receive, response->header, response->header_len, response->status
				);

				receive->stream.without_body = http_response_status_has_no_body (sent);
				if (receive->stream.without_body) http_response_body_ignored (sent);

				receive->stream.chunked = !receive->stream.without_body && http_stream_is_chunked (receive);
				receive->stream.state = HTTP_STREAM_STATE_STARTED;

				// before its first byte: the one that ends the connection of a deferred request can be another thread
				http_receive_deferred_open_ended (receive, true);

				retval = http_response_send_message (
					receive, response->status,
					response->header_is_raw ? NULL : &response->headers,
					response->header, response->header_len, NULL, 0,
					HTTP_RESPONSE_SEND_OPTION_STREAM | http_response_defaults_option (response)
				);

				// a stream whose header was not sent can not continue
				if (retval) receive->stream.state = HTTP_STREAM_STATE_FAILED;
			}
		}
	}

	return retval;

}

static u8 http_stream_write_chunk (
	const HttpReceive *http_receive,
	const void *data, const size_t length
) {

	char chunk_header[HTTP_STREAM_CHUNK_HEADER_SIZE] = { 0 };
	const int written = snprintf (
		chunk_header, HTTP_STREAM_CHUNK_HEADER_SIZE, HTTP_STREAM_CHUNK_HEADER_FORMAT, length
	);

	struct iovec parts[HTTP_STREAM_CHUNK_PARTS];
	parts[0].iov_base = chunk_header;
	parts[0].iov_len = (written > 0) ? (size_t) written : 0;
	parts[1].iov_base = (void *) data;
	parts[1].iov_len = length;
	parts[2].iov_base = (void *) http_stream_chunk_end;
	parts[2].iov_len = http_stream_chunk_end_length;

	return http_response_send_pieces (http_receive, parts, HTTP_STREAM_CHUNK_PARTS);

}

// the teardown of the cerver can not wait for its responses anymore, and a stream can have no end:
// its handler stops when a piece fails, also the ones that are not sent
static bool http_stream_is_expired (const HttpReceive *http_receive) {

	const Cerver *cerver = http_receive->cr ? http_receive->cr->cerver : NULL;

	return cerver && __atomic_load_n (&cerver->drain_expired, __ATOMIC_SEQ_CST);

}

// its client knows that the body is not complete; the one that only sends its header is not cut
static void http_stream_cut (HttpReceive *http_receive) {

	if (!http_stream_is_header_only (http_receive)) {
		http_receive->stream.state = HTTP_STREAM_STATE_FAILED;
		http_receive->keep_alive = false;

		http_receive_response_aborted (http_receive);

		// only its stream ends: the connection has the ones of other requests
		if (http_receive->http2) {
			// it is not complete when its handler ends, also when its client reset it before
			http_receive->http2->failed = true;

			if (!http2_stream_is_cancelled (http_receive->http2)) http2_stream_failed (http_receive->http2);
		}
	}

}

u8 http_response_stream_write (
	const HttpReceive *http_receive,
	const void *data, const size_t length
) {

	u8 retval = 1;

	if (http_receive && (http_receive->stream.state == HTTP_STREAM_STATE_STARTED)) {
		if (http_stream_is_expired (http_receive)) {
			http_stream_cut ((HttpReceive *) http_receive);
		}

		else if (!data || !length || http_stream_is_header_only (http_receive)) {
			retval = 0;
		}

		else if (http_receive->stream.chunked) {
			retval = http_stream_write_chunk (http_receive, data, length);
		}

		else {
			struct iovec part;
			part.iov_base = (void *) data;
			part.iov_len = length;

			retval = http_response_send_pieces (http_receive, &part, 1);
		}

		if (retval) ((HttpReceive *) http_receive)->stream.state = HTTP_STREAM_STATE_FAILED;
	}

	// the client of a failed stream is gone, it is not an error of the handler
	else if (!http_receive || (http_receive->stream.state != HTTP_STREAM_STATE_FAILED)) {
		cerver_log_error ("http_response_stream_write () - The stream was not started");
	}

	return retval;

}

// the end of a chunked stream: its last chunk, followed by the lines of its trailers when it has them
static u8 http_stream_send_end (const HttpReceive *http_receive, const HttpHeaders *trailers) {

	size_t lines_length = 0;
	const char *lines = trailers ? http_headers_lines (trailers, &lines_length) : NULL;

	struct iovec parts[HTTP_STREAM_TRAILERS_PARTS];
	int n_parts = 1;

	parts[0].iov_base = (void *) http_stream_last_chunk;
	parts[0].iov_len = http_stream_last_chunk_length;

	if (lines && lines_length) {
		parts[0].iov_base = (void *) http_stream_trailers_chunk;
		parts[0].iov_len = http_stream_trailers_chunk_length;
		parts[1].iov_base = (void *) lines;
		parts[1].iov_len = lines_length;
		parts[2].iov_base = (void *) http_stream_chunk_end;
		parts[2].iov_len = http_stream_chunk_end_length;

		n_parts = HTTP_STREAM_TRAILERS_PARTS;
	}

	return http_response_send_pieces (http_receive, parts, n_parts);

}

// a list without headers is the same as no trailers
static bool http_stream_has_trailers (const HttpHeaders *trailers) {

	size_t lines_length = 0;

	return trailers && http_headers_lines (trailers, &lines_length) && lines_length;

}

static u8 http_stream_end (HttpReceive *receive, const HttpHeaders *trailers) {

	u8 retval = 1;

	if (receive->stream.state == HTTP_STREAM_STATE_STARTED) {
		receive->stream.state = HTTP_STREAM_STATE_ENDED;

		http_receive_deferred_open_ended (receive, false);

		retval = 0;

		// the end of the data of a stream of HTTP/2 is the end of its response, that its trailers carry
		// when it has them; without them its stream ends when its handler is done
		if (receive->http2) {
			if (http_stream_has_trailers (trailers) && !http_stream_is_header_only (receive)) {
				retval = http_response_send_trailers (receive, trailers);

				if (retval) receive->stream.state = HTTP_STREAM_STATE_FAILED;
			}

			if (!retval) receive->framed = true;
		}

		else if (receive->stream.chunked && !http_stream_is_header_only (receive)) {
			retval = http_stream_send_end (receive, trailers);

			if (retval) receive->stream.state = HTTP_STREAM_STATE_FAILED;

			// the last chunk is the end of the response
			else receive->framed = true;
		}
	}

	// ending a stream twice is not an error
	else if (receive->stream.state == HTTP_STREAM_STATE_ENDED) {
		retval = 0;
	}

	return retval;

}

u8 http_response_stream_end (
	const HttpReceive *http_receive
) {

	return http_receive ? http_stream_end ((HttpReceive *) http_receive, NULL) : 1;

}

u8 http_response_stream_end_with_trailers (
	const HttpReceive *http_receive, const HttpResponse *trailers
) {

	return http_receive ?
		http_stream_end ((HttpReceive *) http_receive, trailers ? &trailers->headers : NULL) : 1;

}

u8 http_response_stream_abort (
	const HttpReceive *http_receive
) {

	u8 retval = 1;

	HttpReceive *receive = (HttpReceive *) http_receive;
	if (receive) {
		if (receive->stream.state == HTTP_STREAM_STATE_STARTED) {
			http_stream_cut (receive);

			retval = 0;
		}

		// aborting a stream twice, or after its client left, is not an error
		else if (receive->stream.state == HTTP_STREAM_STATE_FAILED) {
			retval = 0;
		}
	}

	return retval;

}

bool http_response_stream_is_active (
	const HttpReceive *http_receive
) {

	return http_receive && (http_receive->stream.state == HTTP_STREAM_STATE_STARTED);

}
