#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "cerver/types/types.h"

#include "cerver/collections/arena.h"

#include "cerver/http/cache/cache.h"
#include "cerver/http/cache/internal.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/headers/types.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/responses/conditional.h"
#include "cerver/http/responses/date.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/status.h"
#include "cerver/http/routes/tree.h"

// the format of the length of a compressed body
#define HTTP_CACHE_BLOCK_LENGTH_FORMAT			"%zu"

// the headers that belong to one request or to one client: a response with any of them is never kept
static const http_header http_cache_block_refused[] = {
	HTTP_HEADER_SET_COOKIE,
	HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN,
	HTTP_HEADER_CONNECTION,
	HTTP_HEADER_DATE,
	HTTP_HEADER_REQUEST_ID,
	HTTP_HEADER_TRANSFER_ENCODING,
	HTTP_HEADER_CONTENT_ENCODING,
	HTTP_HEADER_CONTENT_RANGE,
	HTTP_HEADER_AGE
};

// the ones that have no type, or that can be added by their name
static const char *http_cache_block_refused_names[] = {
	"Set-Cookie",
	"WWW-Authenticate",
	"Authentication-Info",
	"Vary",
	"Access-Control-Allow-Origin",
	"Connection",
	"Date",
	"X-Request-Id",
	"Transfer-Encoding",
	"Content-Encoding",
	"Content-Range",
	"Age",
	"X-Cache"
};

static const char http_cache_block_control_name[] = { "Cache-Control" };
static const char http_cache_block_expires_name[] = { "Expires" };
static const char http_cache_block_pragma_name[] = { "Pragma" };

// the directive of a Pragma that asks for what the no-cache of a Cache-Control does (RFC 9111 section 5.4)
static const char http_cache_block_pragma_refused[] = { "no-cache" };

// the directives of a Cache-Control with the seconds that a response is fresh (RFC 9111 section 5.2.2)
static const char *http_cache_block_control_ages[] = {
	"max-age=",
	"s-maxage="
};

#define HTTP_CACHE_BLOCK_AGE_BASE				10
// a number of seconds that is never reached, so a longer one says nothing more
#define HTTP_CACHE_BLOCK_AGE_MAX				((u64) 1 << 32)

// the directives of a Cache-Control that say that the response is of one client, or that it is not kept
static const char *http_cache_block_control_refused[] = {
	"no-store",
	"private",
	"no-cache"
};

#pragma region storable

// whether some bytes have a word, in any case; a value with the word inside of another one is also refused
static bool http_cache_block_value_has (const char *value, const size_t value_length, const char *word) {

	bool found = false;

	const size_t word_length = strlen (word);

	for (size_t start = 0; !found && ((start + word_length) <= value_length); start++) {
		found = !strncasecmp (value + start, word, word_length);
	}

	return found;

}

static bool http_cache_block_control_is_refused (const char *value, const size_t value_length) {

	bool refused = false;

	const size_t count = sizeof (http_cache_block_control_refused) / sizeof (http_cache_block_control_refused[0]);

	for (size_t idx = 0; !refused && (idx < count); idx++) {
		refused = http_cache_block_value_has (value, value_length, http_cache_block_control_refused[idx]);
	}

	return refused;

}

static bool http_cache_block_name_is (
	const char *name, const size_t name_length, const char *expected
) {

	return (name_length == strlen (expected)) && !strncasecmp (name, expected, name_length);

}

