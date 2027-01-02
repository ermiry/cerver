#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <poll.h>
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
#include "cerver/core/start.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/public.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/core/utils.h"
#include "cerver/http/headers/buffer.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/http3/session.h"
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

#include "cerver/json/json.h"
#include "cerver/json/writer.h"

#include "cerver/utils/utils.h"

// the json bodies that are written in the stack before they are copied,
// a longer one is written again in memory of its size
#define HTTP_RESPONSE_JSON_BODY_SIZE		256

// the version of the clients that close their connection unless its response says "keep-alive": HTTP/1.0
#define HTTP_RESPONSE_KEEP_ALIVE_VERSION_MAJOR		1
#define HTTP_RESPONSE_KEEP_ALIVE_VERSION_MINOR		0

// the memory of the fields of the head of a response of HTTP/2, and how much it grows
#define HTTP_RESPONSE_HEAD_MIN_SIZE					(1 << 9)
#define HTTP_RESPONSE_HEAD_GROWTH					2

#define HTTP_RESPONSE_DECIMAL_BASE					10

// the Server header that every response of cerver has, as the field of a head of HTTP/2
static const char http_response_server_name[] = "Server";
static const char http_response_server_value[] = "Cerver/" CERVER_VERSION;

// the responses that the HTTP cervers of the process share, it exists while one of them does;
// a response belongs to no cerver: the headers and the origins of a cerver are the ones of the request that sends it
static Pool *http_responses_pool = NULL;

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
	response->incomplete = false;

	response->header = NULL;
	response->header_len = 0;
	response->header_is_raw = false;
	response->header_buffer[0] = '\0';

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
	response->incomplete = false;

	http_response_header_release (response);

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
// without an HTTP cerver there is no pool to take it from (it crashed)
HttpResponse *http_response_get (void) {

	return http_responses_pool ? (HttpResponse *) pool_pop (http_responses_pool) : NULL;

}

// correctly disposes a HTTP response,
// a response that no pool takes is released (it was lost)
void http_response_return (HttpResponse *response) {

	if (response) {
		http_response_reset (response);

		if (!http_responses_pool || pool_push (http_responses_pool, response)) {
			http_response_delete (response);
		}
	}

}

static void http_response_headers_changed (HttpResponse *response);

// sets the HTTP response's status code to be used in the header
void http_response_set_status (
	HttpResponse *response, const CerverHttpStatus status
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

// the header that was compiled before a change is not the one of the response; a header that was not added is logged,
// and the response keeps the ones that it had
// returns 0 on success, 1 on error
static u8 http_response_header_changed (
	HttpResponse *response, const u8 result,
	const char *name, const char *value, const size_t value_length
) {

	if (result) http_headers_log_rejected (&response->headers, name, value, value_length);
	else http_response_headers_changed (response);

	return result;

}

static u8 http_response_header_set_value (
	HttpResponse *response, const CerverHttpHeader type,
	const char *value, const size_t value_length
) {

	return http_response_header_changed (
		response, http_headers_set (&response->headers, type, value, value_length),
		cerver_http_header_to_string (type), value, value_length
	);

}

u8 http_response_header_set (
	HttpResponse *response, const CerverHttpHeader type, const char *value
) {

	u8 retval = 1;

	if (response && value) {
		retval = http_response_header_set_value (response, type, value, strlen (value));
	}

	return retval;

}

u8 http_response_header_add (
	HttpResponse *response, const CerverHttpHeader type, const char *value
) {

	u8 retval = 1;

	if (response && value) {
		const size_t value_length = strlen (value);

		retval = http_response_header_changed (
			response, http_headers_add (&response->headers, type, value, value_length),
			cerver_http_header_to_string (type), value, value_length
		);
	}

	return retval;

}

unsigned int http_response_header_remove (
	HttpResponse *response, const CerverHttpHeader type
) {

	unsigned int removed = 0;

	if (response) {
		removed = http_headers_remove (&response->headers, type);

		if (removed) http_response_headers_changed (response);
	}

	return removed;

}

unsigned int http_response_header_count (
	const HttpResponse *response, const CerverHttpHeader type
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
	const HttpResponse *response, const CerverHttpHeader type,
	const unsigned int position, size_t *value_length
) {

	return http_response_header_field_value (
		response,
		response ? http_headers_find (&response->headers, type, position) : NULL,
		value_length
	);

}

// the headers that say where a response ends: a second one of them could make its client find another end
static const char *const http_response_managed_headers[] = {
	"Connection", "Content-Length", "Transfer-Encoding"
};

static const size_t http_response_n_managed_headers = (
	sizeof (http_response_managed_headers) / sizeof (const char *)
);

bool http_response_header_is_managed (const char *name) {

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
		const size_t value_length = strlen (value);

		retval = http_response_header_changed (
			response, http_headers_set_with_name (&response->headers, name, strlen (name), value, value_length),
			name, value, value_length
		);
	}

	return retval;

}

