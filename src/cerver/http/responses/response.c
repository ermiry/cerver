#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <strings.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/arena.h"
#include "cerver/collections/pool.h"

#include "cerver/version.h"

#include "cerver/core/cerver.h"
#include "cerver/core/internal.h"
#include "cerver/core/start.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/network/internal.h"
#include "cerver/network/socket.h"

#include "cerver/http/cache/internal.h"
#include "cerver/http/core/limits.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/core/connection.h"
#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/utils.h"
#include "cerver/http/headers/buffer.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/json/json.h"
#include "cerver/http/json/value.h"
#include "cerver/http/requests/content.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/responses/conditional.h"
#include "cerver/http/responses/date.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/status.h"
#include "cerver/http/responses/stream.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/security/origin.h"
#include "cerver/http/websockets/handshake.h"

#include "cerver/utils/utils.h"

// the separators ", " and ": " of the json bodies, as they were written before
#define HTTP_RESPONSE_JSON_DUMP_FLAGS		0

#ifdef __cplusplus
	#define HTTP_RESPONSE_STATIC_ASSERT(condition, message)		static_assert (condition, message)
#else
	#define HTTP_RESPONSE_STATIC_ASSERT(condition, message)		_Static_assert (condition, message)
#endif

// the digits of the biggest size_t
#define HTTP_RESPONSE_NUMBER_SIZE			20
#define HTTP_RESPONSE_NUMBER_BASE			10

// a status has three digits (RFC 9110 section 15)
#define HTTP_RESPONSE_STATUS_MAX			999

// the longest type that fits in HTTP_RESPONSE_HEADER_BUFFER_SIZE with the main header and the length
#define HTTP_RESPONSE_DIRECT_TYPE_MAX		64

// the header of the priority of a response (RFC 9218 section 5)
static const char *http_response_priority_header = { "Priority" };

typedef struct HttpResponseProducer {

	Pool *pool;
	const HttpCerver *http_cerver;

} HttpResponseProducer;

static HttpResponseProducer *producer = NULL;

static HttpResponseProducer *http_response_producer_new (
	const HttpCerver *http_cerver
) {

	HttpResponseProducer *producer = (HttpResponseProducer *) malloc (
		sizeof (HttpResponseProducer)
	);

	if (producer) {
		producer->pool = NULL;
		producer->http_cerver = http_cerver;
	}

	return producer;

}

static void http_response_producer_delete (
	HttpResponseProducer *producer
) {

	if (producer) {
		pool_delete (producer->pool);
		producer->pool = NULL;

		producer->http_cerver = NULL;

		free (producer);
	}

}

// the readers of the producer hold it while they read its cerver (its origins, its default headers),
// so the cerver that ends is not released while they read it (http_responses_follow ())
static pthread_rwlock_t producer_lock = PTHREAD_RWLOCK_INITIALIZER;

// the HTTP cerver whose defaults (its response headers, its origins) a response without a request takes,
// NULL without an HTTP cerver; it can change when its own one ends while another HTTP cerver is alive,
// so it is read with producer_lock
static const HttpCerver *http_response_producer_cerver (void) {

	return producer ? __atomic_load_n (&producer->http_cerver, __ATOMIC_ACQUIRE) : NULL;

}

// the headers that a cerver adds to every response that does not have them,
// NULL without an HTTP cerver
static const HttpHeaders *http_response_default_headers (const HttpCerver *http_cerver) {

	return http_cerver ? &http_cerver->response_headers : NULL;

}

// the most bytes of the headers of a response, the ones of the producer cerver: a response is created
// without its cerver, and it is read by every header that is added, so it does not take a lock
static size_t response_headers_max = HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE;

static void http_response_headers_max_set (const HttpCerver *http_cerver) {

	const size_t max = http_cerver ?
		http_cerver->max_response_headers_size : HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE;

	__atomic_store_n (&response_headers_max, max, __ATOMIC_RELAXED);

}

// the headers of the response with the current limit
static HttpHeaders *http_response_headers (HttpResponse *response) {

	response->headers.max_length = __atomic_load_n (&response_headers_max, __ATOMIC_RELAXED);

	return &response->headers;

}

#pragma region responses

// the header of the response was allocated, it is not its buffer
static bool http_response_header_is_allocated (const HttpResponse *response) {

	return response->header && (response->header != (void *) response->header_buffer);

}

static void http_response_header_release (HttpResponse *response) {

	if (http_response_header_is_allocated (response)) free (response->header);

	response->header = NULL;
	response->header_len = 0;
	response->header_is_raw = false;

}

static void http_response_init (HttpResponse *response) {

	response->status = HTTP_STATUS_OK;

	http_headers_init (&response->headers);

	response->header = NULL;
	response->header_len = 0;
	response->header_is_raw = false;
	response->header_buffer[0] = '\0';
	response->incomplete = false;
	response->header_has_defaults = false;

	response->data = NULL;
	response->data_len = 0;
	response->data_ref = false;

	response->res = NULL;
	response->res_len = 0;

	response->recycle_next = NULL;

}

void *http_response_new (void) {

	HttpResponse *response = http_recycle_response_take ();

	if (!response) response = (HttpResponse *) malloc (sizeof (HttpResponse));

	if (response) http_response_init (response);

	return response;

}

void http_response_reset (HttpResponse *response) {

	response->status = HTTP_STATUS_OK;

	http_headers_reset (&response->headers);

	http_response_header_release (response);
	response->incomplete = false;

	if (!response->data_ref) {
		if (response->data) free (response->data);
	}

	response->data = NULL;
	response->data_len = 0;
	response->data_ref = false;

	response->res_len = 0;
	if (response->res) {
		free (response->res);
		response->res = NULL;
	}

}

// the response is reset and kept to be used again
void http_response_delete (void *res_ptr) {

	if (res_ptr) {
		HttpResponse *response = (HttpResponse *) res_ptr;

		http_response_reset (response);

		http_recycle_response_give_back (response);
	}

}

// get a new HTTP response ready to be used,
// without an HTTP cerver there is no producer and no pool to take it from (it crashed)
HttpResponse *http_response_get (void) {

	return producer ? (HttpResponse *) pool_pop (producer->pool) : NULL;

}

// correctly disposes a HTTP response,
// a response that no pool takes is released (it was lost)
void http_response_return (HttpResponse *response) {

	if (response) {
		http_response_reset (response);

		if (!producer || pool_push (producer->pool, response)) {
			http_response_delete (response);
		}
	}

}

static void http_response_headers_changed (HttpResponse *response);

// sets the HTTP response's status code to be used in the header
void http_response_set_status (
	HttpResponse *response, const http_status status
) {

	if (response && (response->status != status)) {
		response->status = status;

		// the status is part of the header that was compiled
		http_response_headers_changed (response);
	}

}

// sets the response's header as the bytes that are sent, it will replace the existing one
// the data will be deleted when the response gets deleted
void http_response_set_header (
	HttpResponse *response, const void *header, const size_t header_len
) {

	if (response) {
		http_response_header_release (response);

		if (header) {
			response->header = (void *) header;
			response->header_len = header_len;
			response->header_is_raw = true;
		}
	}

}

// the header that was compiled does not have the change, so it is compiled again
// when the response is sent, a header that was set as bytes is kept
static void http_response_headers_changed (HttpResponse *response) {

	if (!response->header_is_raw) {
		http_response_header_release (response);

		// the compiled response starts with the header that changed
		if (response->res) {
			free (response->res);
			response->res = NULL;
			response->res_len = 0;
		}
	}

}

static u8 http_response_header_set_value (
	HttpResponse *response, const http_header type,
	const char *value, const size_t value_length
) {

	const u8 retval = http_headers_set (http_response_headers (response), type, value, value_length);

	if (!retval) http_response_headers_changed (response);
	else http_headers_log_rejected (&response->headers, http_header_to_string (type), value, value_length);

	return retval;

}

u8 http_response_header_set (
	HttpResponse *response, const http_header type, const char *value
) {

	return (response && value) ?
		http_response_header_set_value (response, type, value, strlen (value)) : 1;

}

u8 http_response_header_add (
	HttpResponse *response, const http_header type, const char *value
) {

	u8 retval = 1;

	if (response && value) {
		retval = http_headers_add (http_response_headers (response), type, value, strlen (value));

		if (!retval) http_response_headers_changed (response);
		else http_headers_log_rejected (&response->headers, http_header_to_string (type), value, strlen (value));
	}

	return retval;

}

unsigned int http_response_header_remove (
	HttpResponse *response, const http_header type
) {

	unsigned int removed = 0;

	if (response) {
		removed = http_headers_remove (&response->headers, type);

		if (removed) http_response_headers_changed (response);
	}

	return removed;

}

unsigned int http_response_header_count (
	const HttpResponse *response, const http_header type
) {

	return response ? http_headers_count (&response->headers, type) : 0;

}

static const char *http_response_header_field_value (
	const HttpResponse *response, const HttpHeaderField *field, size_t *value_length
) {

	if (!field && value_length) *value_length = 0;

	return field ? http_headers_field_value (&response->headers, field, value_length) : NULL;

}

const char *http_response_header_get (
	const HttpResponse *response, const http_header type,
	const unsigned int position, size_t *value_length
) {

	return http_response_header_field_value (
		response,
		response ? http_headers_find (&response->headers, type, position) : NULL,
		value_length
	);

}

// the headers that say where the response ends, only cerver sets them
static const char *const http_response_managed_headers[] = {
	"Connection", "Content-Length", "Transfer-Encoding"
};

static const size_t http_response_n_managed_headers = (
	sizeof (http_response_managed_headers) / sizeof (const char *)
);

static bool http_response_header_is_managed (const char *name) {

	bool managed = false;
	for (size_t idx = 0; !managed && (idx < http_response_n_managed_headers); idx++) {
		managed = !strcasecmp (http_response_managed_headers[idx], name);
	}

	return managed;

}

u8 http_response_header_set_with_name (
	HttpResponse *response, const char *name, const char *value
) {

	u8 retval = 1;

	if (response && name && value) {
		if (http_response_header_is_managed (name)) {
			cerver_log_warning ("The %s header was not added, only cerver sets it", name);
		}

		else {
			retval = http_headers_set_with_name (
				http_response_headers (response), name, strlen (name), value, strlen (value)
			);

			if (!retval) http_response_headers_changed (response);
			else http_headers_log_rejected (&response->headers, name, value, strlen (value));
		}
	}

	return retval;

}

u8 http_response_header_add_with_name (
	HttpResponse *response, const char *name, const char *value
) {

	u8 retval = 1;

	if (response && name && value) {
		if (http_response_header_is_managed (name)) {
			cerver_log_warning ("The %s header was not added, only cerver sets it", name);
		}

		else {
			retval = http_headers_add_with_name (
				http_response_headers (response), name, strlen (name), value, strlen (value)
			);

			if (!retval) http_response_headers_changed (response);
			else http_headers_log_rejected (&response->headers, name, value, strlen (value));
		}
	}

	return retval;

}

unsigned int http_response_header_remove_with_name (
	HttpResponse *response, const char *name
) {

	unsigned int removed = 0;

	if (response && name) {
		removed = http_headers_remove_with_name (&response->headers, name, strlen (name));

		if (removed) http_response_headers_changed (response);
	}

	return removed;

}

unsigned int http_response_header_count_with_name (
	const HttpResponse *response, const char *name
) {

	return (response && name) ?
		http_headers_count_with_name (&response->headers, name, strlen (name)) : 0;

}

const char *http_response_header_get_with_name (
	const HttpResponse *response, const char *name,
	const unsigned int position, size_t *value_length
) {

	return http_response_header_field_value (
		response,
		(response && name) ? http_headers_find_with_name (
			&response->headers, name, strlen (name), position
		) : NULL,
		value_length
	);

}

u8 http_response_set_priority (
	HttpResponse *response, const u8 urgency, const bool incremental
) {

	const Http2Priority priority = { urgency, incremental };

	char value[HTTP2_PRIORITY_VALUE_SIZE];

	return http2_priority_write (&priority, value, HTTP2_PRIORITY_VALUE_SIZE) ?
		http_response_header_set_with_name (response, http_response_priority_header, value) : 1;

}

// sets a header of the response, like http_response_header_set ()
// returns 0 on success, 1 on error
u8 http_response_add_header (
	HttpResponse *response,
	const http_header type, const char *actual_header
) {

	return http_response_header_set (response, type, actual_header);

}

static u8 http_response_header_format_long (
	HttpResponse *response, const http_header type,
	const size_t length, const char *format, va_list args
) CERVER_PRINTF_FORMAT (4, 0);

// a value that does not fit in the buffer of the stack is written again in one of its size
static u8 http_response_header_format_long (
	HttpResponse *response, const http_header type,
	const size_t length, const char *format, va_list args
) {

	u8 retval = 1;

	char *value = (char *) malloc (length + 1);
	if (value) {
		(void) vsnprintf (value, length + 1, format, args);

		retval = http_response_header_set_value (response, type, value, length);

		free (value);
	}

	return retval;

}

// works like http_response_add_header ()
// but generates the header values in the fly
u8 http_response_add_custom_header (
	HttpResponse *response,
	const http_header type, const char *format, ...
) {

	u8 retval = 1;

	if (response && format) {
		va_list args, again;
		va_start (args, format);
		va_copy (again, args);

		char value[HTTP_RESPONSE_HEADER_FORMAT_SIZE];
		const int written = vsnprintf (value, HTTP_RESPONSE_HEADER_FORMAT_SIZE, format, args);

		if (written >= 0) {
			retval = (written < HTTP_RESPONSE_HEADER_FORMAT_SIZE) ?
				http_response_header_set_value (response, type, value, (size_t) written) :
				http_response_header_format_long (response, type, (size_t) written, format, again);
		}

		va_end (again);
		va_end (args);
	}

	return retval;

}

// the headers that describe the body are written by cerver and the limit does not reject them,
// so a response is never sent without them because the other ones filled it: without memory for them it is not sent
static u8 http_response_body_header_set (
	HttpResponse *response, const http_header type,
	const char *value, const size_t value_length
) {

	response->headers.max_length = HTTP_HEADERS_LENGTH_MAX;

	const u8 retval = http_headers_set (&response->headers, type, value, value_length);

	if (retval) {
		http_headers_log_rejected (&response->headers, http_header_to_string (type), value, value_length);

		response->incomplete = true;
	}

	http_response_headers_changed (response);

	return retval;

}

// adds a "Content-Type" header to the response
// returns 0 on success, 1 on error
u8 http_response_add_content_type_header (
	HttpResponse *response, const ContentType type
) {

	const char *mime = http_content_type_mime (type);

	return response ? http_response_body_header_set (
		response, HTTP_HEADER_CONTENT_TYPE, mime, strlen (mime)
	) : 1;

}

// writes the number in decimal, without an end
// returns the length that was written
static size_t http_response_number_write (char *end, const size_t number) {

	char digits[HTTP_RESPONSE_NUMBER_SIZE];
	size_t first = HTTP_RESPONSE_NUMBER_SIZE;

	size_t left = number;
	do {
		first -= 1;
		digits[first] = (char) ('0' + (left % HTTP_RESPONSE_NUMBER_BASE));
		left /= HTTP_RESPONSE_NUMBER_BASE;
	} while (left);

	const size_t length = HTTP_RESPONSE_NUMBER_SIZE - first;
	(void) memcpy (end, digits + first, length);

	return length;

}

// the length of a body as the value of its header
// returns the length of the value
static size_t http_response_content_length_value (
	const size_t length, char *value
) {

	return http_response_number_write (value, length);

}

// adds a "Content-Length" header to the response
// returns 0 on success, 1 on error
u8 http_response_add_content_length_header (
	HttpResponse *response, const size_t length
) {

	u8 retval = 1;

	if (response) {
		char value[HTTP_RESPONSE_CONTENT_LENGTH_SIZE];
		const size_t value_length = http_response_content_length_value (length, value);

		retval = http_response_body_header_set (response, HTTP_HEADER_CONTENT_LENGTH, value, value_length);
	}

	return retval;

}

// adds a "Content-Type" with value "application/json"
// adds a "Content-Length" header to the response
void http_response_add_json_headers (
	HttpResponse *response, const size_t json_len
) {

	(void) http_response_add_content_type_header (
		response, HTTP_CONTENT_TYPE_JSON
	);

	(void) http_response_add_content_length_header (
		response, json_len
	);

}

// adds an "Access-Control-Allow-Origin" header to the response
// returns 0 on success, 1 on error
u8 http_response_add_cors_header (
	HttpResponse *response, const char *origin
) {

	return http_response_add_header (
		response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, origin
	);

}

// works like http_response_add_cors_header ()
// but takes a HttpOrigin instead of a c string
u8 http_response_add_cors_header_from_origin (
	HttpResponse *response, const HttpOrigin *origin
) {

	return origin ? http_response_add_header (
		response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, origin->value
	) : 1;

}

// adds the domain as the allowed origin when it is in the whitelist of the cerver,
// without an HTTP cerver there is no whitelist
// returns 0 on success, 1 on error
static u8 http_response_add_whitelisted_origin (
	HttpResponse *response, const HttpCerver *http_cerver, const char *domain
) {

	u8 retval = 1;

	for (u8 idx = 0; domain && http_cerver && (idx < http_cerver->n_origins); idx++) {
		if (!strcmp (
			http_cerver->origins_whitelist[idx].value,
			domain
		)) {
			retval = http_response_add_header (
				response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, domain
			);

			break;
		}
	}

	return retval;

}

// works like http_response_add_cors_header () but first
// checks if the domain matches any entry in the whitelist of the cerver
// returns 0 on success, 1 on error
u8 http_response_add_whitelist_cors_header_from_cerver (
	HttpResponse *response, const HttpCerver *http_cerver, const char *domain
) {

	return http_response_add_whitelisted_origin (response, http_cerver, domain);

}

// the whitelist of the producer cerver, that is not released while it is read
static u8 http_response_add_producer_whitelisted_origin (
	HttpResponse *response, const char *domain
) {

	(void) pthread_rwlock_rdlock (&producer_lock);

	const u8 retval = http_response_add_whitelisted_origin (response, http_response_producer_cerver (), domain);

	(void) pthread_rwlock_unlock (&producer_lock);

	return retval;

}

// works like http_response_add_cors_header () but first
// checks if the domain matches any entry in the whitelist of the producer cerver
// returns 0 on success, 1 on error
u8 http_response_add_whitelist_cors_header (
	HttpResponse *response, const char *domain
) {

	return http_response_add_producer_whitelisted_origin (response, domain);

}

// works like http_response_add_whitelist_cors_header ()
// but takes a HttpOrigin instead of a c string
u8 http_response_add_whitelist_cors_header_from_origin (
	HttpResponse *response, const HttpOrigin *origin
) {

	return origin ? http_response_add_producer_whitelisted_origin (
		response, origin->value
	) : 1;

}

// checks if the HTTP request's "Origin" header value
// matches any domain in the whitelist of the cerver of the request
// then adds an "Access-Control-Allow-Origin" header to the response
// returns 0 on success, 1 on error
u8 http_response_add_whitelist_cors_header_from_request (
	const HttpReceive *http_receive,
	HttpResponse *response
) {

	u8 retval = 1;

	if (http_receive && http_receive->request && http_receive->request->headers[HTTP_HEADER_ORIGIN]) {
		retval = http_response_add_whitelisted_origin (
			response, http_receive->http_cerver,
			http_receive->request->headers[HTTP_HEADER_ORIGIN]->str
		);
	}

	return retval;

}