static bool http_cache_block_field_is_refused (const HttpHeaders *headers, const HttpHeaderField *field) {

	bool refused = false;

	size_t name_length = 0;
	const char *name = http_headers_field_name (headers, field, &name_length);

	size_t value_length = 0;
	const char *value = http_headers_field_value (headers, field, &value_length);

	const size_t types = sizeof (http_cache_block_refused) / sizeof (http_cache_block_refused[0]);
	for (size_t idx = 0; !refused && (idx < types); idx++) {
		refused = (field->type == http_cache_block_refused[idx]);
	}

	const size_t names = sizeof (http_cache_block_refused_names) / sizeof (http_cache_block_refused_names[0]);
	for (size_t idx = 0; !refused && name && (idx < names); idx++) {
		refused = http_cache_block_name_is (name, name_length, http_cache_block_refused_names[idx]);
	}

	if (
		!refused && value && (
			(field->type == HTTP_HEADER_CACHE_CONTROL)
			|| (name && http_cache_block_name_is (name, name_length, http_cache_block_control_name))
		)
	) {
		refused = http_cache_block_control_is_refused (value, value_length);
	}

	if (!refused && value && name && http_cache_block_name_is (name, name_length, http_cache_block_pragma_name)) {
		refused = http_cache_block_value_has (value, value_length, http_cache_block_pragma_refused);
	}

	return refused;

}

static bool http_cache_block_headers_are_storable (const HttpHeaders *headers) {

	bool storable = true;

	for (unsigned int idx = 0; storable && (idx < headers->count); idx++) {
		const HttpHeaderField *field = http_headers_get (headers, idx);

		storable = field && !http_cache_block_field_is_refused (headers, field);
	}

	return storable;

}

bool http_cache_response_is_storable (const HttpCerver *http_cerver, const HttpResponse *response) {

	return (response->status == HTTP_STATUS_OK)
		&& !response->header_is_raw
		&& http_cache_block_headers_are_storable (&response->headers)
		&& http_cache_block_headers_are_storable (&http_cerver->response_headers);

}

#pragma endregion

#pragma region freshness

// the seconds of a directive, 0 for a value that is not a number: what can not be read is stale (RFC 9111 section
// 4.2.1)
static u64 http_cache_block_age_value (const char *value, const size_t value_length) {

	u64 seconds = 0;

	size_t idx = ((value_length > 0) && (value[0] == '"')) ? 1 : 0;
	const size_t first = idx;

	while ((idx < value_length) && (value[idx] >= '0') && (value[idx] <= '9')) {
		if (seconds < HTTP_CACHE_BLOCK_AGE_MAX) {
			seconds = (seconds * HTTP_CACHE_BLOCK_AGE_BASE) + (u64) (value[idx] - '0');
		}

		idx += 1;
	}

	return (idx > first) ? seconds : 0;

}

// the smallest number of seconds that the directives of a Cache-Control give to its response
static u64 http_cache_block_control_fresh (const char *value, const size_t value_length, u64 fresh) {

	const size_t count = sizeof (http_cache_block_control_ages) / sizeof (http_cache_block_control_ages[0]);

	for (size_t idx = 0; idx < count; idx++) {
		const size_t length = strlen (http_cache_block_control_ages[idx]);

		for (size_t start = 0; (start + length) <= value_length; start++) {
			if (!strncasecmp (value + start, http_cache_block_control_ages[idx], length)) {
				const u64 seconds = http_cache_block_age_value (
					value + start + length, value_length - start - length
				);

				if (seconds < fresh) fresh = seconds;
			}
		}
	}

	return fresh;

}

// the seconds that are left to the date of an Expires, 0 for one that passed or that is not a date (RFC 9111
// section 5.3)
static u64 http_cache_block_expires_fresh (const char *value, const size_t value_length, const time_t now) {

	time_t expires = 0;

	return (http_date_parse (value, value_length, &expires) && (expires > now)) ? (u64) (expires - now) : 0;

}