u8 http_response_header_add_with_name (
	HttpResponse *response, const char *name, const char *value
) {

	u8 retval = 1;

	if (response && name && value) {
		const size_t value_length = strlen (value);

		retval = http_response_header_changed (
			response, http_headers_add_with_name (&response->headers, name, strlen (name), value, value_length),
			name, value, value_length
		);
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

// sets a header of the response, like http_response_header_set ()
// returns 0 on success, 1 on error
u8 http_response_add_header (
	HttpResponse *response,
	const CerverHttpHeader type, const char *actual_header
) {

	return http_response_header_set (response, type, actual_header);

}

static u8 http_response_header_format_long (
	HttpResponse *response, const CerverHttpHeader type,
	const char *format, va_list args, const size_t length
) CERVER_PRINTF_FORMAT (3, 0);

static u8 http_response_header_format (
	HttpResponse *response, const CerverHttpHeader type,
	const char *format, va_list args
) CERVER_PRINTF_FORMAT (3, 0);

// a value that is longer than the buffer of http_response_header_format (); one that never fits is not written
static u8 http_response_header_format_long (
	HttpResponse *response, const CerverHttpHeader type,
	const char *format, va_list args, const size_t length
) {

	u8 retval = 1;

	char *value = (length <= response->headers.max_length) ? (char *) malloc (length + 1) : NULL;
	if (value) {
		(void) vsnprintf (value, length + 1, format, args);

		retval = http_response_header_set_value (response, type, value, length);

		free (value);
	}

	else {
		cerver_log_warning (
			"The %s header was not added, its value has %zu bytes and the headers can have %zu",
			cerver_http_header_to_string (type), length, response->headers.max_length
		);
	}

	return retval;

}

static u8 http_response_header_format (
	HttpResponse *response, const CerverHttpHeader type,
	const char *format, va_list args
) {

	u8 retval = 1;

	// the arguments are read again when the value does not fit in the buffer
	va_list again;
	va_copy (again, args);

	char value[HTTP_RESPONSE_HEADER_FORMAT_SIZE];
	const int length = vsnprintf (value, HTTP_RESPONSE_HEADER_FORMAT_SIZE, format, args);

	if (length >= 0) {
		retval = (length < HTTP_RESPONSE_HEADER_FORMAT_SIZE) ?
			http_response_header_set_value (response, type, value, (size_t) length) :
			http_response_header_format_long (response, type, format, again, (size_t) length);
	}

	va_end (again);

	return retval;

}

// works like http_response_add_header ()
// but generates the header values in the fly
u8 http_response_add_custom_header (
	HttpResponse *response,
	const CerverHttpHeader type, const char *format, ...
) {

	u8 retval = 1;

	if (response && format) {
		va_list args;
		va_start (args, format);

		retval = http_response_header_format (response, type, format, args);

		va_end (args);
	}

	return retval;

}

// a response without one of the headers that describe its body is never sent: its client would read it wrong
static u8 http_response_body_header_set (
	HttpResponse *response, const CerverHttpHeader type,
	const char *value, const size_t value_length
) {

	const u8 retval = http_response_header_set_value (response, type, value, value_length);

	if (retval) {
		response->incomplete = true;

		http_response_headers_changed (response);
	}

	return retval;

}

// adds a "Content-Type" header to the response
// returns 0 on success, 1 on error
u8 http_response_add_content_type_header (
	HttpResponse *response, const CerverHttpContentType type
) {

	const char *mime = cerver_http_content_type_mime (type);

	return response ? http_response_body_header_set (
		response, HTTP_HEADER_CONTENT_TYPE, mime, strlen (mime)
	) : 1;

}

// writes a number in decimal, without the formats of the library: it is written in every response
// the value needs room for HTTP_RESPONSE_DECIMAL_DIGITS, and it is not terminated
// returns the digits that were written
static size_t http_response_decimal_write (size_t number, char *value) {

	char digits[HTTP_RESPONSE_DECIMAL_DIGITS];
	size_t count = 0;

	// the digits come out from the last one
	do {
		digits[count] = (char) ('0' + (number % HTTP_RESPONSE_DECIMAL_BASE));
		count += 1;

		number /= HTTP_RESPONSE_DECIMAL_BASE;
	} while (number);

	for (size_t idx = 0; idx < count; idx++) {
		value[idx] = digits[count - 1 - idx];
	}

	return count;

}

// the length of a body as the value of its header
// returns the length of the value
static size_t http_response_content_length_value (
	const size_t length, char *value
) {

	const size_t written = http_response_decimal_write (length, value);

	value[written] = '\0';

	return written;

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

// works like http_response_add_cors_header () but first
// checks if the domain matches any entry in the whitelist of the cerver
// returns 0 on success, 1 on error
u8 http_response_add_whitelist_cors_header (
	const HttpCerver *http_cerver,
	HttpResponse *response, const char *domain
) {

	u8 retval = 1;

	// without an HTTP cerver there is no whitelist
	if (!domain) http_cerver = NULL;

	for (u8 idx = 0; http_cerver && (idx < http_cerver->n_origins); idx++) {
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

// works like http_response_add_whitelist_cors_header ()
// but takes a HttpOrigin instead of a c string
u8 http_response_add_whitelist_cors_header_from_origin (
	const HttpCerver *http_cerver,
	HttpResponse *response, const HttpOrigin *origin
) {

	return origin ? http_response_add_whitelist_cors_header (
		http_cerver, response, origin->value
	) : 1;

}

// checks if the HTTP request's "Origin" header value matches any origin of its endpoint, of its groups or of the
// whitelist of its cerver, then adds an "Access-Control-Allow-Origin" header to the response
// returns 0 on success, 1 on error
u8 http_response_add_whitelist_cors_header_from_request (
	const HttpReceive *http_receive,
	HttpResponse *response
) {

	u8 retval = 1;

	const String *origin = (http_receive && http_receive->request) ?
		http_receive->request->headers[HTTP_HEADER_ORIGIN] : NULL;

	if (origin && http_response_origin_is_whitelisted (http_receive, origin->str)) {
		retval = http_response_add_header (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, origin->str);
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
	HttpResponse *response, const CerverHttpBytesRange *bytes_range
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
	const CerverHttpContentType content_type, const CerverHttpBytesRange *bytes_range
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
	const CerverHttpStatus status, const void *data, size_t data_len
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

// the end of the last line of a head and its empty line
static const char http_response_head_end[] = { "\r\n\r\n" };

// what the main header has before its status and after its phrase
static const char http_response_main_start[] = { "HTTP/1.1 " };
static const char http_response_main_server[] = { "\r\nServer: Cerver/" CERVER_VERSION "\r\n" };

// adds a text to the main header, cut when it does not fit: its last byte is of its terminator
// returns the length of the main header with it
static size_t http_response_main_append (
	char *main_header, const size_t length,
	const char *text, const size_t text_length
) {

	const size_t room = (HTTP_RESPONSE_MAIN_HEADER_SIZE - 1) - length;
	const size_t copied = (text_length < room) ? text_length : room;

	(void) memcpy (main_header + length, text, copied);

	return length + copied;

}

// the status line and the Server header, the start of the header that HTTP/1.1 sends,
// written piece by piece: it is in every response
// returns the length that was written
static size_t http_response_main_header (
	const CerverHttpStatus status, char *main_header
) {

	const char *phrase = cerver_http_status_to_string (status);

	char code[HTTP_RESPONSE_DECIMAL_DIGITS];
	const size_t code_length = http_response_decimal_write ((size_t) (unsigned int) status, code);

	size_t length = http_response_main_append (
		main_header, 0, http_response_main_start, sizeof (http_response_main_start) - 1
	);

	length = http_response_main_append (main_header, length, code, code_length);
	length = http_response_main_append (main_header, length, " ", 1);
	length = http_response_main_append (main_header, length, phrase, strlen (phrase));

	length = http_response_main_append (
		main_header, length, http_response_main_server, sizeof (http_response_main_server) - 1
	);

	// a truncated main header is never used beyond its buffer
	main_header[length] = '\0';

	return length;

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

// writes the header as HTTP/1.1 sends it: the main header, the headers of the response
// in the order they were added and the empty line
static void http_response_header_write (
	char *end,
	const char *main_header, const size_t main_length,
	const HttpHeaders *headers
) {

	(void) memcpy (end, main_header, main_length);
	end += main_length;

	size_t lines_length = 0;
	const char *lines = http_headers_lines (headers, &lines_length);

	(void) memcpy (end, lines, lines_length);
	end += lines_length;

	(void) memcpy (end, http_response_header_end, http_response_header_end_length);
	end += http_response_header_end_length;

	*end = '\0';

}

// uses the status and the headers of the response to create its header
// as HTTP/1.1 sends it, in a continuos buffer ready to be sent by the response,
// it is the only place where a header is serialized, in the buffer of the response when it fits;
// the headers of a cerver are not in it: the cerver of the request that sends the response adds them
void http_response_compile_header (HttpResponse *response) {

	// a response is not sent without the headers that describe its body
	if (!response || response->incomplete) return;

	char main_header[HTTP_RESPONSE_MAIN_HEADER_SIZE];
	const size_t main_length = http_response_main_header (response->status, main_header);

	const size_t header_len = main_length + response->headers.length
		+ http_response_header_end_length;

	http_response_header_release (response);

	// one more byte to always terminate the header with '\0'
	const size_t header_size = header_len + 1;
	char *header = (header_size <= HTTP_RESPONSE_HEADER_BUFFER_SIZE) ?
		response->header_buffer : (char *) malloc (header_size);

	if (header) {
		http_response_header_write (
			header, main_header, main_length, &response->headers
		);

		response->header = header;
		response->header_len = header_len;
	}

}

// the type and the length of a json body are headers of the response
static void http_response_json_header (HttpResponse *response) {

	const char *type = cerver_http_content_type_mime (HTTP_CONTENT_TYPE_JSON);

	(void) http_response_body_header_set (
		response, HTTP_HEADER_CONTENT_TYPE, type, strlen (type)
	);

	char length[HTTP_RESPONSE_CONTENT_LENGTH_SIZE];
	const size_t length_length = http_response_content_length_value (response->data_len, length);

	(void) http_response_body_header_set (
		response, HTTP_HEADER_CONTENT_LENGTH, length, length_length
	);

	http_response_compile_header (response);

}

// merge the response header and the data into the final response
// returns 0 on success, 1 on error
u8 http_response_compile (HttpResponse *response) {

	u8 retval = 1;

	if (response) {
		if (!response->header) {
			http_response_compile_header (response);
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
static u32 http_response_send_timeout (const HttpReceive *http_receive) {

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

// the deadline of the response is set by its first send and shared by the others,
// a stream can last longer than a response, so each one of its pieces sets its own
static const struct timespec *http_response_send_deadline (const HttpReceive *http_receive) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	if (!receive->send_deadline_set || (receive->stream.state == HTTP_STREAM_STATE_STARTED)) {
		socket_deadline_create_milliseconds (&receive->send_deadline, http_response_send_timeout (http_receive));
		receive->send_deadline_set = true;
	}

	return &receive->send_deadline;

}

static void http_response_sent_bytes (
	const HttpReceive *http_receive, const size_t bytes
);

// a response that could not be sent completely marks its request,
// it is counted once as a failed response and where its client left
static void http_response_send_failed (
	const HttpReceive *http_receive, const char *operation,
	const int error, const size_t pending
) {

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_with_date (
		LOG_TYPE_WARNING, LOG_TYPE_HTTP,
		"http_response_send () - %s () failed - fd %d - errno %d (%s) - pending %zu",
		operation, http_receive->cr->connection->socket->sock_fd, error,
		strerror_r (error, error_description, sizeof (error_description)),
		pending
	);

	// the client can not find the end of a response that was cut
	((HttpReceive *) http_receive)->framed = false;

	// the socket of a connection of an event loop is only used by its loop, that ends it; its response failed in
	// its response stage only when some of its bytes left, which its connection knows
	if (http_receive->connection) {
		http_connection_response_failed (http_receive->connection);
	}

	// a client that did not read in all the time of the response is taken as gone
	else {
		(void) socket_end_on_send_timeout (http_receive->cr->connection->socket, error);

		http_receive_response_failed (http_receive, error);
	}

}

// how the bytes of a request leave: a thread that owns its connection sends them, and waits for a full socket
// until the deadline of the response; the ones of a connection of an event loop are taken by the connection,
// and its loop sends them (http_connection_send ()), whoever writes them: its loop or a thread of a pool
// returns 0 on success, 1 on error
static u8 http_response_transport_send (
	const HttpReceive *http_receive, struct iovec *parts, const int n_parts,
	size_t *sent, int *error
) {

	HttpConnection *connection = http_receive->connection;

	return connection ?
		http_connection_send (connection, parts, n_parts, sent, error) :
		socket_send_vector_until (
			http_receive->cr->connection->socket, parts, n_parts, 0,
			http_response_send_deadline (http_receive), sent, error
		);

}

// the bytes of a file of a connection of an event loop are sent by its loop too, after what was written before
// them: the file is taken from where its offset says, or from where it is read now
// returns 0 on success, 1 on error
static u8 http_response_transport_send_file_loop (
	HttpConnection *connection, const int file_fd, off_t *offset, const size_t remaining,
	size_t *sent, int *error
) {

	u8 retval = 1;

	const off_t start = offset ? *offset : lseek (file_fd, 0, SEEK_CUR);

	if (start < 0) {
		*error = errno;
	}

	else if (!http_connection_send_file (connection, file_fd, start, remaining, error)) {
		*sent = remaining;

		if (offset) *offset = start + (off_t) remaining;

		retval = 0;
	}

	return retval;

}

// returns 0 on success, 1 on error
static u8 http_response_transport_send_file (
	const HttpReceive *http_receive, const int file_fd, off_t *offset, const size_t remaining,
	size_t *sent, int *error
) {

	HttpConnection *connection = http_receive->connection;

	return connection ?
		http_response_transport_send_file_loop (connection, file_fd, offset, remaining, sent, error) :
		socket_send_file_until (
			http_receive->cr->connection->socket, file_fd, offset, remaining,
			http_response_send_deadline (http_receive), sent, error
		);

}

// sends all the parts with as few system calls as the socket takes,
// with the send of the core (MSG_NOSIGNAL, EINTR, and poll () on a full socket
// until the deadline of the response)
// returns 0 on success, 1 on error
static u8 http_response_send_vector (
	const HttpReceive *http_receive, struct iovec *parts, int n_parts
) {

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
static bool http_response_is_head (const HttpReceive *http_receive) {

	return http_receive->head
		|| (http_receive->request && (http_receive->request->method == REQUEST_METHOD_HEAD));

}

static void http_response_sent_bytes (
	const HttpReceive *http_receive, const size_t bytes
) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	// the bytes that were given to the event loop of the connection have not left: its loop counts them when
	// it sent them (http_receive_response_sent ()), or the ones that left of a response that failed
	if (receive->connection) receive->response_written_bytes += bytes;
	else http_receive_response_bytes (receive, bytes);

}

// a response was sent whole, or given whole to the event loop of its connection: the loop counts its status
// when it sent it, so a response that failed is never counted with its status
static void http_response_sent (
	const HttpReceive *http_receive,
	const CerverHttpStatus status, const size_t total_size
) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	receive->status = status;

	if (receive->connection) {
		receive->response_written = true;

		http_response_sent_bytes (http_receive, total_size);
	}

	else {
		receive->sent = 0;

		http_response_sent_bytes (http_receive, total_size);

		if (http_receive->http_cerver && ((size_t) status < CERVER_HTTP_RESPONSES_STATUS_SIZE)) {
			CERVER_STATS_ADD (http_receive->http_cerver->n_responses_by_status[status], 1);
		}
	}

}

static u8 http_response_text_send_stream (
	const HttpReceive *http_receive,
	const char *header, const size_t header_length,
	const void *body, const size_t body_length, const bool interim
);

static u8 http_response_text_send_whole (
	const HttpReceive *http_receive, const char *text, const size_t length
);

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
	const HttpReceive *http_receive, const CerverHttpStatus status,
	struct iovec *parts, const int n_parts
) {

	size_t total = 0;
	for (int i = 0; i < n_parts; i++) total += parts[i].iov_len;

	// a complete response in one piece is the only one that a stream of HTTP/2 takes as text
	const u8 retval = http_receive->multiplexed ?
		((n_parts == 1) ? http_response_text_send_whole (
			http_receive, (const char *) parts[0].iov_base, parts[0].iov_len
		) : 1) :
		http_response_send_vector (http_receive, parts, n_parts);

	if (!retval) http_response_sent (http_receive, status, total);

	return retval;

}

u8 http_response_send_interim (
	const HttpReceive *http_receive, const char *data, const size_t length
) {

	// the interim response of a stream of HTTP/2 is a head of its own, before the one of its response
	if (http_receive->multiplexed) {
		return http_response_text_send_stream (http_receive, data, length, NULL, 0, true);
	}

	struct iovec part = { (void *) data, length };

	size_t sent = 0;
	int error = 0;
	const u8 retval = http_response_transport_send (http_receive, &part, 1, &sent, &error);

	if (retval) errno = error ? error : EPIPE;

	return retval;

}

#pragma endregion

#pragma region message

// the empty line that ends a compiled header
static const char http_response_headers_end[] = { "\r\n\r\n" };
static const size_t http_response_headers_end_length = 4;

static const char http_response_header_name_separator = ':';

static const char http_response_vary_origin[] = { "Origin" };
static const char http_response_vary_encoding[] = { "Accept-Encoding" };
static const char http_response_vary_origin_and_encoding[] = { "Origin, Accept-Encoding" };

static const char http_response_vary_name[] = { "Vary" };

// a response with it is never the one of another request
static const char http_response_vary_any[] = { "*" };

static const char http_response_etag_weak_prefix[] = { "W/" };

static const char http_response_etag_quote = '"';

static const char http_response_file_ranges_unit[] = { "bytes" };

static const char http_response_hsts_name[] = { "Strict-Transport-Security" };

static const char http_response_alt_svc_name[] = { "Alt-Svc" };

// the headers of a response that a 304 keeps (RFC 9110 section 15.4.5)
static const CerverHttpHeader http_response_not_modified_headers[] = {
	HTTP_HEADER_CACHE_CONTROL,
	HTTP_HEADER_CONTENT_LOCATION,
	HTTP_HEADER_ETAG,
	HTTP_HEADER_EXPIRES
};

static const size_t http_response_n_not_modified_headers = 4;

// what a message sends of the headers of its response: all of them, all but the length of the body
// that was compressed, only the ones that a 304 keeps, or all but the ones that describe a body that it never has
#define HTTP_RESPONSE_FILTER_MAP(XX)		\
	XX(0,	NONE)							\
	XX(1,	COMPRESSED)						\
	XX(2,	NOT_MODIFIED)					\
	XX(3,	NO_CONTENT)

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

	CerverHttpStatus status;

	// the headers of the response and the ones of the cerver of the request,
	// NULL when only its compiled header is known (it was set as bytes)
	const HttpHeaders *headers;
	const HttpHeaders *defaults;

	// the compiled header of a response has no headers of a cerver: they are added to the extra ones,
	// unless the header was written again with them for a filter
	bool defaults_in_header;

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

	// the format that compresses the body, a CerverHttpPrecompressed, 0 for none
	u32 compression;
	bool compressed;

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
	HttpHeaders *extra, const CerverHttpHeader type,
	const char *value, const size_t value_length
) {

	if (http_headers_add (extra, type, value, value_length)) {
		cerver_log_warning (
			"http_response_send () - The %s header could not be added to the response",
			cerver_http_header_to_string (type)
		);
	}

}

// a 304 keeps the headers of its list, and the Vary, the Strict-Transport-Security and the Alt-Svc of the response,
// that have no type: without its own, it would get the one of the cerver
static bool http_response_not_modified_keeps_header (
	const CerverHttpHeader type, const char *name, const size_t name_length
) {

	bool keeps = (
		(name_length == (sizeof (http_response_vary_name) - 1))
		&& !strncasecmp (name, http_response_vary_name, name_length)
	) || (
		(name_length == (sizeof (http_response_hsts_name) - 1))
		&& !strncasecmp (name, http_response_hsts_name, name_length)
	) || (
		(name_length == (sizeof (http_response_alt_svc_name) - 1))
		&& !strncasecmp (name, http_response_alt_svc_name, name_length)
	);

	for (size_t i = 0; !keeps && (i < http_response_n_not_modified_headers); i++) {
		keeps = (type == http_response_not_modified_headers[i]);
	}

	return keeps;

}

// the header is one that a message with the filter sends
static bool http_response_filter_keeps (
	const HttpResponseFilter filter,
	const CerverHttpHeader type, const char *name, const size_t name_length
) {

	bool keeps = true;

	switch (filter) {
		case HTTP_RESPONSE_FILTER_COMPRESSED:
			keeps = (type != HTTP_HEADER_CONTENT_LENGTH);
			break;

		case HTTP_RESPONSE_FILTER_NOT_MODIFIED:
			keeps = http_response_not_modified_keeps_header (type, name, name_length);
			break;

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
	const CerverHttpHeader type, const char *name, const size_t name_length,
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
	const CerverHttpHeader type, const char *name, const size_t name_length,
	const char **value, size_t *value_length
) {

	return message->headers ?
		http_response_message_find_in_lists (message, type, name, name_length, value, value_length) :
		cerver_http_headers_buffer_find (
			message->header, message->header_length, name, name_length, value, value_length
		);

}

static bool http_response_message_find_type (
	const HttpResponseMessage *message, const CerverHttpHeader type,
	const char **value, size_t *value_length
) {

	const char *name = cerver_http_header_to_string (type);

	return http_response_message_find (message, type, name, strlen (name), value, value_length);

}

static bool http_response_message_has (
	const HttpResponseMessage *message, const CerverHttpHeader type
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
			&message->extra, HTTP_HEADER_DATE, cerver_http_date_current (), HTTP_DATE_LENGTH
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

// the origins of the endpoint of the request, of one of its groups or the whitelist of the cerver
bool http_response_origin_is_whitelisted (
	const HttpReceive *http_receive, const char *origin
) {

	u8 n_origins = 0;
	const HttpOrigin *origins = http_receive_origins (http_receive, &n_origins);

	bool whitelisted = false;

	for (u8 idx = 0; !whitelisted && (idx < n_origins); idx++) {
		whitelisted = !strcmp (origins[idx].value, origin);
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
		&& http_response_origin_is_whitelisted (http_receive, origin->str)
		&& !http_response_message_has (message, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN)
	) {
		http_response_extra_add_header (
			&message->extra, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, origin->str, origin->len
		);
	}

}

static bool http_response_vary_has (const char *value, const size_t length, const char *name) {

	return cerver_http_web_socket_header_has_token (value, length, name)
		|| cerver_http_web_socket_header_has_token (value, length, http_response_vary_any);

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
	while (!varies && cerver_http_headers_buffer_find (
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

// an HTTP/1.0 client only keeps its connection when the response says so
static bool http_response_client_needs_keep_alive (const HttpReceive *http_receive) {

	return (http_receive->parser.head.major == HTTP_RESPONSE_KEEP_ALIVE_VERSION_MAJOR)
		&& (http_receive->parser.head.minor == HTTP_RESPONSE_KEEP_ALIVE_VERSION_MINOR);

}

// the response is written by the authentication of its request, before its verdict: it is the one of a rejection.
// Another thread can write it while the handler that deferred the verdict returns, that is why it is asked first
static bool http_response_is_of_authentication (const HttpReceive *http_receive) {

	return http_receive->authentication_deferred || http_receive->authenticating;

}

// the connection is closed after the response: the cerver did not keep it, or the request was rejected
// (a complete one that is rejected later, like an authentication that runs with its handler, was going to keep it)
static bool http_response_closes_connection (const HttpReceive *http_receive) {

	return !http_receive->keep_alive
		|| http_response_is_of_authentication (http_receive)
		|| !http_receive_was_handled (http_receive);

}

// what cerver knows about the connection when the response is sent: one that is closed after it says so,
// one that is kept says nothing to an HTTP/1.1 client (it is its default) and "keep-alive" to an HTTP/1.0 one
static void http_response_extra_connection_add (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	if (http_response_closes_connection (http_receive)) {
		// also when a body that is taken by pieces ends after its response said it, or when the authentication that
		// wrote the response accepts its request
		if (http_receive->body_streaming || http_response_is_of_authentication (http_receive)) {
			((HttpReceive *) http_receive)->keep_alive = false;
		}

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

// a response with its own Connection header keeps it, and its "close" closes the connection after it
static void http_response_extra_connection (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	const char *value = NULL;
	size_t value_length = 0;

	if (!http_response_message_find_type (message, HTTP_HEADER_CONNECTION, &value, &value_length)) {
		http_response_extra_connection_add (http_receive, message);
	}

	else if (cerver_http_web_socket_header_has_token (value, value_length, HTTP_RESPONSE_CONNECTION_CLOSE)) {
		((HttpReceive *) http_receive)->keep_alive = false;
	}

}

// a response in the clear never has it (RFC 6797 section 7.2)
static void http_response_extra_hsts (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	const String *hsts = http_receive->http_cerver->hsts;

	if (
		hsts && http_receive->request && http_receive->request->tls.secure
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

// where the cerver also serves HTTP/3 (RFC 7838)
static void http_response_extra_alt_svc (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	size_t length = 0;
	const char *value = http3_alt_svc (http_receive, &length);

	if (
		value && !http_response_message_find (
			message, HTTP_HEADER_UNDEFINED,
			http_response_alt_svc_name, sizeof (http_response_alt_svc_name) - 1, NULL, NULL
		)
	) {
		http_response_extra_add_with_name (
			&message->extra,
			http_response_alt_svc_name, sizeof (http_response_alt_svc_name) - 1, value, length
		);
	}

}

// the headers that every response of the request has
static void http_response_extra_common (
	const HttpReceive *http_receive, HttpResponseMessage *message
) {

	http_response_extra_connection (http_receive, message);

	http_response_extra_date (http_receive, message);

	http_response_extra_request_id (http_receive, message);

	http_response_extra_hsts (http_receive, message);

	http_response_extra_alt_svc (http_receive, message);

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
	const char *line, const size_t line_length, const CerverHttpHeader type
) {

	const char *name = cerver_http_header_to_string (type);

	return http_response_header_line_is_name (line, line_length, name, strlen (name));

}

// copies the lines of the header (without its empty line) into the arena,
// the line of the length of the body is not copied, without content the one of its encoding is not either,
// and without its entity tag the one of it is not
// returns NULL on error
static char *http_response_header_copy_without_body (
	Arena *arena, const char *header, const size_t header_length,
	const bool no_content, const bool no_etag, size_t *copy_length
) {

	char *copy = arena ? (char *) arena_alloc (arena, header_length + 1) : NULL;
	if (copy) {
		char *end = copy;
		const char *last = header + header_length;
		for (const char *line = header; line < last; ) {
			const size_t line_length = http_response_header_line (line, last);
			const size_t with_end = ((size_t) (last - line) > line_length) ?
				line_length + http_response_header_end_length : line_length;

			const bool skipped = http_response_header_line_is (line, line_length, HTTP_HEADER_CONTENT_LENGTH)
				|| (no_content && http_response_header_line_is (line, line_length, HTTP_HEADER_TRANSFER_ENCODING))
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

	const char *content_type = NULL;
	size_t content_type_length = 0;

	return http_receive->request->headers[HTTP_HEADER_ACCEPT_ENCODING]
		&& !http_response_message_has (message, HTTP_HEADER_CONTENT_ENCODING)
		&& http_response_message_find_type (
			message, HTTP_HEADER_CONTENT_TYPE, &content_type, &content_type_length
		)
		&& cerver_http_compression_is_compressible (content_type, content_type_length);

}

// the smallest body that is compressed for a request: the one of its endpoint or of one of its groups,
// or the one of its cerver
static size_t http_response_compression_min_size (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return (endpoint && endpoint->resolved.compression_min_size) ?
		endpoint->resolved.compression_min_size : http_receive->http_cerver->compression_min_size;

}

// the level of the compression of the responses of a request, chosen like the smallest body
static int http_response_compression_level (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return (endpoint && endpoint->resolved.compression_level) ?
		endpoint->resolved.compression_level : http_receive->http_cerver->compression_level;

}

static bool http_response_compression_uses_zstd (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return (endpoint && (endpoint->resolved.set & HTTP_ROUTE_SETTING_COMPRESSION_ZSTD)) ?
		endpoint->resolved.compression_zstd : http_receive->http_cerver->compression_zstd;

}

// the format that the request prefers, 0 when it accepts none
static u32 http_response_compression_format (const HttpReceive *http_receive) {

	const String *accept_encoding = http_receive->request->headers[HTTP_HEADER_ACCEPT_ENCODING];

	u32 accepted[HTTP_COMPRESSION_N_FORMATS] = { 0 };

	if (http_response_compression_uses_zstd (http_receive)) {
		(void) cerver_http_compression_formats_accepted (
			accept_encoding->str, accept_encoding->len,
			CERVER_HTTP_PRECOMPRESSED_ZSTD | CERVER_HTTP_PRECOMPRESSED_GZIP, accepted
		);
	}

	else if (cerver_http_compression_accepts_gzip (accept_encoding->str, accept_encoding->len)) {
		accepted[0] = CERVER_HTTP_PRECOMPRESSED_GZIP;
	}

	return accepted[0];

}

static bool http_response_should_compress (
	const HttpReceive *http_receive, const HttpResponseMessage *message
) {

	const CerverHttpStatus status = message->status;

	return cerver_http_compression_available ()
		&& message->body && message->body_length
		&& (message->body_length >= http_response_compression_min_size (http_receive))
		&& (status >= HTTP_STATUS_OK)
		&& (status != HTTP_STATUS_NO_CONTENT)
		&& (status != HTTP_STATUS_PARTIAL_CONTENT)
		&& (status != HTTP_STATUS_NOT_MODIFIED)
		&& http_response_is_compressible (http_receive, message);

}

static const char *http_response_compression_etag_suffix (const u32 format) {

	const char *suffix = "";

	if (format == CERVER_HTTP_PRECOMPRESSED_ZSTD) suffix = HTTP_ETAG_ZSTD_SUFFIX;
	else if (format) suffix = HTTP_ETAG_COMPRESSED_SUFFIX;

	return suffix;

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
		message->etag_length = cerver_http_etag_from_data_encoded (
			message->body, message->body_length,
			http_response_compression_etag_suffix (message->compression), message->etag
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

	const CerverHttpMethod method = http_receive->request->method;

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

	const bool done = (message->compression == CERVER_HTTP_PRECOMPRESSED_ZSTD) ?
		cerver_http_compression_zstd (
			arena, message->body, message->body_length, &compressed, &compressed_length
		) :
		cerver_http_compression_gzip (
			arena, message->body, message->body_length,
			http_response_compression_level (http_receive),
			&compressed, &compressed_length
		);

	if (
		done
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

	// the two names have the same length
	http_response_extra_add_header (
		&message->extra, HTTP_HEADER_CONTENT_ENCODING,
		(message->compression == CERVER_HTTP_PRECOMPRESSED_ZSTD) ?
			HTTP_COMPRESSION_ZSTD_ENCODING : HTTP_COMPRESSION_ENCODING,
		sizeof (HTTP_COMPRESSION_ENCODING) - 1
	);

}

bool http_response_status_has_no_body (const CerverHttpStatus status) {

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
			http_response_message_has (message, HTTP_HEADER_CONTENT_LENGTH)
			|| http_headers_count (&message->extra, HTTP_HEADER_CONTENT_LENGTH)
		));

}

// the bytes of the body that was announced in the header were sent after it
static void http_response_body_sent (
	const HttpReceive *http_receive, const size_t sent, const size_t expected
) {

	if (sent == expected) ((HttpReceive *) http_receive)->framed = true;

}

// the head of the response of a stream of HTTP/2, as its fields: no text of HTTP/1.1 is written for it. The
// loop of its connection encodes them when the head leaves (http_connection_send_head ())
typedef struct HttpResponseHead {

	char *bytes;
	size_t size;
	size_t used;

	// a field did not fit: without memory
	bool failed;

	// what its Content-Length says of its body
	Http2ResponseLength length;

} HttpResponseHead;

static bool http_response_head_reserve (HttpResponseHead *head, const size_t more) {

	const size_t needed = head->used + more;

	if (!head->failed && (needed > head->size)) {
		size_t size = head->size ? head->size : HTTP_RESPONSE_HEAD_MIN_SIZE;
		while (size < needed) size *= HTTP_RESPONSE_HEAD_GROWTH;

		char *bytes = (char *) realloc (head->bytes, size);
		if (bytes) {
			head->bytes = bytes;
			head->size = size;
		}

		else {
			head->failed = true;
		}
	}

	return !head->failed;

}

static void http_response_head_start (HttpResponseHead *head, const CerverHttpStatus status) {

	(void) memset (head, 0, sizeof (HttpResponseHead));

	if (http_response_head_reserve (head, HTTP_CONNECTION_HEAD_SIZE)) {
		const u32 value = (u32) status;
		(void) memcpy (head->bytes, &value, sizeof (u32));

		head->bytes[sizeof (u32)] = 0;

		head->used = HTTP_CONNECTION_HEAD_SIZE;
	}

}

// the length of the body that the head announces, when its value is a number
static void http_response_head_length (HttpResponseHead *head, const char *value, const size_t value_length) {

	u64 length = 0;
	bool valid = value_length > 0;

	for (size_t idx = 0; valid && (idx < value_length); idx++) {
		valid = (value[idx] >= '0') && (value[idx] <= '9');

		if (valid) length = (length * HTTP_RESPONSE_DECIMAL_BASE) + (u64) (value[idx] - '0');
	}

	if (valid) {
		head->length.known = true;
		head->length.left = length;
	}

}

static void http_response_head_field (
	HttpResponseHead *head, const CerverHttpHeader type,
	const char *name, const size_t name_length,
	const char *value, const size_t value_length
) {

	if (http_response_head_reserve (head, HTTP_CONNECTION_HEAD_FIELD_SIZE + name_length + value_length)) {
		const u16 name_size = (u16) name_length;
		const u32 value_size = (u32) value_length;

		char *end = head->bytes + head->used;

		(void) memcpy (end, &name_size, sizeof (u16));
		(void) memcpy (end + sizeof (u16), &value_size, sizeof (u32));
		end += HTTP_CONNECTION_HEAD_FIELD_SIZE;

		(void) memcpy (end, name, name_length);
		if (value_length) (void) memcpy (end + name_length, value, value_length);

		head->used += HTTP_CONNECTION_HEAD_FIELD_SIZE + name_length + value_length;

		if (type == HTTP_HEADER_CONTENT_LENGTH) http_response_head_length (head, value, value_length);
	}

}

// the fields of one of the lists of a message that it sends, chosen as the lines of its header of HTTP/1.1
// are (http_response_message_lines ()); the ones that only its request adds are all sent
static void http_response_head_list (
	HttpResponseHead *head, const HttpResponseMessage *message,
	const HttpHeaders *owner, const bool filtered
) {

	const bool defaults = filtered && (owner == message->defaults);

	const HttpHeaderField *field = NULL;
	for (unsigned int idx = 0; (field = http_headers_get (owner, idx)) != NULL; idx++) {
		if (
			!filtered || (
				(!defaults || http_response_default_applies (message->headers, owner, field))
				&& http_response_message_keeps (message, owner, field)
			)
		) {
			size_t name_length = 0;
			const char *name = http_headers_field_name (owner, field, &name_length);

			size_t value_length = 0;
			const char *value = http_headers_field_value (owner, field, &value_length);

			http_response_head_field (head, field->type, name, name_length, value, value_length);
		}
	}

}

// the protocol of a response without a socket of its own, for the logs
static const char *http_response_stream_protocol (const HttpReceive *http_receive) {

	return http_receive->connection->http3_request ? "http3" : "http2";

}

// the head and the bytes of the body of the response of a stream of HTTP/2 go to its output; a head after
// which no body can come ends its stream, and the bytes of a body that it does not have are not sent
// returns 0 on success, 1 on error
static u8 http_response_stream_send (
	const HttpReceive *http_receive, HttpResponseHead *head,
	const CerverHttpStatus status, const void *body, const size_t body_length, const bool more
) {

	u8 retval = 1;

	http_response_mark_responded (http_receive);

	int error = head->failed ? ENOMEM : 0;
	size_t sent = 0;

	if (!error) {
		const bool ends = http2_response_head_ends (
			http_response_is_head (http_receive), (unsigned int) status, &head->length, body_length, more
		);

		if (ends) head->bytes[sizeof (u32)] = (char) HTTP_CONNECTION_HEAD_FLAG_END;

		retval = http_connection_send_head (http_receive->connection, head->bytes, head->used, &error);

		if (!retval && !ends && body_length) {
			struct iovec part = { (void *) body, body_length };

			retval = http_response_transport_send (http_receive, &part, 1, &sent, &error);
		}
	}

	if (retval) {
		http_response_sent_bytes (http_receive, sent);

		http_response_send_failed (http_receive, http_response_stream_protocol (http_receive), error ? error : EPIPE, body_length - sent);
	}

	free (head->bytes);

	return retval;

}

u8 http_response_tunnel_send (
	const HttpReceive *http_receive, const HttpHeaders *agreed, const HttpHeaders *headers
) {

	u8 retval = 1;

	HttpResponseHead head;
	http_response_head_start (&head, HTTP_STATUS_OK);

	http_response_head_field (
		&head, HTTP_HEADER_SERVER,
		http_response_server_name, sizeof (http_response_server_name) - 1,
		http_response_server_value, sizeof (http_response_server_value) - 1
	);

	http_response_head_list (&head, NULL, agreed, false);
	http_response_head_list (&head, NULL, headers, false);

	http_response_mark_responded (http_receive);

	int error = ENOMEM;
	if (!head.failed) {
		head.bytes[sizeof (u32)] = (char) HTTP_CONNECTION_HEAD_FLAG_TUNNEL;

		retval = http_connection_send_head (http_receive->connection, head.bytes, head.used, &error);
	}

	if (retval) http_response_send_failed (http_receive, http_response_stream_protocol (http_receive), error ? error : EPIPE, head.used);
	else http_response_sent (http_receive, HTTP_STATUS_OK, head.used);

	free (head.bytes);

	return retval;

}

// a response of a stream of HTTP/2 that only exists as the bytes of HTTP/1.1 (a header that was set as bytes, a
// response that cerver keeps compiled): its head is read line by line, and it always ends its stream. An
// interim one (a "100 Continue") is only its head, and its request goes on
// returns 0 on success, 1 on error
static u8 http_response_text_send_stream (
	const HttpReceive *http_receive,
	const char *header, const size_t header_length,
	const void *body, const size_t body_length, const bool interim
) {

	u8 retval = 1;

	HttpHeaders fields;
	http_headers_init (&fields);
	fields.max_length = HTTP_HEADERS_BUFFER_LIMIT;

	unsigned int status = 0;
	if (http2_response_text_fields (header, header_length, &status, &fields)) {
		errno = EPROTO;
	}

	else {
		HttpResponseHead head;
		http_response_head_start (&head, (CerverHttpStatus) status);

		http_response_head_list (&head, NULL, &fields, false);

		if (interim) {
			int error = head.failed ? ENOMEM : 0;

			if (!error) retval = http_connection_send_head (http_receive->connection, head.bytes, head.used, &error);

			if (retval) errno = error ? error : EPIPE;

			free (head.bytes);
		}

		else {
			retval = http_response_stream_send (
				http_receive, &head, (CerverHttpStatus) status, body, body_length, false
			);
		}
	}

	http_headers_reset (&fields);

	return retval;

}

// a whole response as the bytes of HTTP/1.1, for a stream of HTTP/2: its head ends with its empty line, and
// its body follows it
static u8 http_response_text_send_whole (
	const HttpReceive *http_receive, const char *text, const size_t length
) {

	size_t header_length = length;
	const char *body = NULL;
	size_t body_length = 0;

	const size_t end_length = http_response_header_end_length * 2;

	for (size_t idx = 0; !body && ((idx + end_length) <= length); idx++) {
		if (!memcmp (text + idx, http_response_head_end, end_length)) {
			header_length = idx + http_response_header_end_length;

			body = text + idx + end_length;
			body_length = length - idx - end_length;
		}
	}

	return http_response_text_send_stream (
		http_receive, text, header_length,
		body, http_response_is_head (http_receive) ? 0 : body_length, false
	);

}

// the response of a stream of HTTP/2: the fields of its head are the ones that the header of HTTP/1.1 of the
// message has, in their order, and one whose header is only known as bytes (it was set as them) is read line by line
static u8 http_response_message_send_stream (
	const HttpReceive *http_receive, const HttpResponseMessage *message,
	const bool with_body, const size_t body_length
) {

	HttpResponseHead head;
	http_response_head_start (&head, message->status);

	HttpHeaders compiled;
	http_headers_init (&compiled);
	compiled.max_length = HTTP_HEADERS_BUFFER_LIMIT;

	if (message->headers) {
		http_response_head_field (
			&head, HTTP_HEADER_SERVER,
			http_response_server_name, sizeof (http_response_server_name) - 1,
			http_response_server_value, sizeof (http_response_server_value) - 1
		);

		http_response_head_list (&head, message, message->headers, true);

		if (message->defaults_in_header && message->defaults) {
			http_response_head_list (&head, message, message->defaults, true);
		}
	}

	else {
		unsigned int status = 0;
		if (http2_response_text_fields (message->header, message->header_length, &status, &compiled)) {
			head.failed = true;
		}

		else {
			http_response_head_list (&head, message, &compiled, false);
		}
	}

	http_response_head_list (&head, message, &message->extra, false);

	http_headers_reset (&compiled);

	// the body of a response comes after this send when only its header is sent (a file), or in pieces
	const bool more = !with_body || (http_receive->stream.state == HTTP_STREAM_STATE_STARTED);

	return http_response_stream_send (
		http_receive, &head, message->status, message->body, body_length, more
	);

}

static u8 http_response_message_send (
	const HttpReceive *http_receive, const HttpResponseMessage *message,
	const bool with_body
) {

	const size_t body_length = (with_body && !http_response_is_head (http_receive) && message->body) ?
		message->body_length : 0;

	size_t extra_length = 0;
	const char *extra = http_headers_lines (&message->extra, &extra_length);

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

	const u8 retval = http_receive->multiplexed ?
		http_response_message_send_stream (http_receive, message, with_body, body_length) :
		http_response_send_vector (http_receive, parts, n_parts);

	if (!retval) {
		http_response_sent (
			http_receive, message->status,
			message->header_length + extra_length + http_response_header_end_length + body_length
		);

		((HttpReceive *) http_receive)->framed = http_response_message_is_framed (
			http_receive, message, with_body
		);
	}

	// the request is logged with the status that it tried to send
	else {
		((HttpReceive *) http_receive)->status = message->status;
	}

	return retval;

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
			arena, message->header, message->header_length,
			filter == HTTP_RESPONSE_FILTER_NO_CONTENT, no_etag, header_length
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

		// the header that was written from the lists has the headers of the cerver
		message->defaults_in_header = (message->headers != NULL);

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
		!(message->compression && http_response_message_weaken_etag (arena, message))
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

	if (endpoint->resolved.compression && http_response_should_compress (http_receive, message)) {
		message->compression = http_response_compression_format (http_receive);
	}

	if (endpoint->resolved.etag && message->body && http_response_message_uses_etag (http_receive, message)) {
		http_response_message_etag (message);

		if (
			message->etag_length
			&& cerver_http_conditional_not_modified (http_receive->request, message->etag, message->etag_length, 0)
		) {
			*retval = http_response_send_not_modified (http_receive, message);
			answered = true;
		}
	}

	if (!answered && message->compression) {
		http_response_message_compress (http_receive, message);

		// a body that was not compressed has the entity tag of its plain bytes
		if (!message->compressed && message->etag_length && !message->etag_in_header) {
			message->etag_length = cerver_http_etag_from_data (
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

// a header that cerver can not complete is sent as it is, with its data
static u8 http_response_send_raw (
	const HttpReceive *http_receive, const CerverHttpStatus status,
	const void *header, const size_t header_len,
	const void *data, const size_t data_len
) {

	const size_t body_len = (http_response_is_head (http_receive) || !data) ? 0 : data_len;

	if (http_receive->multiplexed) {
		const u8 sent = http_response_text_send_stream (
			http_receive, (const char *) header, header_len, data, body_len, false
		);

		if (!sent) http_response_sent (http_receive, status, header_len + body_len);
		else ((HttpReceive *) http_receive)->status = status;

		return sent;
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

// a response whose header was set as bytes has no list of headers, and the ones of the cerver are not added to it
static void http_response_message_init (
	HttpResponseMessage *message, const CerverHttpStatus status,
	const HttpHeaders *headers, const HttpHeaders *defaults,
	const void *header, const size_t header_len,
	const void *data, const size_t data_len
) {

	message->status = status;

	message->headers = headers;
	message->defaults = headers ? defaults : NULL;
	message->defaults_in_header = false;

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

	message->compression = 0;
	message->compressed = false;

	http_headers_init (&message->extra);
	message->extra.max_length = HTTP_HEADERS_BUFFER_LIMIT;

}

// a body that is sent with the header and without its length is delimited by the close of the connection. The one that
// cerver compressed lost the length of its handler, and gets its own with the headers that are added
static bool http_response_message_ends_with_close (
	const HttpReceive *http_receive, const HttpResponseMessage *message,
	const unsigned int options
) {

	return !(options & (HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY | HTTP_RESPONSE_SEND_OPTION_STREAM))
		&& !message->compressed
		&& !http_response_message_is_framed (http_receive, message, true);

}

static void http_response_extra_default (
	HttpResponseMessage *message, const HttpHeaderField *field
) {

	size_t name_length = 0;
	const char *name = http_headers_field_name (message->defaults, field, &name_length);

	size_t value_length = 0;
	const char *value = http_headers_field_value (message->defaults, field, &value_length);

	if (field->type != HTTP_HEADER_UNDEFINED) {
		http_response_extra_add_header (&message->extra, field->type, value, value_length);
	}

	else {
		http_response_extra_add_with_name (&message->extra, name, name_length, value, value_length);
	}

}

// the headers of the cerver of the request that the response does not have go after the ones of the response,
// when the header of the message is the one that the response compiled
static void http_response_extra_defaults (HttpResponseMessage *message) {

	const HttpHeaders *defaults = message->defaults_in_header ? NULL : message->defaults;

	const HttpHeaderField *field = NULL;
	for (unsigned int idx = 0; (field = http_headers_get (defaults, idx)) != NULL; idx++) {
		if (http_response_default_applies (message->headers, defaults, field)) {
			http_response_extra_default (message, field);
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

	http_response_extra_defaults (message);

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

// its client would read the bytes of a body as the start of the next response
void http_response_log_no_body (const CerverHttpStatus status) {

	cerver_log_warning (
		"http_response_send () - A response with status %u never has a body, it is sent without it",
		(unsigned int) status
	);

}

// a 1xx or a 204 does not say the length of a body (RFC 9110 section 8.6), a 304 can say the one of its 200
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

u8 http_response_send_message (
	const HttpReceive *http_receive, const CerverHttpStatus status,
	const HttpHeaders *headers,
	const void *header, const size_t header_len,
	const void *data, const size_t data_len,
	const unsigned int options
) {

	u8 retval = 1;

	const bool no_body = http_response_status_has_no_body (status);
	const void *body = no_body ? NULL : data;
	const size_t body_len = no_body ? 0 : data_len;

	if (no_body && data && data_len) http_response_log_no_body (status);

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
		retval = http_response_send_raw (http_receive, status, header, header_len, body, body_len);
	}

	else {
		HttpResponseMessage message;
		http_response_message_init (
			&message, status, headers, &http_receive->http_cerver->response_headers,
			header, header_len, body, body_len
		);

		http_response_message_no_content (http_receive, &message);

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
		http_response_message_init (&message, HTTP_STATUS_OK, NULL, NULL, header, header_len, NULL, 0);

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
	const HttpReceive *http_receive, const CerverHttpStatus status,
	const HttpHeaders *headers,
	const void *header, const size_t header_len,
	const void *data, const size_t data_len
) {

	return http_response_send_message (
		http_receive, status, headers, header, header_len, data, data_len,
		HTTP_RESPONSE_SEND_OPTION_TRANSFORM
	);

}

// the headers of a response are sent with its header,
// but the ones of a header that was set as bytes are only in those bytes
static const HttpHeaders *http_response_sent_headers (const HttpResponse *response) {

	return response->header_is_raw ? NULL : &response->headers;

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
				(const char *) response->res + header_len, response->res_len - header_len
			);
		}

		else {
			if (!response->header) http_response_compile_header (response);

			if (response->header) {
				retval = http_response_send_parts (
					http_receive, response->status,
					http_response_sent_headers (response),
					response->header, response->header_len,
					response->data, response->data_len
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
				response->data, response->data_len
			);
		}
	}

	return retval;

}

// creates & sends a response through the connection's socket
// returns 0 on success, 1 on error
u8 http_response_create_and_send (
	const CerverHttpStatus status, const void *data, size_t data_len,
	const HttpReceive *http_receive
) {

	u8 retval = 1;

	HttpResponse *response = http_response_create (status, data, data_len);
	if (response) {
		if (!http_response_compile (response)) {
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

	size_t sent = 0;
	int error = 0;
	u8 retval = http_response_transport_send_file (
		http_receive, file_fd, offset, remaining, &sent, &error
	);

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
	if (cerver_http_date_format (filestatus->st_mtime, last_modified)) {
		(void) http_response_add_header (response, HTTP_HEADER_LAST_MODIFIED, last_modified);
	}

}

// the status of a file that was just opened, or why it was not: errno is still the one of its open ().
// Only a regular file has contents to send
// returns the fd and the status of the file, -1 on error
static int http_response_file_take (const char *filename, int file_fd, struct stat *filestatus) {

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

// opens the file before its header is sent, so one that can not be read is not answered as if it could;
// a pipe does not block the thread
// returns the fd and the status of the file, -1 on error
static int http_response_file_open (const char *filename, struct stat *filestatus) {

	const int file_fd = open (filename, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	return http_response_file_take (filename, file_fd, filestatus);

}

// the errors of an open () of a path that names no file: the ones that asking for its status gives too
static bool http_response_file_is_missing (const int error) {

	return (error == ENOENT) || (error == ENOTDIR) || (error == ELOOP) || (error == ENAMETOOLONG);

}

// the file that is sent, once it was opened
typedef struct HttpResponseFile {

	CerverHttpStatus status;

	const char *filename;
	int fd;
	const struct stat *filestatus;

	// NULL for a file that a handler sends
	const HttpResponseFileOptions *options;

	HttpRange range;

} HttpResponseFile;

// the header was already sent, so only the bytes of the file are added to the stats,
// the response ends where its header said when the file still has the expected bytes
// The loop of a connection sends the file after this returns: the descriptor is given to it, instead of a
// copy that would be made and closed in each response, and the caller has none to close (HTTP_RESPONSE_FILE_GIVEN)
static u8 http_response_send_file_actual (
	const HttpReceive *http_receive, HttpResponseFile *file
) {

	const HttpRange *range = &file->range;

	size_t total_sent = 0;
	u8 retval = 1;

	HttpConnection *connection = http_receive->connection;
	if (connection) {
		const int given = file->fd;
		file->fd = HTTP_RESPONSE_FILE_GIVEN;

		int error = 0;
		retval = http_connection_send_file_given (
			connection, given, file->filename, file->filestatus, range->start, range->length, &error
		);

		if (!retval) total_sent = range->length;

		else http_response_send_failed (http_receive, "sendfile", error, range->length);
	}

	else {
		off_t offset = range->start;
		retval = http_response_send_file_pipe (
			http_receive, file->fd, &offset, range->length, &total_sent
		);
	}

	http_response_sent_bytes (http_receive, total_sent);

	if (!retval) http_response_body_sent (http_receive, total_sent, range->length);

	return retval;

}

// a response with its own Vary does not get the one that the application set for all the responses, nor the one of
// CORS: the file has all of them
static void http_response_file_vary (const HttpReceive *http_receive, HttpResponse *response) {

	const HttpHeaders *defaults = &http_receive->http_cerver->response_headers;
	const HttpHeaderField *field = http_headers_find_with_name (
		&response->headers, http_response_vary_name, sizeof (http_response_vary_name) - 1, 0
	) ? NULL : http_headers_find_with_name (
		defaults, http_response_vary_name, sizeof (http_response_vary_name) - 1, 0
	);

	const bool cors = http_receive->endpoint && http_receive->endpoint->resolved.cors;
	(void) http_response_header_add_with_name (
		response, http_response_vary_name,
		cors ? http_response_vary_origin_and_encoding : http_response_vary_encoding
	);

	if (field) {
		size_t length = 0;
		const char *value = http_headers_field_value (defaults, field, &length);

		(void) http_response_header_changed (
			response, http_headers_add_with_name (
				&response->headers, http_response_vary_name, sizeof (http_response_vary_name) - 1, value, length
			), http_response_vary_name, value, length
		);
	}

}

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

		if (options->encoding) {
			retval = http_response_add_header (response, HTTP_HEADER_CONTENT_ENCODING, options->encoding);
		}

		if (options->vary) http_response_file_vary (http_receive, response);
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
		&& cerver_http_conditional_range_applies (request, etag, etag_length)
	) {
		const String *value = request->headers[HTTP_HEADER_RANGE];
		result = cerver_http_range_parse (value->str, value->len, file->filestatus->st_size, &file->range);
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

	response->status = partial ? (CerverHttpStatus) HTTP_STATUS_PARTIAL_CONTENT : file->status;

	// the type of a compressed file is the one of its contents
	http_response_add_content_type_header (
		response, cerver_http_content_type_from_filename (file->options ? file->options->filename : file->filename)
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

// a range that starts after the end of the file gets a 416 with the size of the file,
// without the headers that the handler wrote for its contents
static u8 http_response_send_file_unsatisfiable (
	const HttpReceive *http_receive, const off_t file_size
) {

	u8 retval = 1;

	HttpResponse *response = http_response_get ();
	if (response) {
		response->status = HTTP_STATUS_RANGE_NOT_SATISFIABLE;

		(void) http_response_add_custom_header (
			response, HTTP_HEADER_CONTENT_RANGE, "bytes */%lld", (long long) file_size
		);

		(void) http_response_add_content_length_header (response, 0);

		http_response_compile_header (response);

		retval = http_response_send_message (
			http_receive, response->status, &response->headers,
			response->header, response->header_len, NULL, 0, 0
		);

		http_response_return (response);
	}

	return retval;

}

static u8 http_response_send_file_contents (
	const HttpReceive *http_receive, const HttpResponse *response, HttpResponseFile *file
) {

	u8 retval = 1;

	const bool no_body = http_response_status_has_no_body (response->status);
	if (no_body && file->range.length) http_response_log_no_body (response->status);

	// a HEAD request only receives the header
	if (no_body || http_response_is_head (http_receive)) {
		retval = http_response_send_message (
			http_receive, response->status, &response->headers,
			response->header, response->header_len, NULL, 0, 0
		);
	}

	// pipe header
	else if (!http_response_send_message (
		http_receive, response->status, &response->headers,
		response->header, response->header_len, NULL, 0,
		HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY
	)) {
		retval = http_response_send_file_actual (http_receive, file);
	}

	return retval;

}

static u8 http_response_send_file_opened (
	const HttpReceive *http_receive, HttpResponseFile *file
) {

	u8 retval = 1;

	// the response that the handler wrote in its context goes with the file, with its headers;
	// a request without one takes a new response
	HttpResponse *written = http_response_writer_take ((HttpReceive *) http_receive);
	HttpResponse *response = written ? written : http_response_get ();
	if (response) {
		char etag[HTTP_ETAG_SIZE] = { 0 };
		const size_t etag_length = cerver_http_etag_from_file (file->filestatus, etag);

		// If-None-Match is checked before Range (RFC 9110 section 13.2.2)
		const bool not_modified = (file->status == HTTP_STATUS_OK)
			&& cerver_http_conditional_not_modified (
				http_receive->request, etag, etag_length, file->filestatus->st_mtime
			);

		const HttpRangeResult result = http_response_file_range (http_receive, file, etag, etag_length);

		if (!not_modified && (result == HTTP_RANGE_RESULT_UNSATISFIABLE)) {
			retval = http_response_send_file_unsatisfiable (http_receive, file->filestatus->st_size);
		}

		else if (!http_response_file_headers (http_receive, response, file, result == HTTP_RANGE_RESULT_PARTIAL)) {
			http_response_file_validators (response, file->filestatus, etag);

			http_response_compile_header (response);

			#ifdef HTTP_RESPONSE_DEBUG
			cerver_log_msg ("\n%s\n", (const char *) response->header);
			#endif

			retval = not_modified ?
				http_response_send_not_modified_header (http_receive, response->header, response->header_len) :
				http_response_send_file_contents (http_receive, response, file);
		}

		// a written response goes back to the cache of its thread, the other one to its pool
		if (written) http_response_delete (written);
		else http_response_return (response);
	}

	return retval;

}

// a file of Zstandard with a big window would be an error in the client
static bool http_response_file_is_readable (const int file_fd, const HttpResponseFileOptions *options) {

	bool readable = true;

	if (options && options->zstd) {
		u8 header[HTTP_COMPRESSION_ZSTD_HEADER_SIZE] = { 0 };
		const ssize_t length = pread (file_fd, header, HTTP_COMPRESSION_ZSTD_HEADER_SIZE, 0);

		readable = (length > 0) && cerver_http_compression_zstd_is_readable (header, (size_t) length);
	}

	return readable;

}

// sends a file that is open and has its status, and closes it unless its connection took it
// returns 0 on success, 1 on error
static u8 http_response_send_file_taken (
	const HttpReceive *http_receive,
	const CerverHttpStatus status,
	const char *filename, const int file_fd, struct stat *filestatus,
	const HttpResponseFileOptions *options
) {

	u8 retval = 1;

	HttpResponseFile file = { status, filename, file_fd, filestatus, options, { 0, 0, 0 } };

	if (http_response_file_is_readable (file_fd, options)) {
		retval = http_response_send_file_opened (http_receive, &file);
	}

	// a file that was given to its connection is closed by it
	if (file.fd != HTTP_RESPONSE_FILE_GIVEN) (void) close (file.fd);

	return retval;

}

u8 http_response_send_file_with_options (
	const HttpReceive *http_receive,
	const CerverHttpStatus status,
	const char *filename, struct stat *filestatus,
	const HttpResponseFileOptions *options
) {

	const int file_fd = http_response_file_open (filename, filestatus);

	return (file_fd > -1) ?
		http_response_send_file_taken (http_receive, status, filename, file_fd, filestatus, options) : 1;

}

u8 http_response_send_file_internal (
	const HttpReceive *http_receive,
	const CerverHttpStatus status,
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
	const CerverHttpStatus status,
	const char *filename
) {

	u8 retval = 1;

	struct stat filestatus = CERVER_ZERO_INITIALIZER;

	// the file is opened without asking first whether it exists, a system call less in each one that does:
	// a path that names no file fails to open, with the errors that its status would have
	int file_fd = open (filename, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if ((file_fd < 0) && http_response_file_is_missing (errno)) {
		cerver_log_error (
			"http_response_send_file () - File %s not found!",
			filename
		);
	}

	else {
		file_fd = http_response_file_take (filename, file_fd, &filestatus);
		if (file_fd > -1) {
			retval = http_response_send_file_taken (
				http_receive, status, filename, file_fd, &filestatus, NULL
			);
		}
	}

	return retval;

}

// works like http_response_send_file ()
// but generates filename on the fly
u8 http_response_send_file_generate (
	const HttpReceive *http_receive,
	const CerverHttpStatus status,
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

// sends the data with its type and its length as the headers of a response,
// the data is not copied and the response is used again
static u8 http_response_render (
	const HttpReceive *http_receive,
	const CerverHttpStatus status, const CerverHttpContentType type,
	const char *data, const size_t data_len
) {

	u8 retval = 1;

	HttpResponse *response = http_receive->cr->connection ?
		(HttpResponse *) http_response_new () : NULL;

	if (response) {
		response->status = status;

		(void) http_response_add_content_type_header (response, type);
		(void) http_response_add_content_length_header (response, data_len);

		http_response_compile_header (response);

		#ifdef HTTP_RESPONSE_DEBUG
		cerver_log_msg ("\n%s\n", (const char *) response->header);
		#endif

		if (response->header) {
			retval = http_response_send_parts (
				http_receive, status, &response->headers,
				response->header, response->header_len,
				data, data_len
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
	const CerverHttpStatus status,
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
	const CerverHttpStatus status,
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

static CerverHttpContentType http_response_handle_video_content (
	const char *filename
) {

	CerverHttpContentType content_type = HTTP_CONTENT_TYPE_MP4;

	unsigned int ext_len = 0;
	const char *ext = files_get_file_extension_reference (
		filename, &ext_len
	);

	if (ext) {
		content_type = cerver_http_content_type_with_extension (ext);
	}

	return content_type;

}

// the headers of the whole video, a 200 has no Content-Range
static void http_response_add_video_whole_headers (
	HttpResponse *response,
	const CerverHttpContentType content_type, const CerverHttpBytesRange *bytes_range
) {

	(void) http_response_add_header (response, HTTP_HEADER_ACCEPT_RANGES, "bytes");

	(void) http_response_add_content_type_header (response, content_type);

	(void) http_response_add_content_length_header (response, (const size_t) bytes_range->chunk_size);

}

// the bytes of the range after the header was sent, as the ones of any other file: its connection takes the file
static u8 http_response_handle_video_send (
	const HttpReceive *http_receive, HttpResponseFile *file, const CerverHttpBytesRange *bytes_range
) {

	file->range.start = (off_t) bytes_range->start;
	file->range.length = (size_t) bytes_range->chunk_size;
	file->range.file_size = (off_t) bytes_range->file_size;

	return http_response_send_file_actual (http_receive, file);

}

// a 206 with the range, or a 200 with the whole video
static u8 http_response_handle_video_internal (
	const HttpReceive *http_receive, HttpResponseFile *file,
	const CerverHttpBytesRange *bytes_range,
	const CerverHttpStatus status
) {

	u8 retval = 1;

	HttpResponse *response = http_response_get ();
	if (response) {
		response->status = status;

		const CerverHttpContentType content_type = http_response_handle_video_content (file->filename);
		if (status == HTTP_STATUS_PARTIAL_CONTENT) http_response_add_video_headers (response, content_type, bytes_range);
		else http_response_add_video_whole_headers (response, content_type, bytes_range);

		http_response_compile_header (response);

		if (!http_response_send_message (
			http_receive, response->status, &response->headers,
			response->header, response->header_len, NULL, 0,
			HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY
		)) {
			// an empty video has no bytes to send, and a HEAD request only receives the header
			retval = (bytes_range->chunk_size && !http_response_is_head (http_receive)) ?
				http_response_handle_video_send (http_receive, file, bytes_range) : 0;
		}

		http_response_return (response);
	}

	return retval;

}

// a range that starts after the end of the video gets a 416 with the size of the video
static u8 http_response_handle_video_unsatisfiable (
	const HttpReceive *http_receive, const CerverHttpBytesRange *bytes_range
) {

	u8 retval = 1;

	HttpResponse *response = http_response_get ();
	if (response) {
		response->status = HTTP_STATUS_RANGE_NOT_SATISFIABLE;

		(void) http_response_add_custom_header (
			response, HTTP_HEADER_CONTENT_RANGE, "bytes */%ld", bytes_range->file_size
		);

		(void) http_response_add_content_length_header (response, 0);

		http_response_compile_header (response);

		retval = http_response_send_message (
			http_receive, response->status, &response->headers,
			response->header, response->header_len, NULL, 0, 0
		);

		http_response_return (response);
	}

	return retval;

}

// bytes=N- sends at most the bytes that the cerver has for it, and never after the last one of the video
static void http_response_video_range_open (CerverHttpBytesRange *bytes_range, const long chunk_size) {

	const long last = bytes_range->file_size - 1;

	// a start after the end of the video is answered with 416, it can be the biggest number
	const bool cut = (bytes_range->start <= last) && ((last - bytes_range->start) >= chunk_size);

	bytes_range->end = cut ? (bytes_range->start + chunk_size - 1) : last;

}

// bytes=N-M includes M, and ends with the video (it sent one byte less and read after its end)
static void http_response_video_range_full (CerverHttpBytesRange *bytes_range) {

	const long last = bytes_range->file_size - 1;
	if (bytes_range->end > last) bytes_range->end = last;

}

// the last bytes of the file, all of it when the file is smaller than the suffix:
// the end of the range was the number of bytes, it becomes the last byte of the video
static void http_response_video_range_suffix (CerverHttpBytesRange *bytes_range) {

	const long suffix = (bytes_range->end < bytes_range->file_size) ?
		bytes_range->end : bytes_range->file_size;

	bytes_range->start = bytes_range->file_size - suffix;
	bytes_range->end = bytes_range->file_size - 1;

}

// the range of the video with its last byte, its size is what is sent
static void http_response_video_range_resolve (CerverHttpBytesRange *bytes_range, const long chunk_size) {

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
	const HttpReceive *http_receive, HttpResponseFile *file,
	const CerverHttpBytesRange *bytes_range
) {

	u8 retval = 1;

	if (bytes_range->type == HTTP_RANGE_TYPE_NONE) {
		retval = http_response_handle_video_internal (http_receive, file, bytes_range, HTTP_STATUS_OK);
	}

	else if (bytes_range->start < bytes_range->file_size) {
		retval = http_response_handle_video_internal (
			http_receive, file, bytes_range, HTTP_STATUS_PARTIAL_CONTENT
		);
	}

	else {
		retval = http_response_handle_video_unsatisfiable (http_receive, bytes_range);
	}

	return retval;

}

// bytes=N-M with M before N is not a range, the request gets the whole video
static void http_response_video_range_check (CerverHttpBytesRange *bytes_range) {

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
		CerverHttpBytesRange bytes_range = {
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
		http_response_video_range_resolve (&bytes_range, (long) http_receive->http_cerver->video_chunk_size);

		HttpResponseFile file = { HTTP_STATUS_OK, filename, video_fd, &filestats, NULL, { 0, 0, 0 } };
		retval = http_response_handle_video_answer (http_receive, &file, &bytes_range);

		// a video that was given to its connection is closed by it
		if (file.fd != HTTP_RESPONSE_FILE_GIVEN) (void) close (file.fd);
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
	const CerverHttpStatus status,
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
	const CerverHttpStatus status, const char *json, const size_t json_len
) {

	return json ? http_response_create_json_common (
		status, json, json_len
	) : NULL;

}

// the type of the value of a json body
typedef enum HttpResponseJsonType {

	HTTP_RESPONSE_JSON_TYPE_STRING,
	HTTP_RESPONSE_JSON_TYPE_INTEGER,
	HTTP_RESPONSE_JSON_TYPE_REAL,
	HTTP_RESPONSE_JSON_TYPE_BOOLEAN

} HttpResponseJsonType;

// the only member of a json body, with the value of its type
typedef struct HttpResponseJsonMember {

	const char *key;
	HttpResponseJsonType type;

	const char *string;
	i64 integer;
	double real;
	bool boolean;

} HttpResponseJsonMember;

// writes { "key": value } with the separators ", " and ": " that the json bodies always had
static void http_response_json_body_write (
	CerverJsonWriter *writer, const HttpResponseJsonMember *member
) {

	cerver_json_writer_object_begin (writer);
	cerver_json_writer_key (writer, member->key);

	switch (member->type) {
		case HTTP_RESPONSE_JSON_TYPE_STRING:
			cerver_json_writer_string (writer, member->string, strlen (member->string));
			break;

		case HTTP_RESPONSE_JSON_TYPE_INTEGER: cerver_json_writer_integer (writer, member->integer); break;
		case HTTP_RESPONSE_JSON_TYPE_REAL: cerver_json_writer_real (writer, member->real); break;
		case HTTP_RESPONSE_JSON_TYPE_BOOLEAN: cerver_json_writer_boolean (writer, member->boolean); break;
	}

	cerver_json_writer_object_end (writer);

}

// a body that fit in the stack, in memory of its own
static char *http_response_json_body_copy (const char *text, const size_t length) {

	char *body = (char *) malloc (length + 1);
	if (body) (void) memcpy (body, text, length + 1);

	return body;

}

// a body that did not fit in the stack, written again in memory of its size:
// the same member was already written without an error, so only its bytes were missing
static char *http_response_json_body_long (
	const HttpResponseJsonMember *member, const size_t length
) {

	char *body = (char *) malloc (length + 1);
	if (body) {
		CerverJsonWriter writer;
		cerver_json_writer_init (&writer, body, length + 1, CERVER_JSON_FLAGS_NONE);
		http_response_json_body_write (&writer, member);
		(void) cerver_json_writer_end (&writer);
	}

	return body;

}

// the body { "key": value } of the json responses,
// the key and a string value are escaped by the json writer and must be UTF-8,
// a real is written without the locale, and a NaN or an infinite value is an error
// returns the body allocated with malloc (), or NULL on error
static char *http_response_json_body (const HttpResponseJsonMember *member) {

	char *body = NULL;

	char buffer[HTTP_RESPONSE_JSON_BODY_SIZE];
	CerverJsonWriter writer;

	cerver_json_writer_init (&writer, buffer, HTTP_RESPONSE_JSON_BODY_SIZE, CERVER_JSON_FLAGS_NONE);
	http_response_json_body_write (&writer, member);

	switch (cerver_json_writer_end (&writer)) {
		case CERVER_JSON_ERROR_NONE:
			body = http_response_json_body_copy (buffer, cerver_json_writer_length (&writer));
			break;

		case CERVER_JSON_ERROR_TRUNCATED:
			body = http_response_json_body_long (member, cerver_json_writer_length (&writer));
			break;

		default: break;
	}

	return body;

}

static char *http_response_json_body_string (const char *key, const char *value) {

	HttpResponseJsonMember member = CERVER_ZERO_INITIALIZER;
	member.key = key;
	member.type = HTTP_RESPONSE_JSON_TYPE_STRING;
	member.string = value;

	return http_response_json_body (&member);

}

static char *http_response_json_body_integer (const char *key, const i64 value) {

	HttpResponseJsonMember member = CERVER_ZERO_INITIALIZER;
	member.key = key;
	member.type = HTTP_RESPONSE_JSON_TYPE_INTEGER;
	member.integer = value;

	return http_response_json_body (&member);

}

static char *http_response_json_body_real (const char *key, const double value) {

	HttpResponseJsonMember member = CERVER_ZERO_INITIALIZER;
	member.key = key;
	member.type = HTTP_RESPONSE_JSON_TYPE_REAL;
	member.real = value;

	return http_response_json_body (&member);

}

static char *http_response_json_body_boolean (const char *key, const bool value) {

	HttpResponseJsonMember member = CERVER_ZERO_INITIALIZER;
	member.key = key;
	member.type = HTTP_RESPONSE_JSON_TYPE_BOOLEAN;
	member.boolean = value;

	return http_response_json_body (&member);

}

// the response owns the json, so its data is never left dangling,
// a response that is compiled again or sent in parts still has its body
static HttpResponse *http_response_create_json_owned (
	const CerverHttpStatus status, char *json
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
	const CerverHttpStatus status, const char *key, const char *value
) {

	return (key && value) ? http_response_create_json_owned (
		status, http_response_json_body_string (key, value)
	) : NULL;

}

// creates a HTTP response with the defined status code
// with a json body of type { "key": int_value }
// returns a new HTTP response instance ready to be sent
HttpResponse *http_response_json_int_value (
	const CerverHttpStatus status, const char *key, const int value
) {

	return key ? http_response_create_json_owned (
		status, http_response_json_body_integer (key, (i64) value)
	) : NULL;

}

// sends a HTTP response with custom status code
// with a json body of type { "key": int_value }
// returns 0 on success, 1 on error
u8 http_response_json_int_value_send (
	const HttpReceive *http_receive,
	const CerverHttpStatus status, const char *key, const int value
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
	const CerverHttpStatus status, const char *key, const long value
) {

	return key ? http_response_create_json_owned (
		status, http_response_json_body_integer (key, (i64) value)
	) : NULL;

}

// sends a HTTP response with custom status code
// with a json body of type { "key": large_int_value }
// returns 0 on success, 1 on error
u8 http_response_json_large_int_value_send (
	const HttpReceive *http_receive,
	const CerverHttpStatus status, const char *key, const long value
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
	const CerverHttpStatus status, const char *key, const double value
) {

	return key ? http_response_create_json_owned (
		status, http_response_json_body_real (key, value)
	) : NULL;

}

// sends a HTTP response with custom status code
// with a json body of type { "key": double_value }
// returns 0 on success, 1 on error
u8 http_response_json_real_value_send (
	const HttpReceive *http_receive,
	const CerverHttpStatus status, const char *key, const double value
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
	const CerverHttpStatus status, const char *key, const bool value
) {

	return key ? http_response_create_json_owned (
		status, http_response_json_body_boolean (key, value)
	) : NULL;

}

// sends a HTTP response with custom status code
// with a json body of type { "key": bool_value }
// returns 0 on success, 1 on error
u8 http_response_json_bool_value_send (
	const HttpReceive *http_receive,
	const CerverHttpStatus status, const char *key, const bool value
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
	const CerverHttpStatus status, const char *key, const char *value
) {

	char *json = http_response_json_body_string (key, value);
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
	const CerverHttpStatus status, const char *key, const char *value
) {

	HttpResponse *response = http_response_json_internal (status, key, value);
	if (response) (void) http_response_compile (response);

	return response;

}

// creates a http response with the defined status code ready to be sent
// and a data (body) with a json message of type { msg: "your message" }
HttpResponse *http_response_json_msg (
	const CerverHttpStatus status, const char *msg
) {

	return msg ? http_response_json_internal_compiled (status, "msg", msg) : NULL;

}

// creates and sends a http json message response with the defined status code & message
// returns 0 on success, 1 on error
u8 http_response_json_msg_send (
	const HttpReceive *http_receive,
	const CerverHttpStatus status, const char *msg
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
	const CerverHttpStatus status, const char *error_msg
) {

	return error_msg ? http_response_json_internal_compiled (status, "error", error_msg) : NULL;

}

// creates and sends a http json error response with the defined status code & message
// returns 0 on success, 1 on error
u8 http_response_json_error_send (
	const HttpReceive *http_receive,
	const CerverHttpStatus status, const char *error_msg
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
	const CerverHttpStatus status, const char *key, const char *value
) {

	return (key && value) ? http_response_json_internal_compiled (status, key, value) : NULL;

}

// creates and sends a http custom json response with the defined status code & key-value
// returns 0 on success, 1 on error
u8 http_response_json_key_value_send (
	const HttpReceive *http_receive,
	const CerverHttpStatus status, const char *key, const char *value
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
	const CerverHttpStatus status, const char *json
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
	const CerverHttpStatus status, const char *json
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
	const CerverHttpStatus status, const char *json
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
	const CerverHttpStatus status,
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
	const CerverHttpStatus status,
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
	const CerverHttpStatus status,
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

// a pool that could not be filled is released by http_responses_end ()
unsigned int http_responses_init (void) {

	unsigned int retval = 1;

	http_responses_pool = pool_create (http_response_delete);
	if (http_responses_pool) {
		pool_set_create (http_responses_pool, http_response_new);
		pool_set_produce_if_empty (http_responses_pool, true);
		if (!pool_init (
			http_responses_pool, http_response_new, HTTP_RESPONSE_POOL_INIT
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

void http_responses_end (void) {

	pool_delete (http_responses_pool);
	http_responses_pool = NULL;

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

static const char http_response_gateway_timeout[] = HTTP_RESPONSE_GATEWAY_TIMEOUT;

// the bytes of a complete response of cerver that its request takes: the one of a HEAD ends with its header
static size_t http_response_complete_length (
	const HttpReceive *http_receive, const size_t length, const size_t body_length
) {

	return http_response_is_head (http_receive) ? (length - body_length) : length;

}

u8 http_response_send_unavailable (const HttpReceive *http_receive) {

	struct iovec part = {
		(void *) http_response_service_unavailable,
		http_response_complete_length (
			http_receive, sizeof (http_response_service_unavailable) - 1,
			sizeof (HTTP_RESPONSE_SERVICE_UNAVAILABLE_BODY) - 1
		)
	};

	return http_response_send_pieces_status (
		http_receive, HTTP_STATUS_SERVICE_UNAVAILABLE, &part, 1
	);

}

const char *http_response_abandoned_bytes (
	const HttpReceive *http_receive, const CerverHttpStatus status, size_t *length
) {

	const bool timeout = (status == HTTP_STATUS_GATEWAY_TIMEOUT);

	*length = timeout ?
		http_response_complete_length (
			http_receive, sizeof (http_response_gateway_timeout) - 1,
			sizeof (HTTP_RESPONSE_GATEWAY_TIMEOUT_BODY) - 1
		) :
		http_response_complete_length (
			http_receive, sizeof (http_response_service_unavailable) - 1,
			sizeof (HTTP_RESPONSE_SERVICE_UNAVAILABLE_BODY) - 1
		);

	return timeout ? http_response_gateway_timeout : http_response_service_unavailable;

}

u8 http_response_send_abandoned (
	const HttpReceive *http_receive, const CerverHttpStatus status, const int sock_fd
) {

	u8 retval = 1;

	if (sock_fd >= 0) {
		size_t length = 0;
		const char *bytes = http_response_abandoned_bytes (http_receive, status, &length);

		const ssize_t sent = send (sock_fd, bytes, length, MSG_NOSIGNAL | MSG_DONTWAIT);

		retval = (sent == (ssize_t) length) ? 0 : 1;
	}

	return retval;

}

#pragma endregion

#pragma region writer

// the keys of the answers of one member that cerver writes
static const char *http_response_json_message_key = { "msg" };
static const char *http_response_json_error_key = { "error" };

// the response that a handler writes in the context of its request: its status and its headers
// it is taken from the cache of the thread the first time that the handler sets something of it,
// and it goes back when the response is sent or when its request ends, so a request allocates nothing for it
static HttpResponse *http_response_writer_get (HttpReceive *context) {

	if (!context->writer) {
		context->writer = (HttpResponse *) http_response_new ();

		if (context->writer) context->writer->headers.max_length = context->http_cerver->max_response_headers_size;
	}

	return context->writer;

}

// the response that the handler wrote, that is not of the context anymore; NULL when it wrote none
HttpResponse *http_response_writer_take (HttpReceive *context) {

	HttpResponse *writer = context->writer;

	context->writer = NULL;

	return writer;

}

void http_response_writer_release (HttpReceive *context) {

	http_response_delete (http_response_writer_take (context));

}

// a request takes one response: the one that its handler sent or began as a stream, or the one that cerver
// tried to send for it; another one is refused, and what the handler wrote for it is dropped,
// so nothing of a second response follows the first one in its connection
static bool http_response_writer_is_answered (HttpReceive *context) {

	const bool answered = context->responded;

	if (answered) {
		cerver_log_warning ("cerver_http_response_send () - The request was already answered");

		http_response_writer_release (context);
	}

	return answered;

}

void cerver_http_response_set_status (
	CerverHttpContext *context, const CerverHttpStatus status
) {

	HttpResponse *writer = context ? http_response_writer_get (context) : NULL;
	if (writer) writer->status = status;

}

u8 cerver_http_response_set_header (
	CerverHttpContext *context,
	const CerverHttpHeader header, const char *value
) {

	HttpResponse *writer = context ? http_response_writer_get (context) : NULL;

	return (writer && (header != HTTP_HEADER_TRANSFER_ENCODING)) ?
		http_response_header_set (writer, header, value) : 1;

}

u8 cerver_http_response_add_header (
	CerverHttpContext *context,
	const CerverHttpHeader header, const char *value
) {

	HttpResponse *writer = context ? http_response_writer_get (context) : NULL;

	return (writer && (header != HTTP_HEADER_TRANSFER_ENCODING)) ?
		http_response_header_add (writer, header, value) : 1;

}

u8 cerver_http_response_set_header_with_name (
	CerverHttpContext *context,
	const char *name, const char *value
) {

	HttpResponse *writer = context ? http_response_writer_get (context) : NULL;

	return (writer && name && !http_response_header_is_managed (name)) ?
		http_response_header_set_with_name (writer, name, value) : 1;

}

u8 cerver_http_response_add_header_with_name (
	CerverHttpContext *context,
	const char *name, const char *value
) {

	HttpResponse *writer = context ? http_response_writer_get (context) : NULL;

	return (writer && name && !http_response_header_is_managed (name)) ?
		http_response_header_add_with_name (writer, name, value) : 1;

}

u8 cerver_http_response_set_priority (
	CerverHttpContext *context, const u8 urgency, const bool incremental
) {

	const Http2Priority priority = { urgency, incremental };

	char value[HTTP2_PRIORITY_VALUE_SIZE] = { 0 };

	return http2_priority_write (&priority, value, HTTP2_PRIORITY_VALUE_SIZE) ?
		cerver_http_response_set_header_with_name (context, HTTP2_PRIORITY_HEADER, value) : 1;

}

// a status whose response never has a body does not get a Content-Length
static bool http_response_writer_has_length (const CerverHttpStatus status) {

	return (status >= HTTP_STATUS_OK)
		&& (status != HTTP_STATUS_NO_CONTENT)
		&& (status != HTTP_STATUS_NOT_MODIFIED);

}

// the handler set one length, and it is a number: who reads more than one, or another value, can refuse the response
static bool http_response_writer_length_is_valid (const HttpResponse *writer) {

	size_t length = 0;
	const char *value = (http_response_header_count (writer, HTTP_HEADER_CONTENT_LENGTH) == 1) ?
		http_response_header_get (writer, HTTP_HEADER_CONTENT_LENGTH, 0, &length) : NULL;

	bool valid = value && length;
	for (size_t idx = 0; valid && (idx < length); idx++) {
		valid = (value[idx] >= '0') && (value[idx] <= '9');
	}

	return valid;

}

// a handler that answers a HEAD without the body keeps the length that it set: it is the one of the response to a GET
// (RFC 9110 section 8.6)
static bool http_response_writer_keeps_length (
	const HttpReceive *http_receive, const HttpResponse *writer, const void *data
) {

	return !data && http_response_is_head (http_receive) && http_response_writer_length_is_valid (writer);

}

// sends what the handler wrote in its context with a body, and gives its response back:
// the header is compiled in the response and the body is copied once, to the output of its connection
static u8 http_response_writer_send (
	HttpReceive *context, const void *data, const size_t length
) {

	u8 retval = 1;

	HttpResponse *writer = http_response_writer_is_answered (context) ?
		NULL : http_response_writer_get (context);

	if (writer) {
		const size_t body_length = data ? length : 0;

		if (
			http_response_writer_has_length (writer->status)
			&& !http_response_writer_keeps_length (context, writer, data)
		) {
			(void) http_response_add_content_length_header (writer, body_length);
		}

		http_response_compile_header (writer);

		if (writer->header) {
			retval = http_response_send_parts (
				context, writer->status, &writer->headers,
				writer->header, writer->header_len,
				data, body_length
			);
		}

		http_response_writer_release (context);
	}

	return retval;

}

u8 cerver_http_response_send (
	CerverHttpContext *context,
	const void *data, const size_t length
) {

	return context ? http_response_writer_send (context, data, length) : 1;

}

u8 cerver_http_response_send_content (
	CerverHttpContext *context, const CerverHttpContentType type,
	const void *data, const size_t length
) {

	u8 retval = 1;

	HttpResponse *writer = context ? http_response_writer_get (context) : NULL;
	if (writer) {
		(void) http_response_add_content_type_header (writer, type);

		retval = http_response_writer_send (context, data, length);
	}

	return retval;

}

u8 cerver_http_response_send_text (
	CerverHttpContext *context,
	const char *text, const size_t length
) {

	return cerver_http_response_send_content (context, HTTP_CONTENT_TYPE_TXT, text, length);

}

u8 cerver_http_response_send_json (
	CerverHttpContext *context,
	const char *json, const size_t length
) {

	return cerver_http_response_send_content (context, HTTP_CONTENT_TYPE_JSON, json, length);

}

u8 cerver_http_response_send_file (
	CerverHttpContext *context, const char *filename
) {

	u8 retval = 1;

	if (context && filename && !http_response_writer_is_answered (context)) {
		const CerverHttpStatus status = context->writer ?
			context->writer->status : (CerverHttpStatus) HTTP_STATUS_OK;

		// the response of the context goes with the file, a file that was not found leaves it there
		retval = http_response_send_file (context, status, filename);
	}

	return retval;

}

u8 cerver_http_response_send_video (
	CerverHttpContext *context, const char *filename
) {

	u8 retval = 1;

	if (context && filename && !http_response_writer_is_answered (context)) {
		retval = http_response_handle_video (context, filename);

		// a video is answered with its own status and headers
		if (!retval) http_response_writer_release (context);
	}

	return retval;

}

// a body { "key": value } that did not fit in the stack is written again in memory of its size
static u8 http_response_writer_send_member_long (
	HttpReceive *context, const HttpResponseJsonMember *member, const size_t length
) {

	u8 retval = 1;

	char *body = http_response_json_body_long (member, length);
	if (body) {
		retval = cerver_http_response_send_json (context, body, length);

		free (body);
	}

	return retval;

}

// answers a request with { "key": value } and a status: the body is written in the stack
// and copied once to the output of its connection
static u8 http_response_writer_send_member (
	HttpReceive *context, const CerverHttpStatus status,
	const HttpResponseJsonMember *member
) {

	u8 retval = 1;

	char buffer[HTTP_RESPONSE_JSON_BODY_SIZE];
	CerverJsonWriter writer;

	cerver_json_writer_init (&writer, buffer, HTTP_RESPONSE_JSON_BODY_SIZE, CERVER_JSON_FLAGS_NONE);
	http_response_json_body_write (&writer, member);

	const CerverJsonErrorCode error = cerver_json_writer_end (&writer);

	if ((error == CERVER_JSON_ERROR_NONE) || (error == CERVER_JSON_ERROR_TRUNCATED)) {
		cerver_http_response_set_status (context, status);

		retval = (error == CERVER_JSON_ERROR_NONE) ?
			cerver_http_response_send_json (context, buffer, cerver_json_writer_length (&writer)) :
			http_response_writer_send_member_long (context, member, cerver_json_writer_length (&writer));
	}

	return retval;

}

static u8 http_response_writer_send_string (
	HttpReceive *context, const CerverHttpStatus status,
	const char *key, const char *value
) {

	u8 retval = 1;

	if (context && key && value) {
		HttpResponseJsonMember member = CERVER_ZERO_INITIALIZER;
		member.key = key;
		member.type = HTTP_RESPONSE_JSON_TYPE_STRING;
		member.string = value;

		retval = http_response_writer_send_member (context, status, &member);
	}

	return retval;

}

u8 cerver_http_response_send_json_message (
	CerverHttpContext *context,
	const CerverHttpStatus status, const char *message
) {

	return http_response_writer_send_string (context, status, http_response_json_message_key, message);

}

u8 cerver_http_response_send_json_error (
	CerverHttpContext *context,
	const CerverHttpStatus status, const char *error
) {

	return http_response_writer_send_string (context, status, http_response_json_error_key, error);

}

u8 cerver_http_response_send_json_key_value (
	CerverHttpContext *context,
	const CerverHttpStatus status, const char *key, const char *value
) {

	return http_response_writer_send_string (context, status, key, value);

}

u8 cerver_http_response_send_json_integer (
	CerverHttpContext *context,
	const CerverHttpStatus status, const char *key, const i64 value
) {

	u8 retval = 1;

	if (context && key) {
		HttpResponseJsonMember member = CERVER_ZERO_INITIALIZER;
		member.key = key;
		member.type = HTTP_RESPONSE_JSON_TYPE_INTEGER;
		member.integer = value;

		retval = http_response_writer_send_member (context, status, &member);
	}

	return retval;

}

u8 cerver_http_response_send_json_real (
	CerverHttpContext *context,
	const CerverHttpStatus status, const char *key, const double value
) {

	u8 retval = 1;

	if (context && key) {
		HttpResponseJsonMember member = CERVER_ZERO_INITIALIZER;
		member.key = key;
		member.type = HTTP_RESPONSE_JSON_TYPE_REAL;
		member.real = value;

		retval = http_response_writer_send_member (context, status, &member);
	}

	return retval;

}

u8 cerver_http_response_send_json_boolean (
	CerverHttpContext *context,
	const CerverHttpStatus status, const char *key, const bool value
) {

	u8 retval = 1;

	if (context && key) {
		HttpResponseJsonMember member = CERVER_ZERO_INITIALIZER;
		member.key = key;
		member.type = HTTP_RESPONSE_JSON_TYPE_BOOLEAN;
		member.boolean = value;

		retval = http_response_writer_send_member (context, status, &member);
	}

	return retval;

}

// a length starts a stream whose head says it, NULL any other
static u8 http_response_writer_begin (HttpReceive *context, const u64 *length) {

	u8 retval = 1;

	HttpResponse *writer = (context && !http_response_writer_is_answered (context)) ?
		http_response_writer_get (context) : NULL;

	if (writer) {
		// the header of the stream is copied to the output of its connection
		retval = length ?
			http_response_stream_begin_with_length (context, writer, *length) :
			http_response_stream_begin (context, writer);

		http_response_writer_release (context);
	}

	return retval;

}

u8 cerver_http_response_stream_begin (CerverHttpContext *context) {

	return http_response_writer_begin (context, NULL);

}

u8 http_response_writer_begin_with_length (HttpReceive *context, const u64 length) {

	return http_response_writer_begin (context, &length);

}

u8 http_response_writer_send_head (HttpReceive *context, const u64 *length) {

	u8 retval = 1;

	HttpResponse *writer = (context && !http_response_writer_is_answered (context)) ?
		http_response_writer_get (context) : NULL;

	if (writer) {
		if (!length || !http_response_add_content_length_header (writer, (size_t) *length)) {
			if (!writer->header) http_response_compile_header (writer);

			retval = http_response_send_message (
				context, writer->status, &writer->headers,
				writer->header, writer->header_len, NULL, 0,
				HTTP_RESPONSE_SEND_OPTION_HEADER_ONLY
			);
		}

		http_response_writer_release (context);
	}

	return retval;

}

u8 cerver_http_response_stream_write (
	CerverHttpContext *context,
	const void *data, const size_t length
) {

	return context ? http_response_stream_write (context, data, length) : 1;

}

u8 cerver_http_response_stream_end (CerverHttpContext *context) {

	return context ? http_response_stream_end (context) : 1;

}

u8 cerver_http_response_stream_abort (CerverHttpContext *context) {

	return context ? http_response_stream_abort (context) : 1;

}

bool cerver_http_response_stream_is_active (const CerverHttpContext *context) {

	return context ? http_response_stream_is_active (context) : false;

}

// only the stream of a handler that its event loop runs: the loop calls the method, and the handler of a pool
// of threads waits for its client by itself
u8 cerver_http_response_stream_on_drained (
	CerverHttpContext *context, CerverHttpStreamDrained drained, void *data
) {

	u8 retval = 1;

	if (
		context && context->connection && context->handling
		&& http_response_stream_is_active (context) && http_connection_is_in_loop (context->connection)
	) {
		context->stream_drained = drained;
		context->stream_drained_data = data;

		retval = 0;
	}

	return retval;

}

#pragma endregion

#pragma region prepared

// a prepared response is always compiled: its header and its body are ready to be sent by any thread
static CerverHttpPrepared *http_response_prepared_ready (HttpResponse *response) {

	if (response && http_response_compile (response)) {
		http_response_delete (response);
		response = NULL;
	}

	return response;

}

CerverHttpPrepared *cerver_http_prepared_create (
	const CerverHttpStatus status, const CerverHttpContentType type,
	const void *data, const size_t length
) {

	HttpResponse *response = http_response_create (status, data, data ? length : 0);
	if (response) {
		if (type != HTTP_CONTENT_TYPE_NONE) {
			(void) http_response_add_content_type_header (response, type);
		}

		if (http_response_writer_has_length (status)) {
			(void) http_response_add_content_length_header (response, response->data_len);
		}
	}

	return http_response_prepared_ready (response);

}

CerverHttpPrepared *cerver_http_prepared_create_json_message (
	const CerverHttpStatus status, const char *message
) {

	return http_response_json_msg (status, message);

}

CerverHttpPrepared *cerver_http_prepared_create_json_error (
	const CerverHttpStatus status, const char *error
) {

	return http_response_json_error (status, error);

}

CerverHttpPrepared *cerver_http_prepared_create_json_key_value (
	const CerverHttpStatus status, const char *key, const char *value
) {

	return http_response_json_key_value (status, key, value);

}

u8 cerver_http_prepared_set_header (
	CerverHttpPrepared *prepared,
	const CerverHttpHeader header, const char *value
) {

	u8 retval = 1;

	if (
		prepared && (header != HTTP_HEADER_TRANSFER_ENCODING)
		&& !http_response_header_set (prepared, header, value)
	) {
		retval = http_response_compile (prepared);
	}

	return retval;

}

u8 cerver_http_prepared_set_header_with_name (
	CerverHttpPrepared *prepared,
	const char *name, const char *value
) {

	u8 retval = 1;

	if (
		prepared && name && !http_response_header_is_managed (name)
		&& !http_response_header_set_with_name (prepared, name, value)
	) {
		retval = http_response_compile (prepared);
	}

	return retval;

}

void cerver_http_prepared_delete (CerverHttpPrepared *prepared) {

	http_response_delete (prepared);

}

u8 cerver_http_response_send_prepared (
	CerverHttpContext *context, const CerverHttpPrepared *prepared
) {

	u8 retval = 1;

	if (context && prepared && !http_response_writer_is_answered (context)) {
		// a prepared response is compiled, so sending it only reads it
		retval = http_response_send ((HttpResponse *) prepared, context);

		// what the handler wrote in its context is not sent
		http_response_writer_release (context);
	}

	return retval;

}

// the common responses of cerver, created with the first HTTP cerver of the process
static const CerverHttpPrepared *http_response_common (const CerverHttpCommonResponse common) {

	const CerverHttpPrepared *prepared = NULL;

	switch (common) {
		case CERVER_HTTP_COMMON_RESPONSE_OK: prepared = oki_doki; break;
		case CERVER_HTTP_COMMON_RESPONSE_BAD_REQUEST: prepared = bad_request_error; break;
		case CERVER_HTTP_COMMON_RESPONSE_BAD_USER: prepared = bad_user_error; break;
		case CERVER_HTTP_COMMON_RESPONSE_BAD_AUTH: prepared = bad_auth_error; break;
		case CERVER_HTTP_COMMON_RESPONSE_NOT_FOUND: prepared = not_found_error; break;
		case CERVER_HTTP_COMMON_RESPONSE_SERVER_ERROR: prepared = server_error; break;

		default: break;
	}

	return prepared;

}

u8 cerver_http_response_send_common (
	CerverHttpContext *context, const CerverHttpCommonResponse common
) {

	return cerver_http_response_send_prepared (context, http_response_common (common));

}

#pragma endregion