// sets CORS related header "Access-Control-Allow-Credentials"
// this header is needed when a CORS request has an "Authorization" header
// returns 0 on success, 1 on error
u8 http_response_add_cors_allow_credentials_header (
	HttpResponse *response
) {

	return http_response_add_header (
		response,
		HTTP_HEADER_ACCESS_CONTROL_ALLOW_CREDENTIALS,
		"true"
	);

}

// sets CORS related header "Access-Control-Allow-Methods"
// to be a list of available methods like "GET, HEAD, OPTIONS"
// this header is needed in preflight OPTIONS request's responses
// returns 0 on success, 1 on error
u8 http_response_add_cors_allow_methods_header (
	HttpResponse *response, const char *methods
) {

	return http_response_add_header (
		response,
		HTTP_HEADER_ACCESS_CONTROL_ALLOW_METHODS,
		methods
	);

}

// adds a "Content-Range: bytes ${start}-${end}/${file_size}"
// header to the response
u8 http_response_add_content_range_header (
	HttpResponse *response, const BytesRange *bytes_range
) {

	return bytes_range ? http_response_add_custom_header (
		response, HTTP_HEADER_CONTENT_RANGE,
		"bytes %ld-%ld/%ld",
		bytes_range->start, bytes_range->end, bytes_range->file_size
	) : 1;

}

// adds an "Accept-Ranges" with value "bytes"
// adds a "Content-Type" with content type value
// adds a "Content-Length" with value of chunk_size
// adds a "Content-Range: bytes ${start}-${end}/${file_size}"
void http_response_add_video_headers (
	HttpResponse *response,
	const ContentType content_type, const BytesRange *bytes_range
) {

	(void) http_response_add_header (
		response, HTTP_HEADER_ACCEPT_RANGES, "bytes"
	);

	(void) http_response_add_content_type_header (
		response, content_type
	);

	(void) http_response_add_content_length_header (
		response, (const size_t) bytes_range->chunk_size
	);

	(void) http_response_add_custom_header (
		response, HTTP_HEADER_CONTENT_RANGE,
		"bytes %ld-%ld/%ld",
		bytes_range->start, bytes_range->end, bytes_range->file_size
	);

}

// sets the response's data (body), it will replace the existing one
// the data will be deleted when the response gets deleted,
// a reference that the response had is replaced without freeing it
void http_response_set_data (
	HttpResponse *response, const void *data, const size_t data_len
) {

	if (response) {
		if (response->data && !response->data_ref) free (response->data);

		response->data = NULL;
		response->data_len = 0;
		response->data_ref = false;

		if (data) {
			response->data = (void *) data;
			response->data_len = data_len;
		}
	}

}

// sets a reference to a data buffer to send
// data will not be copied into the response and will not be freed after use
// this method is similar to packet_set_data_ref ()
// returns 0 on success, 1 on error
u8 http_response_set_data_ref (
	HttpResponse *response, const void *data, const size_t data_size
) {

	u8 retval = 1;

	if (response && data) {
		if (!response->data_ref) {
			if (response->data) free (response->data);
		}

		response->data = (void *) data;
		response->data_len = data_size;
		response->data_ref = true;

		retval = 0;
	}

	return retval;

}

// creates a new http response with the specified status code
// ability to set the response's data (body); it will be copied to the response
// and the original data can be safely deleted
HttpResponse *http_response_create (
	const http_status status, const void *data, size_t data_len
) {

	HttpResponse *response = (HttpResponse *) http_response_new ();
	if (response) {
		response->status = status;

		if (data) {
			response->data = malloc (data_len);
			if (response->data) {
				(void) memcpy (response->data, data, data_len);
				response->data_len = data_len;
			}
		}
	}

	return response;

}

static const char http_response_header_end[] = { "\r\n" };
static const size_t http_response_header_end_length = 2;

static const char http_response_status_start[] = { "HTTP/1.1 " };
static const char http_response_server_line[] = { "\r\nServer: Cerver/" CERVER_VERSION "\r\n" };

// its size is the one of the longest text of a status
typedef union HttpResponseLongestReason {

	#define XX(num, name, string) char reason_##name[sizeof (#string)];
	HTTP_STATUS_MAP(XX)
	#undef XX

} HttpResponseLongestReason;

HTTP_RESPONSE_STATIC_ASSERT (
	(
		sizeof (http_response_status_start) + HTTP_RESPONSE_NUMBER_SIZE
		+ sizeof (HttpResponseLongestReason) + sizeof (http_response_server_line)
	) <= HTTP_RESPONSE_MAIN_HEADER_SIZE,
	"the main header of a response does not fit in its size"
);

// returns the end of what was written
static char *http_response_bytes_write (
	char *end, const char *bytes, const size_t length
) {

	(void) memcpy (end, bytes, length);

	return end + length;

}

// the status line and the Server header, the start of the header that HTTP/1.1 sends,
// the longest one takes less than HTTP_RESPONSE_MAIN_HEADER_SIZE
// returns the length that was written
static size_t http_response_main_header (
	const http_status status, char *main_header
) {

	const char *reason = http_status_to_string (status);

	char *end = main_header;

	end = http_response_bytes_write (end, http_response_status_start, sizeof (http_response_status_start) - 1);
	end += http_response_number_write (end, (size_t) (unsigned int) status);
	*end = ' ';
	end += 1;
	end = http_response_bytes_write (end, reason, strlen (reason));
	end = http_response_bytes_write (end, http_response_server_line, sizeof (http_response_server_line) - 1);

	return (size_t) (end - main_header);

}

// a header of the cerver is added to a response that does not have one with its name
static bool http_response_default_applies (
	const HttpHeaders *headers,
	const HttpHeaders *defaults, const HttpHeaderField *field
) {

	size_t name_length = 0;
	const char *name = http_headers_field_name (defaults, field, &name_length);

	return (field->type != HTTP_HEADER_UNDEFINED) ?
		!http_headers_count (headers, field->type) :
		!http_headers_count_with_name (headers, name, name_length);

}

// the length of the lines of the headers of the cerver that the response does not have
static size_t http_response_defaults_length (
	const HttpHeaders *headers, const HttpHeaders *defaults
) {

	size_t length = 0;

	const HttpHeaderField *field = NULL;
	for (unsigned int idx = 0; (field = http_headers_get (defaults, idx)) != NULL; idx++) {
		if (http_response_default_applies (headers, defaults, field)) {
			size_t line_length = 0;
			(void) http_headers_field_line (defaults, field, &line_length);

			length += line_length;
		}
	}

	return length;

}

// writes the lines of the headers of the cerver that the response does not have
// returns the end of what was written
static char *http_response_defaults_write (
	char *end, const HttpHeaders *headers, const HttpHeaders *defaults
) {

	const HttpHeaderField *field = NULL;
	for (unsigned int idx = 0; (field = http_headers_get (defaults, idx)) != NULL; idx++) {
		if (http_response_default_applies (headers, defaults, field)) {
			size_t line_length = 0;
			const char *line = http_headers_field_line (defaults, field, &line_length);

			(void) memcpy (end, line, line_length);
			end += line_length;
		}
	}

	return end;

}

// writes the header as HTTP/1.1 sends it: the main header, the headers of the response
// in the order they were added, the ones of the cerver that it does not have and the empty line
static void http_response_header_write (
	char *end,
	const char *main_header, const size_t main_length,
	const HttpHeaders *headers, const HttpHeaders *defaults
) {

	(void) memcpy (end, main_header, main_length);
	end += main_length;

	size_t lines_length = 0;
	const char *lines = http_headers_lines (headers, &lines_length);

	(void) memcpy (end, lines, lines_length);
	end += lines_length;

	end = http_response_defaults_write (end, headers, defaults);

	(void) memcpy (end, http_response_header_end, http_response_header_end_length);
	end += http_response_header_end_length;

	*end = '\0';

}

// uses the status and the headers of the response to create its header
// as HTTP/1.1 sends it, in a continuos buffer ready to be sent by the response,
// it is the only place where a header is serialized, in the buffer of the response when it fits,
// with the default headers of the cerver, none for a NULL cerver
void http_response_compile_header_with_cerver (
	HttpResponse *response, const HttpCerver *http_cerver
) {

	if (!response) return;

	// a response without the headers of its body is not sent
	if (response->incomplete) {
		http_response_header_release (response);
		return;
	}

	const HttpHeaders *defaults = http_response_default_headers (http_cerver);

	char main_header[HTTP_RESPONSE_MAIN_HEADER_SIZE];
	const size_t main_length = http_response_main_header (response->status, main_header);

	const size_t header_len = main_length + response->headers.length
		+ http_response_defaults_length (&response->headers, defaults)
		+ http_response_header_end_length;

	http_response_header_release (response);

	// one more byte to always terminate the header with '\0'
	const size_t header_size = header_len + 1;
	char *header = (header_size <= HTTP_RESPONSE_HEADER_BUFFER_SIZE) ?
		response->header_buffer : (char *) malloc (header_size);

	if (header) {
		http_response_header_write (
			header, main_header, main_length, &response->headers, defaults
		);

		response->header = header;
		response->header_len = header_len;
		response->header_has_defaults = (http_cerver != NULL);
	}

}

// the header without a request has no default headers: the cerver that sends it adds its own ones
void http_response_compile_header (HttpResponse *response) {

	http_response_compile_header_with_cerver (response, NULL);

}

// the type and the length of a json body are headers of the response
static void http_response_json_header (HttpResponse *response) {

	const char *type = http_content_type_mime (HTTP_CONTENT_TYPE_JSON);

	(void) http_response_body_header_set (response, HTTP_HEADER_CONTENT_TYPE, type, strlen (type));

	char length[HTTP_RESPONSE_CONTENT_LENGTH_SIZE];
	const size_t length_length = http_response_content_length_value (response->data_len, length);

	(void) http_response_body_header_set (response, HTTP_HEADER_CONTENT_LENGTH, length, length_length);

	http_response_compile_header (response);

}

// merge the response header and the data into the final response,
// a header that is not compiled takes the default headers of the cerver
// returns 0 on success, 1 on error
u8 http_response_compile_with_cerver (
	HttpResponse *response, const HttpCerver *http_cerver
) {

	u8 retval = 1;

	if (response) {
		if (!response->header) {
			http_response_compile_header_with_cerver (response, http_cerver);
		}

		// compile into a continous buffer
		if (response->res) {
			free (response->res);
			response->res = NULL;
			response->res_len = 0;
		}

		// a response is never sent with only its data
		if (!response->header) return retval;

		response->res_len = response->header_len + response->data_len;
		response->res = malloc (response->res_len);
		if (response->res) {
			char *end = (char *) response->res;

			(void) memcpy (end, response->header, response->header_len);

			if (response->data) {
				end += response->header_len;
				(void) memcpy (end, response->data, response->data_len);
			}

			retval = 0;
		}
	}

	return retval;

}

// a response compiled without a request has no default headers: the cerver that sends it adds its own ones
// returns 0 on success, 1 on error
u8 http_response_compile (HttpResponse *response) {

	return http_response_compile_with_cerver (response, NULL);

}

// a response with a request takes the default headers of the cerver of the request
// returns 0 on success, 1 on error
static u8 http_response_compile_for_receive (
	HttpResponse *response, const HttpReceive *http_receive
) {

	return http_receive ?
		http_response_compile_with_cerver (response, http_receive->http_cerver) :
		http_response_compile (response);

}

void http_response_print (const HttpResponse *response) {

	if (response) {
		if (response->res) {
			(void) printf (
				"\n%.*s\n\n",
				(int) response->res_len, (char *) response->res
			);
		}
	}

}

#pragma endregion

#pragma region send

// every response that cerver tries to send marks the request as answered,
// even if the client is already gone, so it is never answered twice
static void http_response_mark_responded (const HttpReceive *http_receive) {

	((HttpReceive *) http_receive)->responded = true;

}

// the milliseconds that all the sends of a response take together:
// the send timeout of the HTTP cerver, or the one of its cerver (secs),
// or CERVER_DEFAULT_SEND_TIMEOUT, so a client that never reads can not keep a thread forever
u32 http_response_send_timeout (const HttpReceive *http_receive) {

	const Cerver *cerver = http_receive->cr->cerver;

	u32 timeout = (u32) CERVER_DEFAULT_SEND_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND;
	if (http_receive->http_cerver && http_receive->http_cerver->send_timeout) {
		timeout = http_receive->http_cerver->send_timeout;
	}

	else if (cerver && cerver->send_timeout) {
		timeout = cerver->send_timeout * SOCKET_MILLISECONDS_PER_SECOND;
	}

	return timeout;

}

// the response whose send deadline its thread renews while its client takes it
typedef struct HttpResponseRenew {

	SocketDeadlineRenew base;
	HttpReceive *receive;

} HttpResponseRenew;

static __thread HttpResponseRenew http_response_renew_of_thread = { { NULL, NULL }, NULL };

static u64 http_response_renew_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * SOCKET_MILLISECONDS_PER_SECOND)
		+ ((u64) now.tv_nsec / SOCKET_NANOSECONDS_PER_MILLISECOND);

}

// the send timeout that nobody chose is the time that a client has to take a part of its response, and not all of it:
// with the relief of the pools on, a client that takes long does not keep a thread of a pool that another request needs
// a thread of the application that sends a deferred response is not watched by the relief, and it is renewed too: what
// bounds it is all the time of a response that is not a stream by pieces, and the time to complete what was deferred
static bool http_response_renew_applies (const HttpReceive *http_receive) {

	const HttpCerver *http_cerver = http_receive->http_cerver;
	const Cerver *cerver = http_receive->cr ? http_receive->cr->cerver : NULL;

	return http_cerver && http_cerver->send_progress && !http_cerver->send_timeout_set
		&& cerver && !cerver->send_timeout_set
		&& http_receive->cr->connection && http_receive->cr->connection->socket
		&& http_cerver_get_send_pressure_relief (http_cerver);

}

// what the kernel of the client of a response confirmed of its connection
// returns false when it is not known
static bool http_response_renew_acked (const HttpReceive *receive, u64 *acked) {

	bool closed = false;

	return http_pressure_acked (receive->cr->connection->socket->sock_fd, acked, &closed);

}

// the two counts of a response start together, with each send timeout, and stay until it is renewed: what its client
// confirmed of the connection and, in HTTP/2, what left its stream
static void http_response_renew_base (HttpReceive *receive, const u64 acked, const u64 now) {

	receive->send_progress.based = true;
	receive->send_progress.base = acked;
	receive->send_progress.base_sent = receive->send_progress.sent;
	receive->send_progress.base_time = now;

}

// what the client took since its counts started. A stream of HTTP/2 that waits with its window closed only has what
// left it: its client can not take more of it, whatever it takes of the other streams of its connection. With an event
// loop that is what its loop put in frames, that can still wait in what this machine sends, and it is at the most
// the window that its client opened. In any other
// case, what the client confirmed of the whole connection: a stream that waits for its turn behind the others of a
// client that reads them is not one of a client that does not read. The counts do not change during a send timeout,
// so what a kernel confirmed while the stream waited for its window is in it; and what left the stream is not used
// then, because a part of it can still be in the buffer of this machine, that no client took
static u64 http_response_renew_took (const HttpReceive *receive, const u64 acked) {

	u64 took = 0;

	if (receive->send_progress.own) {
		if (receive->send_progress.sent > receive->send_progress.base_sent) {
			took = receive->send_progress.sent - receive->send_progress.base_sent;
		}
	}

	else if (acked > receive->send_progress.base) {
		took = acked - receive->send_progress.base;
	}

	return took;

}

// a response that is sent by pieces: a stream that started, and the one that just ended, whose last chunk or
// trailers are its last piece
static bool http_response_renew_by_pieces (const HttpReceive *receive) {

	return (receive->stream.state == HTTP_STREAM_STATE_STARTED) || (receive->stream.state == HTTP_STREAM_STATE_ENDED);

}

// what a response whose deadline passed is given: the milliseconds of its next deadline, 0 when it ends. It is told
// what its client took and since when, and not how that was counted, so it is the same for any response
// - a client that took nothing, or less than the least rate asks for since then, is not given more time
// - a response that is not a stream has all its time, and never more than what is left of it
// - a stream by pieces can last longer than that: each piece is given its send timeout again while its client takes
//   it. Once all its time passed it is only ended for a request that waits for a thread of its pool, when the thread
//   that sends it is one of them: ending the one that another thread sends gives no thread back
static u32 http_response_renew_time (const HttpReceive *receive, const u64 took, const u64 since, const u64 now) {

	const u64 total = now - receive->send_progress.started;
	const u64 least = (receive->send_progress.min_rate * (now - since)) / SOCKET_MILLISECONDS_PER_SECOND;

	u32 timeout = 0;

	// one that took nothing is never given more time, however little the least rate asks for in the moment that
	// passed since its count started
	if (took && (took >= least)) {
		if (http_response_renew_by_pieces (receive)) {
			if ((total < receive->send_progress.max) || !http_pressure_needs_thread (receive)) {
				timeout = receive->send_progress.timeout;
			}
		}

		else if (total < receive->send_progress.max) {
			// never more than what is left of all its time
			const u64 left = receive->send_progress.max - total;

			timeout = (left < receive->send_progress.timeout) ? (u32) left : receive->send_progress.timeout;
		}
	}

	return timeout;

}

// asked each time that what the deadline of the response has left is asked: the first time, by the first wait of its
// sends, it keeps what its client had confirmed; when the deadline passed, a client that confirmed since then what the
// least rate asks for is given the send timeout again, until all the time of the response ends
// a no is for good: a response that failed is not sent again because its client read later
// the time that its handler takes between two sends counts as the one of its client, as it always did
// the thread that flushes the frames of HTTP/2 to the socket has the mutex of the socket and not the one of the
// connection: the stream is never read here, only what its waits wrote of it
static bool http_response_renew (SocketDeadlineRenew *base, const bool passed) {

	HttpReceive *receive = ((HttpResponseRenew *) base)->receive;

	if (!receive->send_progress.armed || receive->send_progress.ended) return false;

	if (!passed && receive->send_progress.based) return false;

	bool renewed = false;

	u64 acked = 0;
	const u64 now = http_response_renew_now ();
	const bool known = !http_pressure_was_cut (receive) && http_response_renew_acked (receive, &acked);

	if (!known) {
		// its thread was the one that its pool needed, or its kernel does not tell what a client confirmed
		receive->send_progress.ended = true;
	}

	else if (!receive->send_progress.based) {
		http_response_renew_base (receive, acked, now);

		// a deadline that passed before its first wait had no client to measure. A response of HTTP/2 that waited
		// more than a moment for the socket that another one of its connection wrote already has its counts
		// (http_response_renew_blocked ()), and is measured with what its client took of that one
		if (passed) receive->send_progress.ended = true;
	}

	else {
		const u64 took = http_response_renew_took (receive, acked);
		const u32 timeout = http_response_renew_time (receive, took, receive->send_progress.base_time, now);

		if (!timeout) receive->send_progress.ended = true;

		// a cerver that stops does not wait for a client that takes long: the deadline that runs is the last one
		else if (!cerver_is_stopping (receive->cr->cerver)) {
			socket_deadline_create_milliseconds (&receive->send_deadline, timeout);

			http_response_renew_base (receive, acked, now);

			renewed = true;
		}
	}

	return renewed;

}