static u64 http_cache_block_headers_fresh (const HttpHeaders *headers, const time_t now, u64 fresh) {

	for (unsigned int idx = 0; idx < headers->count; idx++) {
		const HttpHeaderField *field = http_headers_get (headers, idx);

		size_t name_length = 0;
		const char *name = field ? http_headers_field_name (headers, field, &name_length) : NULL;

		size_t value_length = 0;
		const char *value = field ? http_headers_field_value (headers, field, &value_length) : NULL;

		if (!field || !value) fresh = 0;

		else if (
			(field->type == HTTP_HEADER_CACHE_CONTROL)
			|| (name && http_cache_block_name_is (name, name_length, http_cache_block_control_name))
		) {
			fresh = http_cache_block_control_fresh (value, value_length, fresh);
		}

		else if (
			(field->type == HTTP_HEADER_EXPIRES)
			|| (name && http_cache_block_name_is (name, name_length, http_cache_block_expires_name))
		) {
			const u64 seconds = http_cache_block_expires_fresh (value, value_length, now);

			if (seconds < fresh) fresh = seconds;
		}
	}

	return fresh;

}

u64 http_cache_response_fresh_seconds (
	const HttpCerver *http_cerver, const HttpResponse *response, const time_t now, const u64 seconds
) {

	return http_cache_block_headers_fresh (
		&http_cerver->response_headers, now, http_cache_block_headers_fresh (&response->headers, now, seconds)
	);

}

#pragma endregion

#pragma region variants

// the entity tag of the body of the handler, when the endpoint asks for them and the handler did not set its own
static u8 http_cache_block_tag (
	HttpResponse *response, const HttpResponse *plain, const bool compressed
) {

	u8 retval = 0;

	if (!http_headers_count (&response->headers, HTTP_HEADER_ETAG)) {
		char etag[HTTP_ETAG_SIZE];
		const size_t etag_length = http_etag_from_data (plain->data, plain->data_len, compressed, etag);

		if (etag_length) retval = http_headers_add (&response->headers, HTTP_HEADER_ETAG, etag, etag_length);
	}

	return retval;

}

static u8 http_cache_block_copy_headers (HttpResponse *response, const HttpHeaders *headers) {

	u8 retval = 0;

	for (unsigned int idx = 0; !retval && (idx < headers->count); idx++) {
		const HttpHeaderField *field = http_headers_get (headers, idx);

		size_t name_length = 0;
		const char *name = field ? http_headers_field_name (headers, field, &name_length) : NULL;

		size_t value_length = 0;
		const char *value = field ? http_headers_field_value (headers, field, &value_length) : NULL;

		retval = (name && value)
			? http_headers_add_with_name (&response->headers, name, name_length, value, value_length) : 1;
	}

	return retval;

}

// a copy of some bytes that a response owns: it is one that was just created, without data of its own, and the
// copy is deleted with it
static u8 http_cache_block_set_data (HttpResponse *response, const void *data, const size_t data_len) {

	u8 retval = 1;

	void *copy = malloc (data_len ? data_len : 1);
	if (copy) {
		if (data_len) (void) memcpy (copy, data, data_len);

		response->data = copy;
		response->data_len = data_len;
		response->data_ref = false;

		retval = 0;
	}

	return retval;

}

HttpResponse *http_cache_response_capture (
	const http_status status, const HttpHeaders *headers, const void *data, const size_t data_len
) {

	HttpResponse *response = (HttpResponse *) http_response_new ();
	if (response) {
		http_response_set_status (response, status);

		if (
			http_cache_block_copy_headers (response, headers)
			|| http_cache_block_set_data (response, data, data_len)
		) {
			http_response_delete (response);
			response = NULL;
		}
	}

	return response;

}

static bool http_cache_block_can_compress (const HttpReceive *http_receive, const HttpResponse *plain) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	size_t type_length = 0;
	const char *type = http_response_header_get (plain, HTTP_HEADER_CONTENT_TYPE, 0, &type_length);

	return http_receive->endpoint->resolved.compression
		&& http_compression_available ()
		&& plain->data_len
		&& (plain->data_len >= http_cerver->compression_min_size)
		&& type && http_compression_is_compressible (type, type_length);

}