// before each wait of a stream of HTTP/2 for its window or its turn, with the mutex of its connection: what left the
// stream, and whether it waits with its window closed. The first one starts the counts of the response, when no send
// of it waited for its socket before. With an event loop what left the stream can grow during the wait: what is kept
// here is late by a part of the wait at the most
void http_response_renew_stream (const HttpReceive *http_receive, const bool own, const u64 sent) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	if (!receive || !receive->send_progress.armed || receive->send_progress.ended) return;

	receive->send_progress.own = own;
	receive->send_progress.sent = sent;

	if (!receive->send_progress.based) {
		u64 acked = 0;
		if (http_response_renew_acked (receive, &acked)) {
			http_response_renew_base (receive, acked, http_response_renew_now ());
		}

		else {
			receive->send_progress.ended = true;
		}
	}

}

// the seconds since the first send of a response whose send deadline is renewed, 0 for one that sent nothing with it
double http_response_renew_elapsed (const HttpReceive *http_receive) {

	const bool started = http_receive && http_receive->send_progress.started;

	return started ? ((double) (http_response_renew_now () - http_receive->send_progress.started)
		/ SOCKET_MILLISECONDS_PER_SECOND) : 0;

}

// before a response of HTTP/2 waits for the socket that another response of its connection writes: its counts start
// there, if they had not, with what its client confirmed of the connection. When it takes the socket with its
// deadline passed, what its client took of the other response meanwhile is what it is measured with: a client that
// reads is given the time again, and one that does not is not. The time of all its sends still counts from its first
// one. It does not look at its stream, whose mutex its thread does not have here
void http_response_renew_blocked (const HttpReceive *http_receive) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	if (!receive || !receive->send_progress.armed || receive->send_progress.ended) return;

	if (!receive->send_progress.based) {
		u64 acked = 0;
		if (http_response_renew_acked (receive, &acked)) {
			http_response_renew_base (receive, acked, http_response_renew_now ());
		}
	}

}

// a response whose counts did not start when its deadline passes is not renewed, and one whose counts start late is
// measured with little of its client: with half of its send timeout gone, the counts do not wait. A file needs it: it
// leaves the socket between its pieces, and can wait for it hundreds of times, each one less than a moment. Before
// that, each wait of its client for its window or in the socket starts them too, so only the time of its handler
// between two of its sends can pass its deadline without them, and that time is not given again
// the deadline is read here: asking what is left of it would start the counts (http_response_renew ())
bool http_response_renew_can_wait (const HttpReceive *http_receive) {

	const bool pending = http_receive && http_receive->send_progress.armed && !http_receive->send_progress.ended
		&& !http_receive->send_progress.based;

	bool waits = false;
	if (pending) {
		const struct timespec *deadline = &http_receive->send_deadline;
		const u64 ends = ((u64) deadline->tv_sec * SOCKET_MILLISECONDS_PER_SECOND)
			+ ((u64) deadline->tv_nsec / SOCKET_NANOSECONDS_PER_MILLISECOND);

		waits = ends > (http_response_renew_now () + (http_receive->send_progress.timeout / 2));
	}

	return waits;

}

// after each wait of a stream of HTTP/2, with the mutex of its connection: it does not wait with its window closed
// anymore, and what counts in the wait for the socket that comes next is what its client confirms
void http_response_renew_stream_left (const HttpReceive *http_receive) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	if (!receive || !receive->send_progress.armed) return;

	receive->send_progress.own = false;

}

// each time that a stream of HTTP/2 takes of its window, with the mutex of its connection: this left it so far. A
// deadline that is renewed in the wait for the socket that comes next, that can not read the stream, starts its
// count from it: what left the stream before is not counted again if its window closes later
void http_response_renew_stream_sent (const HttpReceive *http_receive, const u64 sent) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	if (!receive || !receive->send_progress.armed) return;

	receive->send_progress.sent = sent;

}

// after each send that asked for the deadline of its response: its thread keeps nothing of it, because the request
// and its connection can be released, or another thread can end a response that was deferred, before this thread
// sends again, and a deadline of something else can then have the address that this one had
static void http_response_renew_leave (void) {

	socket_deadline_renew_set (NULL);

	http_response_renew_of_thread.base.deadline = NULL;
	http_response_renew_of_thread.receive = NULL;

}

// the thread that sends the response is the one that asks, and the one before of its thread is not asked anymore
// a piece of a stream has a deadline of its own, and its own count of what its client takes: the time between two
// pieces is the one of its handler, and not the one of its client
static void http_response_renew_set (
	HttpReceive *receive, const bool starts, const bool fresh, const u32 timeout
) {

	if (starts) {
		(void) memset (&receive->send_progress, 0, sizeof (receive->send_progress));

		if (http_response_renew_applies (receive)) {
			receive->send_progress.armed = true;
			receive->send_progress.started = http_response_renew_now ();
			receive->send_progress.min_rate = http_cerver_get_send_pressure_min_rate (receive->http_cerver);
			receive->send_progress.timeout = timeout;
			receive->send_progress.max = receive->http_cerver->send_max;
		}
	}

	else if (fresh) {
		receive->send_progress.based = false;
		receive->send_progress.timeout = timeout;
	}

	if (receive->send_progress.armed && !receive->send_progress.ended) {
		http_response_renew_of_thread.base.deadline = &receive->send_deadline;
		http_response_renew_of_thread.base.renew = http_response_renew;
		http_response_renew_of_thread.receive = receive;

		socket_deadline_renew_set (&http_response_renew_of_thread.base);
	}

	else {
		http_response_renew_leave ();
	}

}

// the deadline of the response is set by its first send and shared by the others,
// a stream can last longer than a response, so each one of its pieces sets its own
static const struct timespec *http_response_send_deadline (const HttpReceive *http_receive) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	// the pieces of a stream renew its deadline, and what its client took so far still counts
	const bool starts = !receive->send_deadline_set;

	// the end of a stream whose pieces are renewed is its last piece; without the renewal it keeps the deadline of
	// the piece before, as it always did
	const bool fresh = starts || (receive->stream.state == HTTP_STREAM_STATE_STARTED)
		|| (receive->send_progress.armed && (receive->stream.state == HTTP_STREAM_STATE_ENDED));
	const u32 timeout = http_response_send_timeout (http_receive);
	if (fresh) {
		socket_deadline_create_milliseconds (&receive->send_deadline, timeout);
		receive->send_deadline_set = true;
	}

	// while its client takes it, a response, or the piece of a stream, is given its send timeout again when it passes
	http_response_renew_set (receive, starts, fresh, timeout);

	// the waits of its thread for the client of this response are compared with the ones of the other threads of
	// its pool: one that does not read does not keep its thread when the pool has no more of them
	http_pressure_watch (http_receive, &receive->send_deadline, timeout, starts);

	return &receive->send_deadline;

}

bool http_response_end_is_renewed (const HttpReceive *http_receive) {

	return http_receive->send_progress.armed && !http_receive->send_progress.ended
		&& http_response_renew_by_pieces (http_receive);

}

void http_response_end_begin (const HttpReceive *http_receive) {

	(void) http_response_send_deadline (http_receive);

}

void http_response_end_done (void) {

	http_response_renew_leave ();

}

// the flag that a cerver sets when its teardown can not wait for its responses anymore
static const bool *http_response_send_cancelled (const HttpReceive *http_receive) {

	const Cerver *cerver = http_receive->cr->cerver;

	return cerver ? &cerver->drain_expired : NULL;

}

static void http_response_sent_bytes (
	const HttpReceive *http_receive, const size_t bytes
);

// what the log says that failed when the response of a stream of HTTP/2 could not leave:
// its client reset it (errno ECONNRESET) or did not open its window in time (EAGAIN)
static const char http_response_stream_operation[] = { "HTTP/2 stream send" };

// a response that could not be sent completely marks its request,
// it is counted once as a failed response and where its client left
static void http_response_send_failed (
	const HttpReceive *http_receive, const char *operation,
	const int error, const size_t pending
) {

	// the response of a request of HTTP/2 leaves through its stream: no call of the socket failed for it
	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_with_date (
		LOG_TYPE_WARNING, LOG_TYPE_HTTP,
		"http_response_send () - %s () failed - fd %d - errno %d (%s) - pending %zu",
		http_receive->http2 ? http_response_stream_operation : operation,
		http_receive->cr->connection->socket->sock_fd, error,
		strerror_r (error, error_description, sizeof (error_description)),
		pending
	);

	// the client can not find the end of a response that was cut
	((HttpReceive *) http_receive)->framed = false;

	http_receive_response_failed (http_receive, error);

	Socket *socket = http_receive->cr->connection->socket;

	// the reset does not wait for the handler: a shutdown () would end the body of its client before it
	const bool reset = http_receive->reset_connection && !http_receive_connection_reset (socket->sock_fd);

	// a client that did not read in all the time of the response is taken as gone;
	// the one of a stream of HTTP/2 only loses its stream, its connection has other requests
	if (!reset && !http_receive->http2) (void) socket_end_on_send_timeout (socket, error);

}

// the first write of a deferred response takes it: cerver answers one that nobody started when its time ends, and
// from then on nothing of the application leaves
// returns true when the caller can write
static bool http_response_output_take (const HttpReceive *http_receive) {

	return !http_receive_is_deferred (http_receive)
		|| http_deferred_output_claim (http_receive->deferred, HTTP_DEFERRED_OUTPUT_WRITER);

}

// a deferred request is of who answers it, not of its loop, whose state changes meanwhile
static bool http_response_is_of_loop (const HttpReceive *http_receive) {

	return http_receive->connection
		&& !http_receive_is_deferred (http_receive)
		&& http_connection_is_loop_owned (http_receive->connection);

}

// how the bytes of a request leave: a thread that handles the request waits for a full socket
// until the deadline of the response; the thread of an event loop never waits,
// its connection keeps what the socket does not take and writes it later;
// the ones of a request of HTTP/2 leave as the frames of its stream
// returns 0 on success, 1 on error
static u8 http_response_transport_send (
	const HttpReceive *http_receive, struct iovec *parts, const int n_parts,
	size_t *sent, int *error
) {

	// the head of a response of HTTP/2 never comes here: these are bytes of its body
	if (http_receive->http2) {
		const u8 result = http2_stream_send_data (
			http_receive->http2, parts, n_parts, http_response_send_deadline (http_receive), sent, error
		);

		http_response_renew_leave ();

		return result;
	}

	if (http_response_is_of_loop (http_receive)) {
		return http_connection_send (http_receive->connection, parts, n_parts, sent, error);
	}

	const u8 retval = socket_send_vector_until_cancelled (
		http_receive->cr->connection->socket, parts, n_parts, 0,
		http_response_send_deadline (http_receive), http_response_send_cancelled (http_receive), sent, error
	);

	http_response_renew_leave ();

	return retval;

}

// sends all the parts with as few system calls as the socket takes,
// with the send of the core (MSG_NOSIGNAL, EINTR, and poll () on a full socket
// until the deadline of the response)
// returns 0 on success, 1 on error
static u8 http_response_send_vector (
	const HttpReceive *http_receive, struct iovec *parts, int n_parts
) {

	if (!http_response_output_take (http_receive)) return 1;

	http_response_mark_responded (http_receive);

	size_t total = 0;
	for (int i = 0; i < n_parts; i++) total += parts[i].iov_len;

	size_t sent = 0;
	int error = 0;
	const u8 retval = http_response_transport_send (http_receive, parts, n_parts, &sent, &error);

	if (retval) {
		// the bytes that left before the failure are part of the response
		http_response_sent_bytes (http_receive, sent);

		http_response_send_failed (http_receive, "sendmsg", error ? error : EPIPE, total - sent);
	}

	return retval;

}

// the response to a HEAD request is sent without its body,
// it is handled by its own handler or by the GET handler of its path
bool http_response_is_head (const HttpReceive *http_receive) {

	return http_receive->head
		|| (http_receive->request && (http_receive->request->method == REQUEST_METHOD_HEAD));

}

static void http_response_sent_bytes (
	const HttpReceive *http_receive, const size_t bytes
) {

	if (http_receive->cr->cerver)
		CERVER_STATS_ADD (http_receive->cr->cerver->stats->total_bytes_sent, bytes);

	// the streams of a connection of HTTP/2 send from several threads
	if (http_receive->http2) CERVER_STATS_ADD (http_receive->cr->connection->stats->total_bytes_sent, bytes);
	else http_receive->cr->connection->stats->total_bytes_sent += bytes;

	HttpReceive *receive = (HttpReceive *) http_receive;
	receive->sent += bytes;

	// the first bytes of the response that its handler sends start the response stage
	if (bytes && (receive->stage == HTTP_STAGE_HANDLER)) receive->stage = HTTP_STAGE_RESPONSE;

}

static void http_response_sent (
	const HttpReceive *http_receive,
	const http_status status, const size_t total_size
) {

	((HttpReceive *) http_receive)->status = status;
	((HttpReceive *) http_receive)->sent = 0;

	http_response_sent_bytes (http_receive, total_size);

	if (http_receive->http_cerver && ((size_t) status < HTTP_CERVER_RESPONSES_STATUS_SIZE)) {
		CERVER_STATS_ADD (http_receive->http_cerver->n_responses_by_status[status], 1);
	}

}

u8 http_response_send_pieces (
	const HttpReceive *http_receive, struct iovec *parts, const int n_parts
) {

	size_t total = 0;
	for (int i = 0; i < n_parts; i++) total += parts[i].iov_len;

	const u8 retval = http_response_send_vector (http_receive, parts, n_parts);

	if (!retval) http_response_sent_bytes (http_receive, total);

	return retval;

}

u8 http_response_send_pieces_status (
	const HttpReceive *http_receive, const http_status status,
	struct iovec *parts, const int n_parts
) {

	size_t total = 0;
	for (int i = 0; i < n_parts; i++) total += parts[i].iov_len;

	const u8 retval = http_response_send_vector (http_receive, parts, n_parts);

	if (!retval) http_response_sent (http_receive, status, total);

	return retval;

}

// the interim response of a request of HTTP/2 is a head of its stream that does not end it, with the status
// of the bytes of HTTP/1.1 that it would be: only "100 Continue" is sent this way
static u8 http_response_send_interim_stream (const HttpReceive *http_receive) {

	const Http2ResponseHead head = { (unsigned int) HTTP_STATUS_CONTINUE, NULL };

	// its own deadline: the one of the response starts with the first bytes of the final one
	struct timespec deadline = { 0, 0 };
	socket_deadline_create_milliseconds (&deadline, http_response_send_timeout (http_receive));

	int error = 0;
	const u8 retval = http2_stream_send_head (
		http_receive->http2, &head, NULL, 0, false, &deadline, NULL, &error
	);

	if (retval) errno = error ? error : EPIPE;

	return retval;

}

u8 http_response_send_interim (
	const HttpReceive *http_receive, const char *data, const size_t length
) {

	if (http_receive->http2) return http_response_send_interim_stream (http_receive);

	struct iovec part = { (void *) data, length };

	size_t sent = 0;
	int error = 0;
	const u8 retval = http_response_transport_send (http_receive, &part, 1, &sent, &error);

	if (retval) errno = error ? error : EPIPE;

	return retval;

}

u8 http_response_send_fields (
	const HttpReceive *http_receive, const http_status status,
	const HttpHeaders *fields, const bool complete
) {

	u8 retval = 1;

	if (http_receive->http2 && http_response_output_take (http_receive)) {
		http_response_mark_responded (http_receive);

		const Http2ResponseHead head = { (unsigned int) status, fields };

		int error = 0;
		retval = http2_stream_send_head (
			http_receive->http2, &head, NULL, 0, complete,
			http_response_send_deadline (http_receive), NULL, &error
		);

		http_response_renew_leave ();

		if (!retval) http_response_sent (http_receive, status, 0);

		else http_response_send_failed (http_receive, http_response_stream_operation, error ? error : EPIPE, 0);
	}

	return retval;

}

u8 http_response_send_trailers (
	const HttpReceive *http_receive, const HttpHeaders *trailers
) {

	u8 retval = 1;

	if (http_receive->http2 && http_response_output_take (http_receive)) {
		int error = 0;
		retval = http2_stream_send_trailers (
			http_receive->http2, trailers, http_response_send_deadline (http_receive), &error
		);

		http_response_renew_leave ();

		if (retval) http_response_send_failed (http_receive, http_response_stream_operation, error ? error : EPIPE, 0);
	}

	return retval;

}

#pragma endregion

#pragma region message

// the empty line that ends a compiled header
static const char http_response_headers_end[] = { "\r\n\r\n" };
static const size_t http_response_headers_end_length = 4;

static const char http_response_header_name_separator = ':';

// the Server header that the status line of HTTP/1.1 is followed by, for a protocol that sends fields
static const char http_response_server_name[] = { "Server" };
static const char http_response_server_value[] = { "Cerver/" CERVER_VERSION };

// the ends of a line of a header and the space before its value
static const char http_response_line_feed = '\n';
static const char http_response_carriage_return = '\r';
static const char http_response_field_space = ' ';

static const char http_response_vary_origin[] = { "Origin" };
static const char http_response_vary_encoding[] = { "Accept-Encoding" };
static const char http_response_vary_origin_and_encoding[] = { "Origin, Accept-Encoding" };

static const char http_response_vary_name[] = { "Vary" };

// a response with it is never the one of another request
static const char http_response_vary_any[] = { "*" };

static const char http_response_etag_weak_prefix[] = { "W/" };

static const char http_response_etag_quote = '"';

static const char http_response_cache_name[] = { "X-Cache" };
static const char http_response_cache_hit[] = { "hit" };
static const char http_response_cache_miss[] = { "miss" };

static const char http_response_hsts_name[] = { "Strict-Transport-Security" };

static const char http_response_file_encoding[] = { "gzip" };
static const char http_response_file_ranges_unit[] = { "bytes" };

// the headers of a response that a 304 keeps (RFC 9110 section 15.4.5)
static const http_header http_response_not_modified_headers[] = {
	HTTP_HEADER_CACHE_CONTROL,
	HTTP_HEADER_CONTENT_LOCATION,
	HTTP_HEADER_ETAG,
	HTTP_HEADER_EXPIRES
};

static const size_t http_response_n_not_modified_headers = 4;

// what a message sends of the headers of its response: all of them, all but the length of the body
// that was compressed, only the ones that a 304 keeps, all but the ones that describe a body that it never has,
// all but the length of a body with the Transfer-Encoding of its handler, or all but that Transfer-Encoding
#define HTTP_RESPONSE_FILTER_MAP(XX)		\
	XX(0,	NONE)							\
	XX(1,	COMPRESSED)						\
	XX(2,	NOT_MODIFIED)					\
	XX(3,	NO_CONTENT)						\
	XX(4,	ENCODED)						\
	XX(5,	IDENTITY)

typedef enum HttpResponseFilter {

	#define XX(num, name) HTTP_RESPONSE_FILTER_##name = num,
	HTTP_RESPONSE_FILTER_MAP(XX)
	#undef XX

} HttpResponseFilter;

// a response that is being sent: its status, its headers and its body,
// with the headers that cerver adds for the request (Connection, Date, X-Request-Id,
// Access-Control-Allow-Origin, Vary, ETag, Content-Encoding) in their own list,
// so each protocol writes them its way: HTTP/1.1 sends the compiled header
// (without the empty line that ends it), the lines of the added ones and the empty line
typedef struct HttpResponseMessage {

	http_status status;

	// the headers of the response and the ones of its cerver,
	// NULL when only its compiled header is known (it was set as bytes)
	const HttpHeaders *headers;
	const HttpHeaders *defaults;

	// the headers of those lists that the message sends, the others are not found in it
	HttpResponseFilter filter;

	const char *header;
	size_t header_length;

	const void *body;
	size_t body_length;

	char etag[HTTP_ETAG_SIZE];
	size_t etag_length;
	bool etag_in_header;

	// the one that is sent instead of the strong one of the header, NULL for none
	const char *weak_etag;
	size_t weak_etag_length;

	bool compress;
	bool compressed;

	// its header has the length of its body, but it is not in the lists
	bool with_length;

	HttpHeaders extra;

} HttpResponseMessage;

static void http_response_extra_add_with_name (
	HttpHeaders *extra,
	const char *name, const size_t name_length,
	const char *value, const size_t value_length
) {

	if (http_headers_add_with_name (extra, name, name_length, value, value_length)) {
		cerver_log_warning (
			"http_response_send () - The %.*s header could not be added to the response",
			(int) name_length, name
		);
	}

}

static void http_response_extra_add_header (
	HttpHeaders *extra, const http_header type,
	const char *value, const size_t value_length
) {

	if (http_headers_add (extra, type, value, value_length)) {
		cerver_log_warning (
			"http_response_send () - The %s header could not be added to the response",
			http_header_to_string (type)
		);
	}

}

// a 304 keeps the headers of its list and the Vary of the response, that has no type
static bool http_response_not_modified_keeps_header (
	const http_header type, const char *name, const size_t name_length
) {

	bool keeps = (name_length == (sizeof (http_response_vary_name) - 1))
		&& !strncasecmp (name, http_response_vary_name, name_length);

	for (size_t i = 0; !keeps && (i < http_response_n_not_modified_headers); i++) {
		keeps = (type == http_response_not_modified_headers[i]);
	}

	return keeps;

}

// the header is one that a message with the filter sends
static bool http_response_filter_keeps (
	const HttpResponseFilter filter,
	const http_header type, const char *name, const size_t name_length
) {

	bool keeps = true;

	switch (filter) {
		case HTTP_RESPONSE_FILTER_ENCODED:
			keeps = (type != HTTP_HEADER_CONTENT_LENGTH);
			break;

		case HTTP_RESPONSE_FILTER_IDENTITY:
			keeps = (type != HTTP_HEADER_TRANSFER_ENCODING);
			break;

		case HTTP_RESPONSE_FILTER_NOT_MODIFIED:
			keeps = http_response_not_modified_keeps_header (type, name, name_length);
			break;

		// a body with a Transfer-Encoding is never compressed: the one of its header, if any, was already left out
		case HTTP_RESPONSE_FILTER_COMPRESSED:
		case HTTP_RESPONSE_FILTER_NO_CONTENT:
			keeps = (type != HTTP_HEADER_CONTENT_LENGTH) && (type != HTTP_HEADER_TRANSFER_ENCODING);
			break;

		default: break;
	}

	return keeps;

}

// the field of one of the lists of the message is one that it sends
static bool http_response_message_keeps (
	const HttpResponseMessage *message,
	const HttpHeaders *owner, const HttpHeaderField *field
) {

	size_t name_length = 0;
	const char *name = http_headers_field_name (owner, field, &name_length);

	return !(message->weak_etag && (field->type == HTTP_HEADER_ETAG))
		&& http_response_filter_keeps (message->filter, field->type, name, name_length);

}

// the value of a header of the list or of the ones of the cerver, when the message sends it
static bool http_response_message_find_in_lists (
	const HttpResponseMessage *message,
	const http_header type, const char *name, const size_t name_length,
	const char **value, size_t *value_length
) {

	const bool known = (type != HTTP_HEADER_UNDEFINED);

	const HttpHeaders *owner = message->headers;
	const HttpHeaderField *field = known ?
		http_headers_find (owner, type, 0) :
		http_headers_find_with_name (owner, name, name_length, 0);

	if (!field) {
		owner = message->defaults;
		field = known ?
			http_headers_find (owner, type, 0) :
			http_headers_find_with_name (owner, name, name_length, 0);
	}

	if (field && !http_response_message_keeps (message, owner, field)) field = NULL;

	if (field) {
		size_t field_length = 0;
		const char *field_value = http_headers_field_value (owner, field, &field_length);

		if (value) *value = field_value;
		if (value_length) *value_length = field_length;
	}

	return field != NULL;

}

// finds a header of the response that is being sent, in its headers when it has them
// or in its compiled header, a header that has no type is found by its name
static bool http_response_message_find (
	const HttpResponseMessage *message,
	const http_header type, const char *name, const size_t name_length,
	const char **value, size_t *value_length
) {

	return message->headers ?
		http_response_message_find_in_lists (message, type, name, name_length, value, value_length) :
		http_headers_buffer_find (
			message->header, message->header_length, name, name_length, value, value_length
		);

}

static bool http_response_message_find_type (
	const HttpResponseMessage *message, const http_header type,
	const char **value, size_t *value_length
) {

	const char *name = http_header_to_string (type);

	return http_response_message_find (message, type, name, strlen (name), value, value_length);

}

static bool http_response_message_has (
	const HttpResponseMessage *message, const http_header type
) {

	return http_response_message_find_type (message, type, NULL, NULL);

}

static void http_response_extra_date (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	if (
		http_receive->http_cerver->date_header
		&& !http_response_message_has (message, HTTP_HEADER_DATE)
	) {
		http_response_extra_add_header (
			&message->extra, HTTP_HEADER_DATE, http_date_current (), HTTP_DATE_LENGTH
		);
	}

}

static void http_response_extra_request_id (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	const char *id = http_receive->request ? http_receive->request->id : NULL;

	if (
		id && id[0]
		&& !http_response_message_has (message, HTTP_HEADER_REQUEST_ID)
	) {
		http_response_extra_add_header (&message->extra, HTTP_HEADER_REQUEST_ID, id, strlen (id));
	}

}

bool http_response_origin_is_whitelisted (
	const HttpCerver *http_cerver, const String *origin
) {

	bool whitelisted = false;

	for (u8 idx = 0; !whitelisted && (idx < http_cerver->n_origins); idx++) {
		whitelisted = !strcmp (http_cerver->origins_whitelist[idx].value, origin->str);
	}

	return whitelisted;

}

// a whitelisted origin of a request to an endpoint with CORS can read the response
static void http_response_extra_cors (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	const String *origin = http_receive->request ?
		http_receive->request->headers[HTTP_HEADER_ORIGIN] : NULL;

	if (
		origin
		&& http_response_origin_is_whitelisted (http_receive->http_cerver, origin)
		&& !http_response_message_has (message, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN)
	) {
		http_response_extra_add_header (
			&message->extra, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, origin->str, origin->len
		);
	}

}

static bool http_response_vary_has (const char *value, const size_t length, const char *name) {

	return http_web_socket_header_has_token (value, length, name)
		|| http_web_socket_header_has_token (value, length, http_response_vary_any);

}

// one of the Vary of the response says it, or one of the cerver when the response has none
static bool http_response_varies_in_lists (const HttpResponseMessage *message, const char *name) {

	bool varies = false;

	const size_t vary_length = sizeof (http_response_vary_name) - 1;

	const HttpHeaders *owner = http_headers_count_with_name (message->headers, http_response_vary_name, vary_length) ?
		message->headers : message->defaults;

	const HttpHeaderField *field = NULL;
	for (
		unsigned int idx = 0;
		!varies && (field = http_headers_find_with_name (owner, http_response_vary_name, vary_length, idx)) != NULL;
		idx++
	) {
		size_t length = 0;
		const char *value = http_headers_field_value (owner, field, &length);

		varies = http_response_vary_has (value, length, name);
	}

	return varies;

}

static bool http_response_varies_in_bytes (const HttpResponseMessage *message, const char *name) {

	bool varies = false;

	const char *start = message->header;
	const char *end = message->header + message->header_length;

	const char *value = NULL;
	size_t length = 0;
	while (!varies && http_headers_buffer_find (
		start, (size_t) (end - start),
		http_response_vary_name, sizeof (http_response_vary_name) - 1, &value, &length
	)) {
		varies = http_response_vary_has (value, length, name);

		// the first line is never searched: the next search starts after the one of this value
		start = value;
	}

	return varies;

}

static bool http_response_varies (const HttpResponseMessage *message, const char *name) {

	return message->headers ?
		http_response_varies_in_lists (message, name) :
		http_response_varies_in_bytes (message, name);

}

// a response with its own Vary gets another one with what it does not say: without it, a shared cache
// gives the compressed body, or the one of an origin, to any other client
static void http_response_extra_vary (
	HttpResponseMessage *message, const bool cors, const bool compression
) {

	const bool origin = cors && !http_response_varies (message, http_response_vary_origin);
	const bool encoding = compression && !http_response_varies (message, http_response_vary_encoding);

	const char *vary = (origin && encoding) ? http_response_vary_origin_and_encoding :
		(origin ? http_response_vary_origin : http_response_vary_encoding);

	if (origin || encoding) {
		http_response_extra_add_with_name (
			&message->extra,
			http_response_vary_name, sizeof (http_response_vary_name) - 1,
			vary, strlen (vary)
		);
	}

}

// an HTTP/1.0 client closes its connection unless its response says "keep-alive"
static bool http_response_client_needs_keep_alive (const HttpReceive *http_receive) {

	return http_receive->message.version == HTTP_PROTOCOL_VERSION_1_0;

}

// the connection is closed after the response: the cerver did not keep it, or the request was rejected
// (a complete one that is rejected later, like an authentication that runs with its handler, was going to keep it)
static bool http_response_closes_connection (const HttpReceive *http_receive) {

	return !http_receive->keep_alive || !http_receive_was_handled (http_receive);

}

// what cerver knows about the connection when the response is sent: one that is closed after it says so,
// one that is kept says nothing to an HTTP/1.1 client (it is its default) and "keep-alive" to an HTTP/1.0 one
static void http_response_extra_connection_add (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	if (http_response_closes_connection (http_receive)) {
		http_response_extra_add_header (
			&message->extra, HTTP_HEADER_CONNECTION,
			HTTP_RESPONSE_CONNECTION_CLOSE, sizeof (HTTP_RESPONSE_CONNECTION_CLOSE) - 1
		);
	}

	else if (http_response_client_needs_keep_alive (http_receive)) {
		http_response_extra_add_header (
			&message->extra, HTTP_HEADER_CONNECTION,
			HTTP_RESPONSE_CONNECTION_KEEP_ALIVE, sizeof (HTTP_RESPONSE_CONNECTION_KEEP_ALIVE) - 1
		);
	}

}

// a response with its own Connection header keeps it, and its "close" closes the connection after it; one without it
// whose connection is closed anyway gets another one that says it: a proxy that did not know it reuses the connection
// the header of a 101 is the one of its protocol
static void http_response_extra_connection (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	const char *value = NULL;
	size_t value_length = 0;

	if (!http_response_message_find_type (message, HTTP_HEADER_CONNECTION, &value, &value_length)) {
		http_response_extra_connection_add (http_receive, message);
	}

	else if (http_web_socket_header_has_token (value, value_length, HTTP_RESPONSE_CONNECTION_CLOSE)) {
		((HttpReceive *) http_receive)->keep_alive = false;
	}

	else if ((message->status >= HTTP_STATUS_OK) && http_response_closes_connection (http_receive)) {
		http_response_extra_connection_add (http_receive, message);
	}

}

// a response in clear text never has it (RFC 6797 section 7.2)
static void http_response_extra_hsts (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	const String *hsts = http_receive->http_cerver->hsts;

	if (
		hsts && http_receive_tls (http_receive)
		&& !http_response_message_find (
			message, HTTP_HEADER_UNDEFINED,
			http_response_hsts_name, sizeof (http_response_hsts_name) - 1, NULL, NULL
		)
	) {
		http_response_extra_add_with_name (
			&message->extra,
			http_response_hsts_name, sizeof (http_response_hsts_name) - 1, hsts->str, hsts->len
		);
	}

}

// what the cache of the endpoint says of the response, when it was asked to: an answer that was kept and its age,
// or one that its handler computed
static void http_response_extra_cache (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	// a cerver without a cache does not ask for the answer that its thread sends
	if (!http_receive->http_cerver->caches) return;

	const HttpCacheHit *hit = http_cache_receive_hit (http_receive);

	if (hit) {
		char age[HTTP_RESPONSE_CONTENT_LENGTH_SIZE];
		const size_t age_length = http_response_content_length_value ((size_t) hit->age, age);

		http_response_extra_add_header (&message->extra, HTTP_HEADER_AGE, age, age_length);

		http_response_extra_add_with_name (
			&message->extra,
			http_response_cache_name, sizeof (http_response_cache_name) - 1,
			http_response_cache_hit, sizeof (http_response_cache_hit) - 1
		);
	}

	else if (http_cache_receive_missed (http_receive)) {
		http_response_extra_add_with_name (
			&message->extra,
			http_response_cache_name, sizeof (http_response_cache_name) - 1,
			http_response_cache_miss, sizeof (http_response_cache_miss) - 1
		);
	}

}

// the headers that every response of the request has
static void http_response_extra_common (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	// the handler answers before it read the body of its request to its end: what is left of the body in the
	// connection of HTTP/1.1 is not a request, so the connection is closed after the response, that says it
	if (http_receive->source.dispatched && !http_receive->source.ended) {
		((HttpReceive *) http_receive)->keep_alive = false;
	}

	// a cerver that was asked to stop after the request arrived does not keep its connection, and its response says it
	// (a stop that is asked after the header was written can not be told); a 1xx is not the response of the request
	else if ((message->status >= HTTP_STATUS_OK) && cerver_is_stopping (http_receive->cr->cerver)) {
		((HttpReceive *) http_receive)->keep_alive = false;
	}

	http_response_extra_connection (http_receive, message);

	http_response_extra_date (http_receive, message);

	http_response_extra_request_id (http_receive, message);

	http_response_extra_hsts (http_receive, message);

	http_response_extra_cache (http_receive, message);

	const HttpEndpoint *endpoint = http_receive->endpoint;
	const bool cors = endpoint && endpoint->resolved.cors;
	const bool compression = endpoint && endpoint->resolved.compression
		&& (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_ENDPOINT);

	if (cors) http_response_extra_cors (http_receive, message);

	http_response_extra_vary (message, cors, compression);

}

// the length of the line that starts at start, without its "\r\n"
static size_t http_response_header_line (const char *start, const char *end) {

	const char *line_end = start;
	while (
		((size_t) (end - line_end) >= http_response_header_end_length)
		&& memcmp (line_end, http_response_header_end, http_response_header_end_length)
	) {
		line_end += 1;
	}

	return ((size_t) (end - line_end) >= http_response_header_end_length) ?
		(size_t) (line_end - start) : (size_t) (end - start);

}

static bool http_response_header_line_is_name (
	const char *line, const size_t line_length,
	const char *name, const size_t name_length
) {

	return (line_length > name_length)
		&& (line[name_length] == http_response_header_name_separator)
		&& !strncasecmp (line, name, name_length);

}

static bool http_response_header_line_is (
	const char *line, const size_t line_length, const http_header type
) {

	const char *name = http_header_to_string (type);

	return http_response_header_line_is_name (line, line_length, name, strlen (name));

}

// copies the lines of the header (without its empty line) into the arena, without the ones that the filter leaves out
// (the length of the body, its encoding or both), and without its entity tag the one of it is not copied either
// returns NULL on error
static char *http_response_header_copy_without_body (
	Arena *arena, const char *header, const size_t header_length,
	const HttpResponseFilter filter, const bool no_etag, size_t *copy_length
) {

	const bool no_length = (filter != HTTP_RESPONSE_FILTER_IDENTITY);
	const bool no_encoding = (filter != HTTP_RESPONSE_FILTER_ENCODED);

	char *copy = arena ? (char *) arena_alloc (arena, header_length + 1) : NULL;
	if (copy) {
		char *end = copy;
		const char *last = header + header_length;
		for (const char *line = header; line < last; ) {
			const size_t line_length = http_response_header_line (line, last);
			const size_t with_end = ((size_t) (last - line) > line_length) ?
				line_length + http_response_header_end_length : line_length;

			const bool skipped = (no_length && http_response_header_line_is (line, line_length, HTTP_HEADER_CONTENT_LENGTH))
				|| (no_encoding && http_response_header_line_is (line, line_length, HTTP_HEADER_TRANSFER_ENCODING))
				|| (no_etag && http_response_header_line_is (line, line_length, HTTP_HEADER_ETAG));

			// the status line is always copied
			if ((line == header) || !skipped) {
				(void) memcpy (end, line, with_end);
				end += with_end;
			}

			line += with_end;
		}

		*copy_length = (size_t) (end - copy);
	}

	return copy;

}

// the lines of the headers of one of the lists of the message that it sends:
// the ones of the response, or the ones of the cerver that the response does not have
// returns their length, and writes them when it is given where
static size_t http_response_message_lines (
	const HttpResponseMessage *message, const HttpHeaders *owner, char *end
) {

	size_t length = 0;

	const bool defaults = (owner == message->defaults);

	const HttpHeaderField *field = NULL;
	for (unsigned int idx = 0; (field = http_headers_get (owner, idx)) != NULL; idx++) {
		if (
			(!defaults || http_response_default_applies (message->headers, owner, field))
			&& http_response_message_keeps (message, owner, field)
		) {
			size_t line_length = 0;
			const char *line = http_headers_field_line (owner, field, &line_length);

			if (end) (void) memcpy (end + length, line, line_length);
			length += line_length;
		}
	}

	return length;

}

// writes in the arena the header that the message sends with its filter, without its empty line:
// its fields are chosen in the lists of the response and of its cerver,
// the bytes of the header that was compiled are not read again
// returns NULL on error
static char *http_response_message_header (
	Arena *arena, const HttpResponseMessage *message, size_t *header_length
) {

	char main_header[HTTP_RESPONSE_MAIN_HEADER_SIZE];
	const size_t main_length = http_response_main_header (message->status, main_header);

	const size_t length = main_length
		+ http_response_message_lines (message, message->headers, NULL)
		+ http_response_message_lines (message, message->defaults, NULL);

	char *header = arena ? (char *) arena_alloc (arena, length + 1) : NULL;
	if (header) {
		(void) memcpy (header, main_header, main_length);

		char *end = header + main_length;
		end += http_response_message_lines (message, message->headers, end);
		end += http_response_message_lines (message, message->defaults, end);
		*end = '\0';

		*header_length = length;
	}

	return header;

}

static bool http_response_is_compressible (
	const HttpReceive *http_receive, const HttpResponseMessage *message
) {

	const String *accept_encoding = http_receive->request->headers[HTTP_HEADER_ACCEPT_ENCODING];

	const char *content_type = NULL;
	size_t content_type_length = 0;

	return accept_encoding
		&& http_compression_accepts_gzip (accept_encoding->str, accept_encoding->len)
		&& !http_response_message_has (message, HTTP_HEADER_CONTENT_ENCODING)
		&& http_response_message_find_type (
			message, HTTP_HEADER_CONTENT_TYPE, &content_type, &content_type_length
		)
		&& http_compression_is_compressible (content_type, content_type_length);

}