// the response with the compressed body: the headers of the plain one with the length and the coding of its body
static HttpResponse *http_cache_block_compressed_create (
	const HttpResponse *plain, const void *data, const size_t data_len
) {

	HttpResponse *response = (HttpResponse *) http_response_new ();
	if (response) {
		char length[HTTP_RESPONSE_CONTENT_LENGTH_SIZE];
		const int length_length = snprintf (length, sizeof (length), HTTP_CACHE_BLOCK_LENGTH_FORMAT, data_len);

		http_response_set_status (response, plain->status);

		if (
			(length_length <= 0)
			|| http_cache_block_copy_headers (response, &plain->headers)
			|| http_headers_set (&response->headers, HTTP_HEADER_CONTENT_LENGTH, length, (size_t) length_length)
			|| http_headers_set (
				&response->headers, HTTP_HEADER_CONTENT_ENCODING,
				HTTP_COMPRESSION_ENCODING, sizeof (HTTP_COMPRESSION_ENCODING) - 1
			)
			|| http_cache_block_set_data (response, data, data_len)
		) {
			http_response_delete (response);
			response = NULL;
		}
	}

	return response;

}

// the body is compressed once, in the arena of the request that computed it, and copied
static HttpResponse *http_cache_block_compress (const HttpReceive *http_receive, const HttpResponse *plain) {

	HttpResponse *response = NULL;

	Arena *arena = http_request_get_arena (http_receive->request);

	void *compressed = NULL;
	size_t compressed_length = 0;
	if (
		arena && http_cache_block_can_compress (http_receive, plain)
		&& http_compression_gzip (
			arena, plain->data, plain->data_len,
			http_receive->http_cerver->compression_level,
			&compressed, &compressed_length
		)
		&& (compressed_length < plain->data_len)
	) {
		response = http_cache_block_compressed_create (plain, compressed, compressed_length);
	}

	return response;

}

#pragma endregion

#pragma region block

static size_t http_cache_block_response_size (const HttpResponse *response) {

	return response
		? (sizeof (HttpResponse) + response->headers.buffer_size + response->data_len + response->res_len) : 0;

}

static void http_cache_block_delete (HttpCacheBlock *block) {

	if (block->plain) http_response_delete (block->plain);
	if (block->compressed) http_response_delete (block->compressed);

	free (block);

}

// the entity tags are added before the responses are compiled, and nothing changes them after it
static u8 http_cache_block_complete (const HttpReceive *http_receive, HttpCacheBlock *block) {

	u8 retval = 0;

	const HttpCerver *http_cerver = http_receive->http_cerver;

	block->compressed = http_cache_block_compress (http_receive, block->plain);

	if (http_receive->endpoint->resolved.etag) {
		if (block->compressed) retval = http_cache_block_tag (block->compressed, block->plain, true);

		retval |= http_cache_block_tag (block->plain, block->plain, false);
	}

	if (!retval) retval = http_response_compile_with_cerver (block->plain, http_cerver);

	if (!retval && block->compressed) retval = http_response_compile_with_cerver (block->compressed, http_cerver);

	block->size = sizeof (HttpCacheBlock)
		+ http_cache_block_response_size (block->plain)
		+ http_cache_block_response_size (block->compressed);

	return retval;

}

HttpCacheBlock *http_cache_block_create (const HttpReceive *http_receive, HttpResponse *captured) {

	HttpCacheBlock *block = (HttpCacheBlock *) malloc (sizeof (HttpCacheBlock));
	if (block) {
		block->references = 1;
		block->plain = captured;
		block->compressed = NULL;
		block->size = 0;

		if (http_cache_block_complete (http_receive, block)) {
			http_cache_block_delete (block);
			block = NULL;
		}
	}

	else http_response_delete (captured);

	return block;

}

void http_cache_block_reference (HttpCacheBlock *block) {

	(void) __atomic_add_fetch (&block->references, 1, __ATOMIC_ACQ_REL);

}

void http_cache_block_release (HttpCacheBlock *block) {

	if (block && !__atomic_sub_fetch (&block->references, 1, __ATOMIC_ACQ_REL)) {
		http_cache_block_delete (block);
	}

}

#pragma endregion