// a body with the Transfer-Encoding of its handler is sent as it is: a compressed one gets a Content-Length, and
// a response with both is ambiguous for who reads it (RFC 9112 section 6.3)
static bool http_response_should_compress (
	const HttpReceive *http_receive, const HttpResponseMessage *message
) {

	const http_status status = message->status;

	return http_compression_available ()
		&& message->body && message->body_length
		&& !http_response_message_has (message, HTTP_HEADER_TRANSFER_ENCODING)
		&& (message->body_length >= http_receive->http_cerver->compression_min_size)
		&& (status >= HTTP_STATUS_OK)
		&& (status != HTTP_STATUS_NO_CONTENT)
		&& (status != HTTP_STATUS_PARTIAL_CONTENT)
		&& (status != HTTP_STATUS_NOT_MODIFIED)
		&& http_response_is_compressible (http_receive, message);

}

// the entity tag of the response, the one of its header or the one of its body
static void http_response_message_etag (HttpResponseMessage *message) {

	const char *value = NULL;
	size_t value_length = 0;

	message->etag_in_header = http_response_message_find_type (
		message, HTTP_HEADER_ETAG, &value, &value_length
	);

	if (message->etag_in_header) {
		message->etag_length = (value_length < HTTP_ETAG_SIZE) ? value_length : 0;
		if (message->etag_length) (void) memcpy (message->etag, value, value_length);
	}

	else {
		message->etag_length = http_etag_from_data (
			message->body, message->body_length, message->compress, message->etag
		);
	}

}

// a strong entity tag says that every body with it has the same bytes (RFC 9110 section 8.8.3): the one that
// the application set is sent as a weak one with a compressed body, and its client can still ask with it
// returns 0 on success, 1 on error
static u8 http_response_message_weaken_etag (Arena *arena, HttpResponseMessage *message) {

	u8 retval = 0;

	const char *value = NULL;
	size_t length = 0;

	if (
		http_response_message_find_type (message, HTTP_HEADER_ETAG, &value, &length)
		&& length && (*value == http_response_etag_quote)
	) {
		const size_t prefix_length = sizeof (http_response_etag_weak_prefix) - 1;

		char *weak = arena ? (char *) arena_alloc (arena, prefix_length + length) : NULL;
		if (weak) {
			(void) memcpy (weak, http_response_etag_weak_prefix, prefix_length);
			(void) memcpy (weak + prefix_length, value, length);

			message->weak_etag = weak;
			message->weak_etag_length = prefix_length + length;
		}

		else {
			retval = 1;
		}
	}

	return retval;

}

// the entity tag that is not in the header of the message
static void http_response_extra_etag (HttpResponseMessage *message) {

	if (message->weak_etag) {
		http_response_extra_add_header (
			&message->extra, HTTP_HEADER_ETAG, message->weak_etag, message->weak_etag_length
		);
	}

	else if (message->etag_length && !message->etag_in_header) {
		http_response_extra_add_header (
			&message->extra, HTTP_HEADER_ETAG, message->etag, message->etag_length
		);
	}

}

static bool http_response_message_uses_etag (
	const HttpReceive *http_receive, const HttpResponseMessage *message
) {

	const HttpRequestMethod method = http_receive->request->method;

	return (message->status == HTTP_STATUS_OK)
		&& ((method == REQUEST_METHOD_GET) || (method == REQUEST_METHOD_HEAD));

}

static u8 http_response_message_filter (
	Arena *arena, HttpResponseMessage *message, const HttpResponseFilter filter
);

static void http_response_message_compress (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	Arena *arena = http_request_get_arena (http_receive->request);

	void *compressed = NULL;
	size_t compressed_length = 0;
	if (
		http_compression_gzip (
			arena, message->body, message->body_length,
			http_receive->http_cerver->compression_level,
			&compressed, &compressed_length
		)
		&& (compressed_length < message->body_length)
		&& !http_response_message_weaken_etag (arena, message)
		// the header without the length of the plain body is the one that is sent
		&& !http_response_message_filter (arena, message, HTTP_RESPONSE_FILTER_COMPRESSED)
	) {
		message->body = compressed;
		message->body_length = compressed_length;
		message->compressed = true;
	}

	// the plain body keeps the entity tag of its header
	else {
		message->weak_etag = NULL;
	}

}

static void http_response_extra_compression (HttpResponseMessage *message) {

	char length[HTTP_RESPONSE_CONTENT_LENGTH_SIZE];
	const size_t length_length = http_response_content_length_value (message->body_length, length);

	http_response_extra_add_header (
		&message->extra, HTTP_HEADER_CONTENT_LENGTH, length, length_length
	);

	http_response_extra_add_header (
		&message->extra, HTTP_HEADER_CONTENT_ENCODING,
		HTTP_COMPRESSION_ENCODING, sizeof (HTTP_COMPRESSION_ENCODING) - 1
	);

}

bool http_response_status_has_no_body (const http_status status) {

	return (status < HTTP_STATUS_OK)
		|| (status == HTTP_STATUS_NO_CONTENT)
		|| (status == HTTP_STATUS_NOT_MODIFIED);

}

// the client finds the end of the response that was sent without the close of the connection,
// a response whose body is sent after its header (a file) is not complete yet
static bool http_response_message_is_framed (
	const HttpReceive *http_receive, const HttpResponseMessage *message,
	const bool with_body
) {

	return http_response_is_head (http_receive)
		|| http_response_status_has_no_body (message->status)
		|| (with_body && (
			message->with_length
			|| http_response_message_has (message, HTTP_HEADER_CONTENT_LENGTH)
			|| http_headers_count (&message->extra, HTTP_HEADER_CONTENT_LENGTH)
		));

}

// the bytes of the body that was announced in the header were sent after it
static void http_response_body_sent (
	const HttpReceive *http_receive, const size_t sent, const size_t expected
) {

	if (sent == expected) ((HttpReceive *) http_receive)->framed = true;

}

// what the send of a message did: a message that left is counted with its size,
// and one that did not is logged with the status that it tried to send
static u8 http_response_message_sent (
	const HttpReceive *http_receive, const HttpResponseMessage *message,
	const bool with_body, const u8 retval, const size_t size
) {

	if (!retval) {
		http_response_sent (http_receive, message->status, size);

		((HttpReceive *) http_receive)->framed = http_response_message_is_framed (
			http_receive, message, with_body
		);
	}

	else {
		((HttpReceive *) http_receive)->status = message->status;
	}

	return retval;

}

// adds a field of a list to another one
// returns 0 on success, 1 when the list is full
static u8 http_response_fields_add (
	HttpHeaders *fields, const HttpHeaders *owner, const HttpHeaderField *field
) {

	size_t name_length = 0;
	const char *name = http_headers_field_name (owner, field, &name_length);

	size_t value_length = 0;
	const char *value = http_headers_field_value (owner, field, &value_length);

	return http_headers_add_with_name (fields, name, name_length, value, value_length);

}

// adds the fields of one of the lists of the message that it sends, the ones that http_response_message_lines ()
// writes for HTTP/1.1; the ones that cerver adds for the request are all sent
// returns 0 on success, 1 when the list is full
static u8 http_response_fields_add_list (
	const HttpResponseMessage *message, const HttpHeaders *owner, HttpHeaders *fields
) {

	u8 retval = 0;

	const bool defaults = (owner == message->defaults);
	const bool extra = (owner == &message->extra);

	const HttpHeaderField *field = NULL;
	for (unsigned int idx = 0; !retval && owner && ((field = http_headers_get (owner, idx)) != NULL); idx++) {
		if (
			extra || (
				(!defaults || http_response_default_applies (message->headers, owner, field))
				&& http_response_message_keeps (message, owner, field)
			)
		) {
			retval = http_response_fields_add (fields, owner, field);
		}
	}

	return retval;

}

// adds the fields of a header that is only known as its bytes of HTTP/1.1: its lines after the status line
// returns 0 on success, 1 for a line without a name or when the list is full
static u8 http_response_fields_add_lines (
	HttpHeaders *fields, const char *header, const size_t header_length
) {

	u8 retval = 0;

	const char *end = header + header_length;
	const char *line = (const char *) memchr (header, http_response_line_feed, header_length);

	// the first line is the status line
	if (line) line += 1;

	while (!retval && line && (line < end)) {
		const char *next = (const char *) memchr (line, http_response_line_feed, (size_t) (end - line));
		const char *line_end = next ? next : end;

		if ((line_end > line) && (line_end[-1] == http_response_carriage_return)) line_end -= 1;

		const char *colon = (const char *) memchr (
			line, http_response_header_name_separator, (size_t) (line_end - line)
		);

		// the empty line ends the header
		if (line_end == line) break;

		if (!colon) retval = 1;

		else {
			const char *value = colon + 1;
			while ((value < line_end) && (*value == http_response_field_space)) value += 1;

			retval = http_headers_add_with_name (
				fields, line, (size_t) (colon - line), value, (size_t) (line_end - value)
			);
		}

		line = next ? next + 1 : NULL;
	}

	return retval;

}

// the fields of the head of a message for a protocol that does not send the bytes of HTTP/1.1: the Server one,
// the ones of its lists that it sends, and the ones that cerver adds for the request
// returns 0 on success, 1 on error
static u8 http_response_message_fields (const HttpResponseMessage *message, HttpHeaders *fields) {

	// the bytes of a header that was set as bytes already have their Server
	if (!message->headers) {
		return http_response_fields_add_lines (fields, message->header, message->header_length)
			|| http_response_fields_add_list (message, &message->extra, fields);
	}

	return http_headers_add_with_name (
		fields,
		http_response_server_name, sizeof (http_response_server_name) - 1,
		http_response_server_value, sizeof (http_response_server_value) - 1
	)
		|| http_response_fields_add_list (message, message->headers, fields)
		|| http_response_fields_add_list (message, message->defaults, fields)
		|| http_response_fields_add_list (message, &message->extra, fields);

}

// the message of a request of HTTP/2 leaves through its stream: its head as the fields that it sends and its
// body as the data of the stream, that ends with a message that is complete
// returns 0 on success, 1 on error
static u8 http_response_message_send_stream (
	const HttpReceive *http_receive, const HttpResponseMessage *message,
	const bool with_body, const size_t body_length
) {

	if (!http_response_output_take (http_receive)) return 1;

	http_response_mark_responded (http_receive);

	// the lists that are joined were already limited
	HttpHeaders fields;
	http_headers_init (&fields);
	http_headers_set_max_length (&fields, HTTP_HEADERS_LENGTH_MAX);

	size_t sent = 0;
	int error = ENOMEM;

	u8 retval = http_response_message_fields (message, &fields);
	if (!retval) {
		const Http2ResponseHead head = { (unsigned int) message->status, &fields };

		struct iovec part;
		part.iov_base = (void *) message->body;
		part.iov_len = body_length;

		// a head that is followed by its body (a file, the pieces of a stream) does not end the stream
		const bool complete = http_response_is_head (http_receive)
			|| http_response_status_has_no_body (message->status)
			|| (with_body && (http_receive->stream.state != HTTP_STREAM_STATE_STARTED));

		retval = http2_stream_send_head (
			http_receive->http2, &head, &part, body_length ? 1 : 0, complete,
			http_response_send_deadline (http_receive), &sent, &error
		);

		http_response_renew_leave ();
	}

	http_headers_reset (&fields);

	if (retval) {
		http_response_sent_bytes (http_receive, sent);

		http_response_send_failed (http_receive, http_response_stream_operation, error ? error : EPIPE, body_length - sent);
	}

	return retval;

}

static u8 http_response_message_send (
	const HttpReceive *http_receive, const HttpResponseMessage *message,
	const bool with_body
) {

	const size_t body_length = (with_body && !http_response_is_head (http_receive) && message->body) ?
		message->body_length : 0;

	size_t extra_length = 0;
	const char *extra = http_headers_lines (&message->extra, &extra_length);

	if (http_receive->http2) {
		return http_response_message_sent (
			http_receive, message, with_body,
			http_response_message_send_stream (http_receive, message, with_body, body_length),
			message->header_length + extra_length + http_response_header_end_length + body_length
		);
	}

	struct iovec parts[HTTP_RESPONSE_MESSAGE_PARTS];
	parts[0].iov_base = (void *) message->header;
	parts[0].iov_len = message->header_length;
	parts[1].iov_base = (void *) extra;
	parts[1].iov_len = extra_length;
	parts[2].iov_base = (void *) http_response_header_end;
	parts[2].iov_len = http_response_header_end_length;
	parts[3].iov_base = (void *) message->body;
	parts[3].iov_len = body_length;

	const int n_parts = body_length ? HTTP_RESPONSE_MESSAGE_PARTS : HTTP_RESPONSE_MESSAGE_PARTS - 1;

	return http_response_message_sent (
		http_receive, message, with_body,
		http_response_send_vector (http_receive, parts, n_parts),
		message->header_length + extra_length + http_response_header_end_length + body_length
	);

}

static bool http_response_not_modified_keeps (
	const char *line, const size_t line_length, const bool no_etag
) {

	bool keeps = http_response_header_line_is_name (
		line, line_length, http_response_vary_name, sizeof (http_response_vary_name) - 1
	);

	for (size_t i = 0; !keeps && (i < http_response_n_not_modified_headers); i++) {
		keeps = http_response_header_line_is (line, line_length, http_response_not_modified_headers[i]);
	}

	return keeps && !(no_etag && http_response_header_line_is (line, line_length, HTTP_HEADER_ETAG));

}

// copies the status line and the headers that a 304 keeps into the arena
// returns NULL on error
static char *http_response_not_modified_header (
	Arena *arena, const char *header, const size_t header_length,
	const bool no_etag, size_t *copy_length
) {

	char main_header[HTTP_RESPONSE_MAIN_HEADER_SIZE];
	const size_t main_length = http_response_main_header (HTTP_STATUS_NOT_MODIFIED, main_header);

	char *copy = arena ? (char *) arena_alloc (arena, main_length + header_length + 1) : NULL;
	if (copy) {
		char *end = copy;
		(void) memcpy (end, main_header, main_length);
		end += main_length;

		const char *last = header + header_length;
		const char *line = header + http_response_header_line (header, last) + http_response_header_end_length;
		while (line < last) {
			const size_t line_length = http_response_header_line (line, last);
			const size_t with_end = ((size_t) (last - line) > line_length) ?
				line_length + http_response_header_end_length : line_length;

			if (http_response_not_modified_keeps (line, line_length, no_etag)) {
				(void) memcpy (end, line, with_end);
				end += with_end;
			}

			line += with_end;
		}

		*copy_length = (size_t) (end - copy);
	}

	return copy;

}

// the header of a response that was set as bytes has no list: its lines are read to filter them
static char *http_response_message_filter_bytes (
	Arena *arena, const HttpResponseMessage *message,
	const HttpResponseFilter filter, size_t *header_length
) {

	const bool no_etag = (message->weak_etag != NULL);

	return (filter == HTTP_RESPONSE_FILTER_NOT_MODIFIED) ?
		http_response_not_modified_header (arena, message->header, message->header_length, no_etag, header_length) :
		http_response_header_copy_without_body (
			arena, message->header, message->header_length, filter, no_etag, header_length
		);

}

// the message sends only the headers that the filter keeps: its header is written again in the arena
// with the fields of its lists that pass it, and the ones that do not are not found in the message anymore
// returns 0 on success, 1 on error (the message is left as it was)
static u8 http_response_message_filter (
	Arena *arena, HttpResponseMessage *message, const HttpResponseFilter filter
) {

	u8 retval = 1;

	const HttpResponseFilter previous = message->filter;
	message->filter = filter;

	size_t header_length = 0;
	const char *header = message->headers ?
		http_response_message_header (arena, message, &header_length) :
		http_response_message_filter_bytes (arena, message, filter, &header_length);

	if (header) {
		message->header = header;
		message->header_length = header_length;

		retval = 0;
	}

	else {
		message->filter = previous;
	}

	return retval;

}

// answers a conditional request whose representation was not modified
// returns 0 on success, 1 on error
static u8 http_response_send_not_modified (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	u8 retval = 1;

	// the status line of the header that is written is the one of the 304,
	// and only the headers that a 304 keeps are sent
	message->status = HTTP_STATUS_NOT_MODIFIED;

	Arena *arena = http_request_get_arena (http_receive->request);

	// it has the entity tag of the response that it replaces, that would be compressed
	if (
		!(message->compress && http_response_message_weaken_etag (arena, message))
		&& !http_response_message_filter (arena, message, HTTP_RESPONSE_FILTER_NOT_MODIFIED)
	) {
		message->body = NULL;
		message->body_length = 0;

		http_headers_reset (&message->extra);

		http_response_extra_etag (message);

		// a 304 has the Vary of the response that it replaces
		http_response_extra_common (http_receive, message);

		retval = http_response_message_send (http_receive, message, false);
	}

	return retval;

}

// applies the entity tag and the compression of the endpoint to the response
// returns true if the request is answered with 304 instead of the response
static bool http_response_message_transform (
	const HttpReceive *http_receive, HttpResponseMessage *message,
	u8 *retval
) {

	bool answered = false;

	const HttpEndpoint *endpoint = http_receive->endpoint;

	message->compress = endpoint->resolved.compression
		&& http_response_should_compress (http_receive, message);

	if (endpoint->resolved.etag && message->body && http_response_message_uses_etag (http_receive, message)) {
		http_response_message_etag (message);

		if (
			message->etag_length
			&& http_conditional_not_modified (http_receive->request, message->etag, message->etag_length, 0)
		) {
			*retval = http_response_send_not_modified (http_receive, message);
			answered = true;
		}
	}

	if (!answered && message->compress) {
		http_response_message_compress (http_receive, message);

		// a body that was not compressed has the entity tag of its plain bytes
		if (!message->compressed && message->etag_length && !message->etag_in_header) {
			message->etag_length = http_etag_from_data (
				message->body, message->body_length, false, message->etag
			);
		}
	}

	return answered;

}

static bool http_response_header_is_complete (
	const void *header, const size_t header_len
) {

	return header && (header_len >= http_response_headers_end_length)
		&& !memcmp (
			(const char *) header + header_len - http_response_headers_end_length,
			http_response_headers_end, http_response_headers_end_length
		);

}

// a header that cerver can not complete leaves through a stream of HTTP/2 as the fields of its lines,
// with its data, as a response that is complete
static u8 http_response_send_raw_stream (
	const HttpReceive *http_receive, const http_status status,
	const void *header, const size_t header_len,
	const void *data, const size_t body_len
) {

	if (!http_response_output_take (http_receive)) return 1;

	http_response_mark_responded (http_receive);

	// the lists that are joined were already limited
	HttpHeaders fields;
	http_headers_init (&fields);
	http_headers_set_max_length (&fields, HTTP_HEADERS_LENGTH_MAX);

	size_t sent = 0;
	int error = EPROTO;

	u8 retval = http_response_fields_add_lines (&fields, (const char *) header, header_len);
	if (!retval) {
		const Http2ResponseHead head = { (unsigned int) status, &fields };

		struct iovec part;
		part.iov_base = (void *) data;
		part.iov_len = body_len;

		retval = http2_stream_send_head (
			http_receive->http2, &head, &part, body_len ? 1 : 0, true,
			http_response_send_deadline (http_receive), &sent, &error
		);

		http_response_renew_leave ();
	}

	http_headers_reset (&fields);

	if (!retval) http_response_sent (http_receive, status, header_len + body_len);

	else {
		http_response_sent_bytes (http_receive, sent);

		http_response_send_failed (http_receive, http_response_stream_operation, error ? error : EPIPE, body_len - sent);

		((HttpReceive *) http_receive)->status = status;
	}

	return retval;

}

// a header that cerver can not complete is sent as it is, with its data
static u8 http_response_send_raw (
	const HttpReceive *http_receive, const http_status status,
	const void *header, const size_t header_len,
	const void *data, const size_t data_len
) {

	const size_t body_len = (http_response_is_head (http_receive) || !data) ? 0 : data_len;

	if (http_receive->http2) {
		return http_response_send_raw_stream (http_receive, status, header, header_len, data, body_len);
	}

	struct iovec parts[HTTP_RESPONSE_PARTS];
	parts[0].iov_base = (void *) header;
	parts[0].iov_len = header_len;
	parts[1].iov_base = (void *) data;
	parts[1].iov_len = body_len;

	const int n_parts = body_len ? HTTP_RESPONSE_PARTS : 1;

	const u8 retval = http_response_send_vector (http_receive, parts, n_parts);

	if (!retval) http_response_sent (http_receive, status, header_len + body_len);
	else ((HttpReceive *) http_receive)->status = status;

	return retval;

}

// the default headers are the ones of the cerver of the request
static void http_response_message_init (
	HttpResponseMessage *message, const HttpCerver *http_cerver,
	const http_status status, const HttpHeaders *headers,
	const void *header, const size_t header_len,
	const void *data, const size_t data_len
) {

	message->status = status;

	message->headers = headers;
	message->defaults = headers ? http_response_default_headers (http_cerver) : NULL;

	message->filter = HTTP_RESPONSE_FILTER_NONE;

	// the empty line is sent after the headers that cerver adds
	message->header = (const char *) header;
	message->header_length = header_len - http_response_header_end_length;

	message->body = data;
	message->body_length = data ? data_len : 0;

	message->etag[0] = '\0';
	message->etag_length = 0;
	message->etag_in_header = false;
	message->weak_etag = NULL;
	message->weak_etag_length = 0;

	message->compress = false;
	message->compressed = false;

	message->with_length = false;

	// the lists that are joined were already limited
	http_headers_init (&message->extra);
	http_headers_set_max_length (&message->extra, HTTP_HEADERS_LENGTH_MAX);

}

// a body that is sent with the header and without its length is delimited by the close of the connection;
// the one that cerver compressed lost the length of its handler, and gets its own with the headers that are added
static bool http_response_message_ends_with_close (
	const HttpReceive *http_receive, const HttpResponseMessage *message,
	const unsigned int options
) {

	// a stream without chunks (HTTP/1.0 does not have them) ends with the close too, the ones of HTTP/2 have their own end
	if (options & HTTP_RESPONSE_SEND_OPTION_STREAM) {
		return !http_receive->http2 && !http_receive->stream.chunked
			&& !http_response_message_is_framed (http_receive, message, false);
	}

	return !(options & HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY)
		&& !message->compressed
		&& !http_response_message_is_framed (http_receive, message, true);

}

// the default headers of the cerver of the request, for a response whose header was compiled without them
static void http_response_extra_defaults (HttpResponseMessage *message) {

	const HttpHeaderField *field = NULL;
	for (unsigned int idx = 0; (field = http_headers_get (message->defaults, idx)) != NULL; idx++) {
		if (http_response_default_applies (message->headers, message->defaults, field)) {
			size_t name_length = 0;
			const char *name = http_headers_field_name (message->defaults, field, &name_length);

			size_t value_length = 0;
			const char *value = http_headers_field_value (message->defaults, field, &value_length);

			http_response_extra_add_with_name (&message->extra, name, name_length, value, value_length);
		}
	}

}

static void http_response_message_extra (
	const HttpReceive *http_receive, HttpResponseMessage *message,
	const unsigned int options
) {

	// the connection is closed after it anyway, so the response says it with its Connection header
	if (http_response_message_ends_with_close (http_receive, message, options)) {
		((HttpReceive *) http_receive)->keep_alive = false;
	}

	// the header that was written with a filter has them, and the head of a stream of HTTP/2 takes them from their list
	if (
		(options & HTTP_RESPONSE_SEND_OPTION_DEFAULTS)
		&& message->headers && !http_receive->http2
		&& (message->filter == HTTP_RESPONSE_FILTER_NONE)
	) {
		http_response_extra_defaults (message);
	}

	if (message->compressed) http_response_extra_compression (message);

	http_response_extra_etag (message);

	http_response_extra_common (http_receive, message);

	if ((options & HTTP_RESPONSE_SEND_OPTION_STREAM) && http_receive->stream.chunked) {
		http_response_extra_add_header (
			&message->extra, HTTP_HEADER_TRANSFER_ENCODING,
			HTTP_STREAM_CHUNKED_ENCODING, sizeof (HTTP_STREAM_CHUNKED_ENCODING) - 1
		);
	}

}

// where the status of a header starts: "HTTP/1.1 200 OK"
static const char http_response_header_version[] = { "HTTP/" };
#define HTTP_RESPONSE_HEADER_STATUS_START		9
#define HTTP_RESPONSE_HEADER_STATUS_DIGITS		3
#define HTTP_RESPONSE_HEADER_STATUS_BASE		10

static http_status http_response_header_status (
	const char *header, const size_t header_len, const http_status status
) {

	const bool has_status = (header_len >= (HTTP_RESPONSE_HEADER_STATUS_START + HTTP_RESPONSE_HEADER_STATUS_DIGITS))
		&& !memcmp (header, http_response_header_version, sizeof (http_response_header_version) - 1);

	unsigned int value = 0;
	bool valid = has_status;
	for (size_t i = 0; valid && (i < HTTP_RESPONSE_HEADER_STATUS_DIGITS); i++) {
		const char digit = header[HTTP_RESPONSE_HEADER_STATUS_START + i];

		valid = (digit >= '0') && (digit <= '9');
		value = (value * HTTP_RESPONSE_HEADER_STATUS_BASE) + (unsigned int) (digit - '0');
	}

	return valid ? (http_status) value : status;

}

http_status http_response_sent_status (
	const HttpReceive *http_receive, const void *header, const size_t header_len, const http_status status
) {

	return (header && !http_receive->http2) ?
		http_response_header_status ((const char *) header, header_len, status) : status;

}

void http_response_body_ignored (const http_status status) {

	cerver_log_warning (
		"A response with status %u does not have a body, it is sent without the one of its handler",
		(unsigned int) status
	);

}

// a 304 can have the length of the response that it replaces, a 1xx and a 204 have no length (RFC 9110 section 8.6)
static void http_response_message_no_content (const HttpReceive *http_receive, HttpResponseMessage *message) {

	if (
		http_receive->request && http_response_status_has_no_body (message->status)
		&& (message->status != HTTP_STATUS_NOT_MODIFIED)
		&& (
			http_response_message_has (message, HTTP_HEADER_CONTENT_LENGTH)
			|| http_response_message_has (message, HTTP_HEADER_TRANSFER_ENCODING)
		)
	) {
		(void) http_response_message_filter (
			http_request_get_arena (http_receive->request), message, HTTP_RESPONSE_FILTER_NO_CONTENT
		);
	}

}

// a response with the Transfer-Encoding of its handler never has a Content-Length too (RFC 9112 section 6.2). The bytes
// of the handler are sent as they are: a client of HTTP/1.1 reads them with their encoding, and their connection is closed
// after them, cerver does not know if they have their end. A client of HTTP/1.0 does not know any encoding (section 6.1),
// and cerver delimits the files and the streams by itself: they are sent without the one of the handler
// HTTP/2 never sends that header, its fields leave it out
static void http_response_message_encoded (
	const HttpReceive *http_receive, HttpResponseMessage *message, const unsigned int options
) {

	if (
		http_receive->request && !http_receive->http2
		&& (message->filter == HTTP_RESPONSE_FILTER_NONE)
		&& http_response_message_has (message, HTTP_HEADER_TRANSFER_ENCODING)
	) {
		const bool encoded = (http_receive->message.version == HTTP_PROTOCOL_VERSION_1_1)
			&& !(options & (HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY | HTTP_RESPONSE_SEND_OPTION_STREAM));

		(void) http_response_message_filter (
			http_request_get_arena (http_receive->request), message,
			encoded ? HTTP_RESPONSE_FILTER_ENCODED : HTTP_RESPONSE_FILTER_IDENTITY
		);
	}

}

u8 http_response_send_message (
	const HttpReceive *http_receive, const http_status status,
	const HttpHeaders *headers,
	const void *header, const size_t header_len,
	const void *data, const size_t data_len,
	const unsigned int options
) {

	u8 retval = 1;

	// the client ends some responses with their header: the bytes of a body would be the ones of the next response
	const http_status sent = http_response_sent_status (http_receive, header, header_len, status);
	const bool no_body = http_response_status_has_no_body (sent);
	const void *body = no_body ? NULL : data;
	const size_t body_len = no_body ? 0 : data_len;

	if (no_body && data && data_len) http_response_body_ignored (sent);

	// the cache of the endpoint only keeps a whole response of its handler, with the status & the body that are sent
	if (http_receive->cache) {
		http_cache_receive_capture (
			http_receive, sent, headers, body, body_len,
			(options & HTTP_RESPONSE_SEND_OPTION_TRANSFORM)
			&& http_receive->endpoint && http_receive->request
			&& (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_ENDPOINT)
			&& (http_receive->stream.state == HTTP_STREAM_STATE_NONE)
			&& http_response_header_is_complete (header, header_len)
		);
	}

	// the request is still not answered, so the client gets a 500
	if (!header) {
		cerver_log_error ("http_response_send () - The response does not have a header");
	}

	else if (
		!(options & HTTP_RESPONSE_SEND_OPTION_STREAM)
		&& (http_receive->stream.state != HTTP_STREAM_STATE_NONE)
	) {
		cerver_log_error ("http_response_send () - The response is being sent with a stream");
	}

	else if (!http_receive->http_cerver || !http_response_header_is_complete (header, header_len)) {
		retval = http_response_send_raw (http_receive, sent, header, header_len, body, body_len);
	}

	else {
		HttpResponseMessage message;
		http_response_message_init (
			&message, http_receive->http_cerver, sent, headers, header, header_len, body, body_len
		);

		http_response_message_no_content (http_receive, &message);

		http_response_message_encoded (http_receive, &message, options);

		bool answered = false;
		if (
			(options & HTTP_RESPONSE_SEND_OPTION_TRANSFORM)
			&& http_receive->endpoint && http_receive->request
			&& (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_ENDPOINT)
		) {
			answered = http_response_message_transform (http_receive, &message, &retval);
		}

		if (!answered) {
			http_response_message_extra (http_receive, &message, options);

			retval = http_response_message_send (
				http_receive, &message, !(options & HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY)
			);
		}

		http_headers_reset (&message.extra);
	}

	return retval;

}

u8 http_response_send_not_modified_header (
	const HttpReceive *http_receive,
	const void *header, const size_t header_len
) {

	u8 retval = 1;

	if (http_receive->request && http_response_header_is_complete (header, header_len)) {
		HttpResponseMessage message;
		http_response_message_init (
			&message, http_receive->http_cerver, HTTP_STATUS_OK, NULL, header, header_len, NULL, 0
		);

		// the entity tag is copied from the header
		message.etag_in_header = true;

		retval = http_response_send_not_modified (http_receive, &message);

		http_headers_reset (&message.extra);
	}

	return retval;

}

#pragma endregion

#pragma region send

// sends the header and the data without copying them into a single buffer,
// with the headers of the request and the entity tag and the compression of its endpoint
// the response to a HEAD request is sent without its data
// returns 0 on success, 1 on error
static u8 http_response_send_parts (
	const HttpReceive *http_receive, const http_status status,
	const HttpHeaders *headers,
	const void *header, const size_t header_len,
	const void *data, const size_t data_len, const unsigned int options
) {

	return http_response_send_message (
		http_receive, status, headers, header, header_len, data, data_len,
		HTTP_RESPONSE_SEND_OPTION_TRANSFORM | options
	);

}

// the headers of a response are sent with its header,
// but the ones of a header that was set as bytes are only in those bytes
static const HttpHeaders *http_response_sent_headers (const HttpResponse *response) {

	return response->header_is_raw ? NULL : &response->headers;

}

unsigned int http_response_defaults_option (const HttpResponse *response) {

	return response->header_has_defaults ? 0 : HTTP_RESPONSE_SEND_OPTION_DEFAULTS;

}

// sends a response through the connection's socket,
// a compiled response is sent from its single buffer (its header part and its data part),
// any other is sent from its header and its data (the header is compiled if needed)
// returns 0 on success, 1 on error
u8 http_response_send (
	HttpResponse *response,
	const HttpReceive *http_receive
) {

	u8 retval = 1;

	if (response && http_receive && http_receive->cr->connection) {
		if (response->res) {
			// the compiled buffer starts with the header and continues with the data
			const bool split = response->header_len && (response->header_len <= response->res_len);
			const size_t header_len = split ? response->header_len : response->res_len;

			retval = http_response_send_parts (
				http_receive, response->status,
				http_response_sent_headers (response),
				response->res, header_len,
				(const char *) response->res + header_len, response->res_len - header_len,
				http_response_defaults_option (response)
			);
		}

		else {
			// with the default headers of the cerver of the request
			if (!response->header) http_response_compile_header_with_cerver (response, http_receive->http_cerver);

			if (response->header) {
				retval = http_response_send_parts (
					http_receive, response->status,
					http_response_sent_headers (response),
					response->header, response->header_len,
					response->data, response->data_len, http_response_defaults_option (response)
				);
			}
		}
	}

	return retval;

}

// expects a response with an already created header and data
// as this method will send both parts without the need of a continuos response buffer
// use this for maximun efficiency
// returns 0 on success, 1 on error
u8 http_response_send_split (
	HttpResponse *response,
	const HttpReceive *http_receive
) {

	u8 retval = 1;

	if (response && http_receive && http_receive->cr->connection) {
		if (response->header && response->data) {
			retval = http_response_send_parts (
				http_receive, response->status,
				http_response_sent_headers (response),
				response->header, response->header_len,
				response->data, response->data_len, http_response_defaults_option (response)
			);
		}
	}

	return retval;

}

// creates & sends a response through the connection's socket
// returns 0 on success, 1 on error
u8 http_response_create_and_send (
	const http_status status, const void *data, size_t data_len,
	const HttpReceive *http_receive
) {

	u8 retval = 1;

	HttpResponse *response = http_response_create (status, data, data_len);
	if (response) {
		if (!http_response_compile_for_receive (response, http_receive)) {
			retval = http_response_send (response, http_receive);
		}

		http_response_delete (response);
	}

	return retval;

}

// copies the bytes of the file to the socket, from its offset (NULL for the file's current offset),
// until remaining is sent or the file ends, and adds the bytes that were sent to total_sent,
// with the deadline of the response
// sendfile () does not accept MSG_NOSIGNAL, so SIGPIPE is ignored by cerver_start ()
// returns 0 on success, 1 if the file was not sent completely
static u8 http_response_send_file_pipe (
	const HttpReceive *http_receive, const int file_fd,
	off_t *offset, const size_t remaining, size_t *total_sent
) {

	if (!http_response_output_take (http_receive)) return 1;

	size_t sent = 0;
	int error = 0;

	// the file of a request of HTTP/2 is read to leave as the data of its stream
	u8 retval = http_receive->http2 ?
		http2_stream_send_file (
			http_receive->http2, file_fd, offset, remaining,
			http_response_send_deadline (http_receive), &sent, &error
		) :
		socket_send_file_until_cancelled (
			http_receive->cr->connection->socket, file_fd, offset, remaining,
			http_response_send_deadline (http_receive), http_response_send_cancelled (http_receive), &sent, &error
		);

	http_response_renew_leave ();

	*total_sent += sent;

	// a file that ended before its range is sent as it is
	if (retval && !error) retval = 0;

	if (retval) {
		http_response_send_failed (http_receive, "sendfile", error, remaining - sent);
	}

	return retval;

}

// adds the entity tag and the last modification of the file to the response
static void http_response_file_validators (
	HttpResponse *response, const struct stat *filestatus, const char *etag
) {

	if (*etag) (void) http_response_add_header (response, HTTP_HEADER_ETAG, etag);

	char last_modified[HTTP_DATE_SIZE] = { 0 };
	if (http_date_format (filestatus->st_mtime, last_modified)) {
		(void) http_response_add_header (response, HTTP_HEADER_LAST_MODIFIED, last_modified);
	}

}

// opens the file before its header is sent, so one that can not be read is not answered as if it could
// only a regular file has contents to send; a pipe does not block the thread
// returns the fd and the status of the file, -1 on error
static int http_response_file_open (const char *filename, struct stat *filestatus) {

	int file_fd = open (filename, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	if ((file_fd < 0) || fstat (file_fd, filestatus)) {
		const int error = errno;
		char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
		cerver_log_error (
			"Failed to open %s to send it - errno %d (%s)", filename, error,
			strerror_r (error, error_description, sizeof (error_description))
		);
	}

	else if (!S_ISREG (filestatus->st_mode)) {
		cerver_log_error ("Failed to send %s - it is not a regular file", filename);
	}

	else return file_fd;

	if (file_fd > -1) (void) close (file_fd);

	return -1;

}

// the header was already sent, so only the bytes of the file are added to the stats,
// the response ends where its header said when the file still has the expected bytes
static u8 http_response_send_file_actual (
	const HttpReceive *http_receive, const int file_fd, const HttpRange *range
) {

	size_t total_sent = 0;
	off_t offset = range->start;

	const u8 retval = http_response_send_file_pipe (
		http_receive, file_fd, &offset, range->length, &total_sent
	);

	http_response_sent_bytes (http_receive, total_sent);

	if (!retval) http_response_body_sent (http_receive, total_sent, range->length);

	return retval;

}

// the file that is sent, once it was opened
typedef struct HttpResponseFile {

	http_status status;

	const char *filename;
	int fd;
	const struct stat *filestatus;

	// NULL for a file that a handler sends
	const HttpResponseFileOptions *options;

	HttpRange range;

} HttpResponseFile;

// the headers that a 200, a 206 and a 304 have
// returns 1 without the one that says that the file is compressed
static u8 http_response_file_options_headers (
	const HttpReceive *http_receive, HttpResponse *response, const HttpResponseFileOptions *options
) {

	u8 retval = 0;

	if (options) {
		if (options->cache_control) {
			(void) http_response_add_header (response, HTTP_HEADER_CACHE_CONTROL, options->cache_control);
		}

		if (options->compressed) {
			retval = http_response_add_header (
				response, HTTP_HEADER_CONTENT_ENCODING, http_response_file_encoding
			);
		}

		if (options->vary) {
			// a response that already has the header does not get the one of CORS
			const bool cors = http_receive->endpoint && http_receive->endpoint->resolved.cors;
			(void) http_response_header_add_with_name (
				response, http_response_vary_name,
				cors ? http_response_vary_origin_and_encoding : http_response_vary_encoding
			);
		}
	}

	return retval;

}

// the part of the file that the request asks for, only a GET that gets a 200 can ask for one
static HttpRangeResult http_response_file_range (
	const HttpReceive *http_receive, HttpResponseFile *file,
	const char *etag, const size_t etag_length
) {

	HttpRangeResult result = HTTP_RANGE_RESULT_NONE;

	const HttpRequest *request = http_receive->request;

	if (
		(file->status == HTTP_STATUS_OK)
		&& request && (request->method == REQUEST_METHOD_GET)
		&& http_conditional_range_applies (request, etag, etag_length)
	) {
		const String *value = request->headers[HTTP_HEADER_RANGE];
		result = http_range_parse (value->str, value->len, file->filestatus->st_size, &file->range);
	}

	if (result != HTTP_RANGE_RESULT_PARTIAL) {
		file->range.start = 0;
		file->range.length = (size_t) file->filestatus->st_size;
		file->range.file_size = file->filestatus->st_size;
	}

	return result;

}

// returns 1 without one of the headers that a client needs to read the bytes that it gets
static u8 http_response_file_headers (
	const HttpReceive *http_receive, HttpResponse *response, const HttpResponseFile *file, const bool partial
) {

	u8 errors = 0;

	response->status = partial ? HTTP_STATUS_PARTIAL_CONTENT : file->status;

	// the type of a compressed file is the one of its contents
	http_response_add_content_type_header (
		response, http_content_type_from_filename (file->options ? file->options->filename : file->filename)
	);

	http_response_add_content_length_header (response, file->range.length);

	if (partial) {
		errors |= http_response_add_custom_header (
			response, HTTP_HEADER_CONTENT_RANGE, "bytes %lld-%lld/%lld",
			(long long) file->range.start,
			(long long) file->range.start + (long long) file->range.length - 1,
			(long long) file->range.file_size
		);
	}

	if (file->status == HTTP_STATUS_OK) {
		(void) http_response_add_header (response, HTTP_HEADER_ACCEPT_RANGES, http_response_file_ranges_unit);
	}

	errors |= http_response_file_options_headers (http_receive, response, file->options);

	return errors;

}

// a range that starts after the end of the file gets a 416 with the size of the file
static u8 http_response_send_file_unsatisfiable (
	const HttpReceive *http_receive, HttpResponse *response, const off_t file_size
) {

	response->status = HTTP_STATUS_RANGE_NOT_SATISFIABLE;

	(void) http_response_add_custom_header (
		response, HTTP_HEADER_CONTENT_RANGE, "bytes */%lld", (long long) file_size
	);

	(void) http_response_add_content_length_header (response, 0);

	http_response_compile_header_with_cerver (response, http_receive->http_cerver);

	return http_response_send_message (
		http_receive, response->status, &response->headers,
		response->header, response->header_len, NULL, 0, 0
	);

}

// with the threads, a file of HTTP/2 that is not larger than this one leaves with its head, in the same write
static const size_t http_response_stream_file_size = (1 << 15);

// reads a part of a file, without moving its offset
// returns the bytes, NULL when the file can not be read or it ends before
static char *http_response_file_read (const int file_fd, const HttpRange *range) {

	const size_t size = range->length;
	char *bytes = (char *) malloc (size);

	size_t total = 0;
	ssize_t received = bytes ? 1 : 0;
	while ((received > 0) && (total < size)) {
		received = pread (file_fd, bytes + total, size - total, range->start + (off_t) total);
		if (received > 0) total += (size_t) received;
	}

	if (total < size) {
		free (bytes);
		bytes = NULL;
	}

	return bytes;

}

// sends a small file of HTTP/2 with its head, like any other body: with two sends, the threads of the responses of
// a connection wait for each other twice. An event loop already joins the frames that its responses leave
// returns true when the response was sent, with its result in retval
static bool http_response_send_file_small (
	const HttpReceive *http_receive, const HttpResponse *response, const HttpResponseFile *file, u8 *retval
) {

	const size_t size = file->range.length;

	const bool small = http_receive->http2 && size && (size <= http_response_stream_file_size)
		&& (http_receive->cr->cerver->handler_type == CERVER_HANDLER_TYPE_THREADS);

	char *bytes = small ? http_response_file_read (file->fd, &file->range) : NULL;
	const bool sent = (bytes != NULL);
	if (sent) {
		*retval = http_response_send_message (
			http_receive, response->status, &response->headers,
			response->header, response->header_len, bytes, size, 0
		);

		free (bytes);
	}

	return sent;

}

static u8 http_response_send_file_contents (
	const HttpReceive *http_receive, const HttpResponse *response, const HttpResponseFile *file
) {

	u8 retval = 1;

	const bool no_body = http_response_status_has_no_body (response->status);
	if (no_body && file->range.length) http_response_body_ignored (response->status);

	// a HEAD request only receives the header, the same one of a GET, like the ones that are answered with a status
	// without a body
	if (no_body || http_response_is_head (http_receive)) {
		retval = http_response_send_message (
			http_receive, response->status, &response->headers,
			response->header, response->header_len, NULL, 0,
			HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY
		);
	}

	// pipe header
	else if (
		!http_response_send_file_small (http_receive, response, file, &retval)
		&& !http_response_send_message (
			http_receive, response->status, &response->headers,
			response->header, response->header_len, NULL, 0,
			HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY
		)
	) {
		retval = http_response_send_file_actual (http_receive, file->fd, &file->range);
	}

	return retval;

}

static u8 http_response_send_file_opened (
	const HttpReceive *http_receive, HttpResponseFile *file
) {

	u8 retval = 1;

	HttpResponse *response = http_response_get ();
	if (response) {
		char etag[HTTP_ETAG_SIZE] = { 0 };
		const size_t etag_length = http_etag_from_file (file->filestatus, etag);

		// If-None-Match is checked before Range (RFC 9110 section 13.2.2)
		const bool not_modified = (file->status == HTTP_STATUS_OK)
			&& http_conditional_not_modified (
				http_receive->request, etag, etag_length, file->filestatus->st_mtime
			);

		const HttpRangeResult result = http_response_file_range (http_receive, file, etag, etag_length);

		if (!not_modified && (result == HTTP_RANGE_RESULT_UNSATISFIABLE)) {
			retval = http_response_send_file_unsatisfiable (http_receive, response, file->filestatus->st_size);
		}

		else if (!http_response_file_headers (http_receive, response, file, result == HTTP_RANGE_RESULT_PARTIAL)) {
			http_response_file_validators (response, file->filestatus, etag);

			http_response_compile_header_with_cerver (response, http_receive->http_cerver);

			#ifdef HTTP_RESPONSE_DEBUG
			cerver_log_msg ("\n%s\n", (const char *) response->header);
			#endif

			retval = not_modified ?
				http_response_send_not_modified_header (http_receive, response->header, response->header_len) :
				http_response_send_file_contents (http_receive, response, file);
		}

		http_response_return (response);
	}

	return retval;

}

u8 http_response_send_file_with_options (
	const HttpReceive *http_receive,
	const http_status status,
	const char *filename, struct stat *filestatus,
	const HttpResponseFileOptions *options
) {

	u8 retval = 1;

	const int file_fd = http_response_file_open (filename, filestatus);
	if (file_fd > -1) {
		HttpResponseFile file = { status, filename, file_fd, filestatus, options, { 0, 0, 0 } };
		retval = http_response_send_file_opened (http_receive, &file);

		(void) close (file_fd);
	}

	return retval;

}

u8 http_response_send_file_internal (
	const HttpReceive *http_receive,
	const http_status status,
	const char *filename,
	struct stat *filestatus
) {

	return http_response_send_file_with_options (http_receive, status, filename, filestatus, NULL);

}

// opens the selected file and sends it back to the client
// takes care of generating the header based on the file values
// returns 0 on success, 1 on error
u8 http_response_send_file (
	const HttpReceive *http_receive,
	const http_status status,
	const char *filename
) {

	u8 retval = 1;

	// check if file exists
	struct stat filestatus = CERVER_ZERO_INITIALIZER;
	if (!stat (filename, &filestatus)) {
		retval = http_response_send_file_internal (
			http_receive, status,
			filename, &filestatus
		);
	}

	else {
		cerver_log_error (
			"http_response_send_file () - File %s not found!",
			filename
		);
	}

	return retval;

}

// works like http_response_send_file ()
// but generates filename on the fly
u8 http_response_send_file_generate (
	const HttpReceive *http_receive,
	const http_status status,
	const char *format, ...
) {

	u8 retval = 1;

	va_list args;
	va_start (args, format);

	char filename[FILENAME_DEFAULT_SIZE] = { 0 };
	(void) vsnprintf (
		filename, FILENAME_DEFAULT_SIZE,
		format, args
	);

	retval = http_response_send_file (
		http_receive, status, filename
	);

	va_end (args);

	return retval;

}

#pragma endregion

#pragma region render

static const char http_response_type_start[] = { "Content-Type: " };
static const char http_response_length_start[] = { "\r\nContent-Length: " };

// what the lookups of a header that was written directly read
static const HttpHeaders http_response_without_headers = {
	0, NULL, 0, 0, 0, NULL, 0, { { HTTP_HEADER_UNDEFINED, 0, 0, 0 } }, { 0 }
};

// the only headers of the response are the ones that cerver writes, and nothing changes its body,
// so its header can be written without the list of a response; the one of a deferred request too: its output is
// taken where the bytes leave, in http_response_send_vector ()
// not the one of a request that the cache of its endpoint waits for: the cache takes the response, or knows that the
// request was already answered, in http_response_send_message ()
static bool http_response_renders_directly (
	const HttpReceive *http_receive, const http_status status
) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return !http_receive->http2
		&& http_receive->cr->connection
		&& http_receive->http_cerver && !http_receive->http_cerver->response_headers.count
		&& (http_receive->stream.state == HTTP_STREAM_STATE_NONE)
		&& (status <= HTTP_RESPONSE_STATUS_MAX) && !http_response_status_has_no_body (status)
		&& !(
			endpoint
			&& (
				endpoint->resolved.etag || endpoint->resolved.compression || endpoint->resolved.cors
				|| http_receive->cache
			)
		);

}

// the same bytes that the list of a response makes: the main header, the type and the length
// returns the length of the header
static size_t http_response_direct_header (
	const http_status status, const char *type, const size_t type_length,
	const size_t data_len, char *header
) {

	char *end = header + http_response_main_header (status, header);

	end = http_response_bytes_write (end, http_response_type_start, sizeof (http_response_type_start) - 1);
	end = http_response_bytes_write (end, type, type_length);
	end = http_response_bytes_write (end, http_response_length_start, sizeof (http_response_length_start) - 1);
	end += http_response_number_write (end, data_len);
	end = http_response_bytes_write (end, http_response_headers_end, http_response_headers_end_length);

	return (size_t) (end - header);

}

static u8 http_response_render_directly (
	const HttpReceive *http_receive,
	const http_status status, const char *type, const size_t type_length,
	const char *data, const size_t data_len
) {

	char header[HTTP_RESPONSE_HEADER_BUFFER_SIZE];
	const size_t header_len = http_response_direct_header (status, type, type_length, data_len, header);

	#ifdef HTTP_RESPONSE_DEBUG
	cerver_log_msg ("\n%.*s\n", (int) header_len, header);
	#endif

	HttpResponseMessage message;
	http_response_message_init (
		&message, http_receive->http_cerver, status,
		&http_response_without_headers, header, header_len, data, data_len
	);
	message.with_length = true;

	http_response_message_extra (http_receive, &message, 0);

	const u8 retval = http_response_message_send (http_receive, &message, true);

	http_headers_reset (&message.extra);

	return retval;

}

// sends the data with its type and its length as the headers of a response,
// the data is not copied and the response is used again
static u8 http_response_render (
	const HttpReceive *http_receive,
	const http_status status, const ContentType type,
	const char *data, const size_t data_len
) {

	const char *mime = http_content_type_mime (type);
	const size_t mime_length = strlen (mime);

	if (
		(mime_length <= HTTP_RESPONSE_DIRECT_TYPE_MAX)
		&& http_response_renders_directly (http_receive, status)
	) {
		return http_response_render_directly (http_receive, status, mime, mime_length, data, data_len);
	}

	u8 retval = 1;

	HttpResponse *response = http_receive->cr->connection ?
		(HttpResponse *) http_response_new () : NULL;

	if (response) {
		response->status = status;

		(void) http_response_add_content_type_header (response, type);
		(void) http_response_add_content_length_header (response, data_len);

		http_response_compile_header_with_cerver (response, http_receive->http_cerver);

		#ifdef HTTP_RESPONSE_DEBUG
		cerver_log_msg ("\n%s\n", (const char *) response->header);
		#endif

		if (response->header) {
			retval = http_response_send_parts (
				http_receive, status, &response->headers,
				response->header, response->header_len,
				data, data_len, 0
			);
		}

		http_response_delete (response);
	}

	return retval;

}

// sends the selected text back to the user
// this methods takes care of generating a repsonse with text/html content type
// returns 0 on success, 1 on error
u8 http_response_render_text (
	const HttpReceive *http_receive,
	const http_status status,
	const char *text, const size_t text_len
) {

	u8 retval = 1;

	if (http_receive && text) {
		retval = http_response_render (
			http_receive, status, HTTP_CONTENT_TYPE_HTML, text, text_len
		);
	}

	return retval;

}

// sends the selected json back to the user
// this methods takes care of generating a repsonse with application/json content type
// returns 0 on success, 1 on error
u8 http_response_render_json (
	const HttpReceive *http_receive,
	const http_status status,
	const char *json, const size_t json_len
) {

	u8 retval = 1;

	if (http_receive && json) {
		retval = http_response_render (
			http_receive, status, HTTP_CONTENT_TYPE_JSON, json, json_len
		);
	}

	return retval;

}

#pragma endregion

#pragma region videos

static ContentType http_response_handle_video_content (
	const char *filename
) {

	ContentType content_type = HTTP_CONTENT_TYPE_MP4;

	unsigned int ext_len = 0;
	const char *ext = files_get_file_extension_reference (
		filename, &ext_len
	);

	if (ext) {
		content_type = http_content_type_with_extension (ext);
	}

	return content_type;

}

// the headers of the whole video, a 200 has no Content-Range
static void http_response_add_video_whole_headers (
	HttpResponse *response,
	const ContentType content_type, const BytesRange *bytes_range
) {

	(void) http_response_add_header (response, HTTP_HEADER_ACCEPT_RANGES, "bytes");

	(void) http_response_add_content_type_header (response, content_type);

	(void) http_response_add_content_length_header (response, (const size_t) bytes_range->chunk_size);

}

// pipes the bytes of the range after the header was sent
static u8 http_response_handle_video_pipe (
	const HttpReceive *http_receive, const int video_fd,
	BytesRange *bytes_range
) {

	size_t total_sent = 0;
	const u8 retval = http_response_send_file_pipe (
		http_receive, video_fd,
		&bytes_range->start, (size_t) bytes_range->chunk_size,
		&total_sent
	);

	// the header was already added to the stats
	http_response_sent_bytes (http_receive, total_sent);

	if (!retval) {
		http_response_body_sent (
			http_receive, total_sent, (size_t) bytes_range->chunk_size
		);
	}

	return retval;

}

// a 206 with the range, or a 200 with the whole video
static u8 http_response_handle_video_internal (
	const HttpReceive *http_receive,
	const char *filename, const int video_fd,
	BytesRange *bytes_range,
	const http_status status
) {

	u8 retval = 1;

	HttpResponse *response = http_response_get ();
	if (response) {
		response->status = status;

		const ContentType content_type = http_response_handle_video_content (filename);
		if (status == HTTP_STATUS_PARTIAL_CONTENT) http_response_add_video_headers (response, content_type, bytes_range);
		else http_response_add_video_whole_headers (response, content_type, bytes_range);

		http_response_compile_header_with_cerver (response, http_receive->http_cerver);

		// an empty video has no bytes to pipe, and a HEAD request only receives the header, the same one of a GET
		const bool head = http_response_is_head (http_receive);
		const bool piped = bytes_range->chunk_size && !head;

		retval = http_response_send_message (
			http_receive, response->status, &response->headers,
			response->header, response->header_len, NULL, 0,
			(piped || head) ? HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY : 0
		);

		if (!retval && piped) retval = http_response_handle_video_pipe (http_receive, video_fd, bytes_range);

		http_response_return (response);
	}

	return retval;

}

// a range that starts after the end of the video gets a 416 with the size of the video
static u8 http_response_handle_video_unsatisfiable (
	const HttpReceive *http_receive, const BytesRange *bytes_range
) {

	u8 retval = 1;

	HttpResponse *response = http_response_get ();
	if (response) {
		response->status = HTTP_STATUS_RANGE_NOT_SATISFIABLE;

		(void) http_response_add_custom_header (
			response, HTTP_HEADER_CONTENT_RANGE, "bytes */%ld", bytes_range->file_size
		);

		(void) http_response_add_content_length_header (response, 0);

		http_response_compile_header_with_cerver (response, http_receive->http_cerver);

		retval = http_response_send_message (
			http_receive, response->status, &response->headers,
			response->header, response->header_len, NULL, 0,
			HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY
		);

		http_response_return (response);
	}

	return retval;

}

// bytes=N- sends at most the video chunk size of the cerver bytes, and never after the last one of the video
static void http_response_video_range_open (BytesRange *bytes_range, const size_t chunk_size) {

	const long last = bytes_range->file_size - 1;

	// a start after the end of the video is answered with 416, it can be the biggest number
	const bool cut = (bytes_range->start <= last) && (chunk_size <= (size_t) (last - bytes_range->start));

	bytes_range->end = cut ? (bytes_range->start + (long) chunk_size - 1) : last;

}

// bytes=N-M includes M, and ends with the video (it sent one byte less and read after its end)
static void http_response_video_range_full (BytesRange *bytes_range) {

	const long last = bytes_range->file_size - 1;
	if (bytes_range->end > last) bytes_range->end = last;

}

// the last bytes of the file, all of it when the file is smaller than the suffix:
// the end of the range was the number of bytes, it becomes the last byte of the video
static void http_response_video_range_suffix (BytesRange *bytes_range) {

	const long suffix = (bytes_range->end < bytes_range->file_size) ?
		bytes_range->end : bytes_range->file_size;

	bytes_range->start = bytes_range->file_size - suffix;
	bytes_range->end = bytes_range->file_size - 1;

}

// the range of the video with its last byte, its size is what is sent
static void http_response_video_range_resolve (BytesRange *bytes_range, const size_t chunk_size) {

	switch (bytes_range->type) {
		case HTTP_RANGE_TYPE_EMPTY:
		case HTTP_RANGE_TYPE_FIRST:
			http_response_video_range_open (bytes_range, chunk_size);
			break;

		case HTTP_RANGE_TYPE_FULL:
			http_response_video_range_full (bytes_range);
			break;

		case HTTP_RANGE_TYPE_SUFFIX:
			http_response_video_range_suffix (bytes_range);
			break;

		// without a range (or with an invalid one) the whole video
		default:
			bytes_range->start = 0;
			bytes_range->end = bytes_range->file_size - 1;
			break;
	}

	bytes_range->chunk_size = bytes_range->end - bytes_range->start + 1;

}

// RFC 9110: without a valid range the whole video with 200, a range inside the video with 206,
// and one that starts after its end with 416 (it sent a 206 for everything)
static u8 http_response_handle_video_answer (
	const HttpReceive *http_receive,
	const char *filename, const int video_fd,
	BytesRange *bytes_range
) {

	u8 retval = 1;

	if (bytes_range->type == HTTP_RANGE_TYPE_NONE) {
		retval = http_response_handle_video_internal (http_receive, filename, video_fd, bytes_range, HTTP_STATUS_OK);
	}

	else if (bytes_range->start < bytes_range->file_size) {
		retval = http_response_handle_video_internal (
			http_receive, filename, video_fd, bytes_range, HTTP_STATUS_PARTIAL_CONTENT
		);
	}

	else {
		retval = http_response_handle_video_unsatisfiable (http_receive, bytes_range);
	}

	return retval;

}

// bytes=N-M with M before N is not a range, the request gets the whole video
static void http_response_video_range_check (BytesRange *bytes_range) {

	if ((bytes_range->type == HTTP_RANGE_TYPE_FULL) && (bytes_range->end < bytes_range->start)) {
		bytes_range->type = HTTP_RANGE_TYPE_NONE;
	}

}

// handles the transmission of a video to the client
// returns 0 on success, 1 on error
u8 http_response_handle_video (
	const HttpReceive *http_receive,
	const char *filename
) {

	u8 retval = 1;

	struct stat filestats = CERVER_ZERO_INITIALIZER;
	const int video_fd = http_response_file_open (filename, &filestats);
	if (video_fd > -1) {
		BytesRange bytes_range = {
			.file_size = filestats.st_size,
			.type = HTTP_RANGE_TYPE_NONE,
			.start = 0, .end = 0,
			.chunk_size = 0
		};

		// RFC 9110: only a GET has a range
		if (!http_response_is_head (http_receive)) {
			(void) http_request_get_bytes_range (http_receive->request, &bytes_range);
		}

		http_response_video_range_check (&bytes_range);
		http_response_video_range_resolve (&bytes_range, http_receive->http_cerver->video_chunk_size);

		retval = http_response_handle_video_answer (http_receive, filename, video_fd, &bytes_range);

		(void) close (video_fd);
	}

	return retval;

}

// works like http_response_handle_video ()
// but generates filename on the fly
u8 http_response_handle_video_generate (
	const HttpReceive *http_receive,
	const char *format, ...
) {

	u8 retval = 1;

	va_list args;
	va_start (args, format);

	char filename[FILENAME_DEFAULT_SIZE] = { 0 };
	(void) vsnprintf (
		filename, FILENAME_DEFAULT_SIZE,
		format, args
	);

	retval = http_response_handle_video (
		http_receive, filename
	);

	va_end (args);

	return retval;

}

#pragma endregion

#pragma region json

static HttpResponse *http_response_create_json_common (
	const http_status status,
	const char *json, const size_t json_len
) {

	HttpResponse *response = (HttpResponse *) http_response_new ();
	if (response) {
		response->status = status;

		// add headers
		(void) http_response_add_content_type_header (
			response, HTTP_CONTENT_TYPE_JSON
		);

		(void) http_response_add_content_length_header (
			response, json_len
		);

		// add body
		response->data = (char *) json;
		response->data_len = json_len;
		response->data_ref = true;

		// generate response
		(void) http_response_compile (response);
	}

	return response;

}

// creates a HTTP response with the defined status code
// with a custom json message body
// returns a new HTTP response instance ready to be sent
HttpResponse *http_response_create_json (
	const http_status status, const char *json, const size_t json_len
) {

	return json ? http_response_create_json_common (
		status, json, json_len
	) : NULL;

}

// the body { "key": value } of the json responses,
// the key and a string value are escaped by the json library,
// a real is written without the locale, and a NaN or an infinite value is an error
// it takes the value, as json_object_set_new () does
// returns the body allocated with malloc (), or NULL on error
static char *http_response_json_body (const char *key, json_t *value) {

	char *body = NULL;

	json_t *json = json_object ();
	if (json && value) {
		// the value is released by the object, also when it fails to set it
		if (!json_object_set_new (json, key, value)) {
			body = json_dumps (json, HTTP_RESPONSE_JSON_DUMP_FLAGS);
		}
	}

	else {
		json_decref (value);
	}

	json_decref (json);

	return body;

}

// the response owns the json, so its data is never left dangling,
// a response that is compiled again or sent in parts still has its body
static HttpResponse *http_response_create_json_owned (
	const http_status status, char *json
) {

	HttpResponse *response = NULL;

	if (json) {
		response = http_response_create_json_common (
			status, json, strlen (json)
		);

		if (response) response->data_ref = false;
		else free (json);
	}

	return response;

}

HttpResponse *http_response_create_json_key_value (
	const http_status status, const char *key, const char *value
) {

	return (key && value) ? http_response_create_json_owned (
		status, http_response_json_body (key, json_string (value))
	) : NULL;

}

// creates a HTTP response with the defined status code
// with a json body of type { "key": int_value }
// returns a new HTTP response instance ready to be sent
HttpResponse *http_response_json_int_value (
	const http_status status, const char *key, const int value
) {

	return key ? http_response_create_json_owned (
		status, http_response_json_body (key, json_integer ((json_int_t) value))
	) : NULL;

}

// sends a HTTP response with custom status code
// with a json body of type { "key": int_value }
// returns 0 on success, 1 on error
u8 http_response_json_int_value_send (
	const HttpReceive *http_receive,
	const http_status status, const char *key, const int value
) {

	u8 retval = 1;

	HttpResponse *response = http_response_json_int_value (
		status, key, value
	);

	if (response) {
		#ifdef HTTP_RESPONSE_DEBUG
		http_response_print (response);
		#endif
		retval = http_response_send (response, http_receive);
		http_response_delete (response);
	}

	return retval;

}

// creates a HTTP response with the defined status code
// with a json body of type { "key": large_int_value }
// returns a new HTTP response instance ready to be sent
HttpResponse *http_response_json_large_int_value (
	const http_status status, const char *key, const long value
) {

	return key ? http_response_create_json_owned (
		status, http_response_json_body (key, json_integer ((json_int_t) value))
	) : NULL;

}

// sends a HTTP response with custom status code
// with a json body of type { "key": large_int_value }
// returns 0 on success, 1 on error
u8 http_response_json_large_int_value_send (
	const HttpReceive *http_receive,
	const http_status status, const char *key, const long value
) {

	u8 retval = 1;

	HttpResponse *response = http_response_json_large_int_value (
		status, key, value
	);

	if (response) {
		#ifdef HTTP_RESPONSE_DEBUG
		http_response_print (response);
		#endif
		retval = http_response_send (response, http_receive);
		http_response_delete (response);
	}

	return retval;

}

// creates a HTTP response with the defined status code
// with a json body of type { "key": double_value }
// returns a new HTTP response instance ready to be sent
HttpResponse *http_response_json_real_value (
	const http_status status, const char *key, const double value
) {

	return key ? http_response_create_json_owned (
		status, http_response_json_body (key, json_real (value))
	) : NULL;

}

// sends a HTTP response with custom status code
// with a json body of type { "key": double_value }
// returns 0 on success, 1 on error
u8 http_response_json_real_value_send (
	const HttpReceive *http_receive,
	const http_status status, const char *key, const double value
) {

	u8 retval = 1;

	HttpResponse *response = http_response_json_real_value (
		status, key, value
	);

	if (response) {
		#ifdef HTTP_RESPONSE_DEBUG
		http_response_print (response);
		#endif
		retval = http_response_send (response, http_receive);
		http_response_delete (response);
	}

	return retval;

}

// creates a HTTP response with the defined status code
// with a json body of type { "key": bool_value }
// returns a new HTTP response instance ready to be sent
HttpResponse *http_response_json_bool_value (
	const http_status status, const char *key, const bool value
) {

	return key ? http_response_create_json_owned (
		status, http_response_json_body (key, json_boolean (value))
	) : NULL;

}

// sends a HTTP response with custom status code
// with a json body of type { "key": bool_value }
// returns 0 on success, 1 on error
u8 http_response_json_bool_value_send (
	const HttpReceive *http_receive,
	const http_status status, const char *key, const bool value
) {

	u8 retval = 1;

	HttpResponse *response = http_response_json_bool_value (
		status, key, value
	);

	if (response) {
		#ifdef HTTP_RESPONSE_DEBUG
		http_response_print (response);
		#endif
		retval = http_response_send (response, http_receive);
		http_response_delete (response);
	}

	return retval;

}

// a message that is not valid UTF-8 can not be json, there is no response
static HttpResponse *http_response_json_internal (
	const http_status status, const char *key, const char *value
) {

	char *json = http_response_json_body (key, json_string (value));
	if (!json) return NULL;

	HttpResponse *response = (HttpResponse *) http_response_new ();
	if (!response) {
		free (json);
	}

	else {
		response->status = status;

		// body
		response->data = json;
		response->data_len = strlen (json);

		http_response_json_header (response);
	}

	return response;

}

// the responses that are returned to be reused are compiled into a single buffer
static HttpResponse *http_response_json_internal_compiled (
	const http_status status, const char *key, const char *value
) {

	HttpResponse *response = http_response_json_internal (status, key, value);
	if (response) (void) http_response_compile (response);

	return response;

}

// creates a http response with the defined status code ready to be sent
// and a data (body) with a json message of type { msg: "your message" }
HttpResponse *http_response_json_msg (
	const http_status status, const char *msg
) {

	return msg ? http_response_json_internal_compiled (status, "msg", msg) : NULL;

}

// creates and sends a http json message response with the defined status code & message
// returns 0 on success, 1 on error
u8 http_response_json_msg_send (
	const HttpReceive *http_receive,
	const http_status status, const char *msg
) {

	u8 retval = 1;

	HttpResponse *response = msg ? http_response_json_internal (status, "msg", msg) : NULL;
	if (response) {
		#ifdef HTTP_RESPONSE_DEBUG
		http_response_print (response);
		#endif
		retval = http_response_send (response, http_receive);
		http_response_delete (response);
	}

	return retval;

}

// creates a http response with the defined status code ready to be sent
// and a data (body) with a json message of type { error: "your error message" }
HttpResponse *http_response_json_error (
	const http_status status, const char *error_msg
) {

	return error_msg ? http_response_json_internal_compiled (status, "error", error_msg) : NULL;

}

// creates and sends a http json error response with the defined status code & message
// returns 0 on success, 1 on error
u8 http_response_json_error_send (
	const HttpReceive *http_receive,
	const http_status status, const char *error_msg
) {

	u8 retval = 1;

	HttpResponse *response = error_msg ? http_response_json_internal (status, "error", error_msg) : NULL;
	if (response) {
		#ifdef HTTP_RESPONSE_DEBUG
		http_response_print (response);
		#endif
		retval = http_response_send (response, http_receive);
		http_response_delete (response);
	}

	return retval;

}

// creates a http response with the defined status code ready to be sent
// and a data (body) with a json meesage of type { key: value }
HttpResponse *http_response_json_key_value (
	const http_status status, const char *key, const char *value
) {

	return (key && value) ? http_response_json_internal_compiled (status, key, value) : NULL;

}

// creates and sends a http custom json response with the defined status code & key-value
// returns 0 on success, 1 on error
u8 http_response_json_key_value_send (
	const HttpReceive *http_receive,
	const http_status status, const char *key, const char *value
) {

	u8 retval = 1;

	HttpResponse *response = (key && value) ? http_response_json_internal (status, key, value) : NULL;
	if (response) {
		#ifdef HTTP_RESPONSE_DEBUG
		http_response_print (response);
		#endif
		retval = http_response_send (response, http_receive);
		http_response_delete (response);
	}

	return retval;

}

// a body that can not be copied is an error, not a response with uninitialized bytes
static HttpResponse *http_response_json_custom_internal (
	const http_status status, const char *json
) {

	char *body = strdup (json);
	if (!body) return NULL;

	HttpResponse *response = (HttpResponse *) http_response_new ();
	if (!response) {
		free (body);
	}

	else {
		response->status = status;

		// body
		response->data = body;
		response->data_len = strlen (body);

		// header
		http_response_json_header (response);
	}

	return response;

}

// creates a http response with the defined status code and the body with the custom json
HttpResponse *http_response_json_custom (
	const http_status status, const char *json
) {

	HttpResponse *response = NULL;
	if (json) {
		response = http_response_json_custom_internal (status, json);

		if (response) (void) http_response_compile (response);
	}

	return response;

}

// creates and sends a http custom json response with the defined status code
// returns 0 on success, 1 on error
u8 http_response_json_custom_send (
	const HttpReceive *http_receive,
	const http_status status, const char *json
) {

	u8 retval = 1;

	if (http_receive && json) {
		HttpResponse *response = http_response_json_custom_internal (status, json);
		if (response) {
			#ifdef HTTP_RESPONSE_DEBUG
			(void) printf ("\n%.*s", (int) response->header_len, (char *) response->header);
			(void) printf ("\n%.*s\n\n", (int) response->data_len, (char *) response->data);
			#endif
			retval = http_response_send_split (response, http_receive);
			http_response_delete (response);
		}
	}

	return retval;

}

static HttpResponse *http_response_json_custom_reference_internal (
	const http_status status,
	const char *json, const size_t json_len
) {

	HttpResponse *response = (HttpResponse *) http_response_new ();
	if (response) {
		response->status = status;

		// body
		response->data_ref = true;
		response->data = (char *) json;
		response->data_len = json_len;

		// header
		http_response_json_header (response);
	}

	return response;

}

// creates a http response with the defined status code
// and the body with a reference to a custom json
HttpResponse *http_response_json_custom_reference (
	const http_status status,
	const char *json, const size_t json_len
) {

	HttpResponse *response = NULL;
	if (json) {
		response = http_response_json_custom_reference_internal (
			status,
			json, json_len
		);

		(void) http_response_compile (response);
	}

	return response;

}

// creates and sends a http custom json reference response with the defined status code
// returns 0 on success, 1 on error
u8 http_response_json_custom_reference_send (
	const HttpReceive *http_receive,
	const http_status status,
	const char *json, const size_t json_len
) {

	u8 retval = 1;

	if (http_receive && json) {
		HttpResponse *response = http_response_json_custom_reference_internal (
			status,
			json, json_len
		);

		if (response) {
			#ifdef HTTP_RESPONSE_DEBUG
			(void) printf ("\n%.*s", (int) response->header_len, (char *) response->header);
			(void) printf ("\n%.*s\n\n", (int) response->data_len, (char *) response->data);
			#endif
			retval = http_response_send_split (response, http_receive);
			http_response_delete (response);
		}
	}

	return retval;

}

#pragma endregion

#pragma region main

static unsigned int http_responses_init_pool (void) {

	unsigned int retval = 1;

	producer->pool = pool_create (http_response_delete);
	if (producer->pool) {
		pool_set_create (producer->pool, http_response_new);
		pool_set_produce_if_empty (producer->pool, true);
		if (!pool_init (
			producer->pool, http_response_new, HTTP_RESPONSE_POOL_INIT
		)) {
			retval = 0;
		}

		else {
			cerver_log_error ("Failed to init HTTP responses pool!");
		}
	}

	else {
		cerver_log_error ("Failed to create HTTP responses pool!");
	}

	return retval;

}

unsigned int http_responses_init (
	const HttpCerver *http_cerver
) {

	unsigned int retval = 1;

	http_response_headers_max_set (http_cerver);

	producer = http_response_producer_new (http_cerver);
	if (producer) {
		retval = http_responses_init_pool ();
	}

	return retval;

}

// a reader of the whitelist of the cerver that ends finishes before it is replaced (and released)
void http_responses_follow (
	const HttpCerver *ended, const HttpCerver *alive
) {

	(void) pthread_rwlock_wrlock (&producer_lock);

	if (producer && (http_response_producer_cerver () == ended)) {
		__atomic_store_n (&producer->http_cerver, alive, __ATOMIC_RELEASE);
		http_response_headers_max_set (alive);
	}

	(void) pthread_rwlock_unlock (&producer_lock);

}

void http_responses_end (void) {

	(void) pthread_rwlock_wrlock (&producer_lock);

	http_response_producer_delete (producer);
	producer = NULL;

	http_response_headers_max_set (NULL);

	(void) pthread_rwlock_unlock (&producer_lock);

}

static const char http_response_service_unavailable[] = HTTP_RESPONSE_SERVICE_UNAVAILABLE;

// sends HTTP_RESPONSE_SERVICE_UNAVAILABLE without blocking
// returns 0 on success, 1 on error
u8 http_response_send_service_unavailable (const int sock_fd) {

	u8 retval = 1;

	if (sock_fd >= 0) {
		const size_t length = sizeof (http_response_service_unavailable) - 1;

		const ssize_t sent = send (
			sock_fd,
			http_response_service_unavailable, length,
			MSG_NOSIGNAL | MSG_DONTWAIT
		);

		retval = (sent == (ssize_t) length) ? 0 : 1;
	}

	return retval;

}

// the 503 of a request that the cerver can not run, with each one of the seconds that its client is asked to wait
// every one of the seconds has a digit
#define HTTP_RESPONSE_UNAVAILABLE_RETRY(seconds)				\
	"HTTP/1.1 503 Service Unavailable\r\n"						\
	"Content-Type: application/json\r\n"						\
	"Content-Length: 33\r\n"									\
	"Retry-After: " seconds "\r\n"								\
	HTTP_RESPONSE_CONNECTION_CLOSE_HEADER						\
	"\r\n"														\
	HTTP_RESPONSE_SERVICE_UNAVAILABLE_BODY

static const char *const http_response_unavailable_retries[] = {
	HTTP_RESPONSE_UNAVAILABLE_RETRY ("1"),
	HTTP_RESPONSE_UNAVAILABLE_RETRY ("2"),
	HTTP_RESPONSE_UNAVAILABLE_RETRY ("3")
};

static const char *const http_response_unavailable_seconds[] = { "1", "2", "3" };

#define HTTP_RESPONSE_UNAVAILABLE_RETRIES		\
	(sizeof (http_response_unavailable_retries) / sizeof (http_response_unavailable_retries[0]))

// the next one of them, atomic
static unsigned int http_response_unavailable_turn = 0;

// the clients of a cerver that has more requests than it can handle are asked to come back at different times, in
// turns: all of them at once would fill it again
static unsigned int http_response_unavailable_next (void) {

	return __atomic_fetch_add (&http_response_unavailable_turn, 1, __ATOMIC_RELAXED) % HTTP_RESPONSE_UNAVAILABLE_RETRIES;

}

const char *http_response_unavailable_retry_after (void) {

	return http_response_unavailable_seconds[http_response_unavailable_next ()];

}

u8 http_response_send_unavailable (const HttpReceive *http_receive) {

	// every one of them has the size of the response of a second
	struct iovec part = {
		(void *) http_response_unavailable_retries[http_response_unavailable_next ()],
		sizeof (http_response_service_unavailable) - 1
	};

	// the response to a HEAD only has the headers
	if (http_response_is_head (http_receive)) {
		part.iov_len = (size_t) (strstr (http_response_service_unavailable, "\r\n\r\n") - http_response_service_unavailable)
			+ strlen ("\r\n\r\n");
	}

	return http_response_send_pieces_status (
		http_receive, HTTP_STATUS_SERVICE_UNAVAILABLE, &part, 1
	);

}

#pragma endregion
