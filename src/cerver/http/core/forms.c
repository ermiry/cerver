#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/arena.h"
#include "cerver/collections/pool.h"

#include "cerver/version.h"

#include "cerver/connection/connection.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/handler.h"
#include "cerver/network/network.h"
#include "cerver/packets/packets.h"
#include "cerver/system/timer.h"

#include "cerver/crypto/memory.h"

#include "cerver/http/core/custom.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pairs.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/headers/header.h"
#include "cerver/http/parser/parser.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/multipart.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/requests/url.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/stream.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/security/auth.h"
#include "cerver/http/security/proxy.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/handshake.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/threads/worker.h"

#include "cerver/utils/base64.h"
#include "cerver/utils/internal.h"
#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

static Pool *multi_parts_pool = NULL;

// the spaces that can be around the name and the value of a param
static const char http_mpart_spaces[] = { " \t" };

static const char *multi_part_header_value = { "multipart/form-data" };
static const size_t multi_part_header_value_len = 19;

// the last status that a method of the application can reject a request with
#define HTTP_MPART_REJECTION_LAST_STATUS		599

static const char *multi_part_form_data = { "form-data;" };
static const size_t multi_part_form_data_len = 10;

#pragma region mpart

unsigned int http_multi_parts_init_pool (void) {

	unsigned int retval = 1;

	multi_parts_pool = pool_create (http_multi_part_delete);
	if (multi_parts_pool) {
		pool_set_create (multi_parts_pool, http_multi_part_new);
		pool_set_produce_if_empty (multi_parts_pool, true);
		if (!pool_init (
			multi_parts_pool,
			http_multi_part_new,
			CERVER_HTTP_MULTI_PARTS_POOL_INIT
		)) {
			retval = 0;
		}

		else {
			cerver_log_error ("Failed to init HTTP multi-parts pool!");
		}
	}

	else {
		cerver_log_error ("Failed to create HTTP multi-parts pool!");
	}

	return retval;

}

// released by the last HTTP cerver of the process, after its requests ended
void http_multi_parts_end_pool (void) {

	pool_delete (multi_parts_pool);
	multi_parts_pool = NULL;

}

static inline MultiPart *http_multi_parts_get (void) {

	return (MultiPart *) pool_pop (multi_parts_pool);

}

void http_multi_parts_return (void *multi_part_ptr) {

	if (multi_part_ptr) {
		http_multi_part_reset ((MultiPart *) multi_part_ptr);

		(void) pool_push (multi_parts_pool, multi_part_ptr);
	}

}

bool is_multipart (const char *content) {

	if (strncasecmp (content, multi_part_header_value, multi_part_header_value_len)) return false;

	// its type ends there, or its params follow
	const char *next = content + multi_part_header_value_len;
	while ((*next == ' ') || (*next == '\t')) next += 1;

	return (*next == '\0') || (*next == ';');

}

// the params that the header of a part, or the content type of its request, can have
#define HTTP_MULTI_PART_PARAMS_MAX				(1 << 4)

// a pair that is not complete, or that the list does not take, is deleted
// returns 0 on success, 1 if the attribute could not be allocated
static u8 http_mpart_attribute_add (DoubleList *attributes, const char *name, const char *value) {

	KeyValuePair *pair = key_value_pair_create (name, value);
	if (pair && pair->key && pair->value && !dlist_insert_at_end (attributes, pair)) return 0;

	key_value_pair_delete (pair);

	return 1;

}

// a quoted-string value (RFC 7578, RFC 2183): it ends at the quote that is not escaped, the escapes of a quote and of
// a backslash are removed in place, and a ';' or a '=' inside it does not separate the params
// any other backslash is kept: browsers send the ones of a filename without an escape
// returns where the next param starts
static char *http_mpart_attribute_quoted (char *start, char **value) {

	char *read = start + 1;
	char *write = read;
	*value = write;

	while (*read && (*read != '"')) {
		if ((read[0] == '\\') && ((read[1] == '"') || (read[1] == '\\'))) read++;
		*write++ = *read++;
	}

	if (*read == '"') read++;
	*write = '\0';

	// what follows the closing quote until the next param is ignored
	read += strcspn (read, ";");

	return (*read == ';') ? (read + 1) : read;

}

// a token value, until the next ';'
// returns where the next param starts
static char *http_mpart_attribute_token (char *start, char **value) {

	char *end = start + strcspn (start, ";");
	const bool separator = (*end == ';');
	*end = '\0';

	*value = c_string_trim (start);

	return separator ? (end + 1) : end;

}

// the param that starts at the cursor, that is moved to where the next one starts
// returns 0 on success, 1 if the attribute could not be allocated or the header has too many of them
static u8 http_mpart_attribute_parse (DoubleList *attributes, char **cursor, bool *refused) {

	char *name = *cursor;
	char *end = name + strcspn (name, "=;");

	// an attribute without a value ("form-data; name") is ignored
	if (*end != '=') {
		*cursor = (*end == ';') ? (end + 1) : end;

		return 0;
	}

	// nothing is created for the param that the header can not have
	if (dlist_size (attributes) >= HTTP_MULTI_PART_PARAMS_MAX) {
		*refused = true;

		return 1;
	}

	*end = '\0';
	end += 1;
	end += strspn (end, http_mpart_spaces);

	char *value = NULL;
	*cursor = (*end == '"') ? http_mpart_attribute_quoted (end, &value) : http_mpart_attribute_token (end, &value);

	return http_mpart_attribute_add (attributes, c_string_trim (name), value);

}

// the attributes of a copy of the header, that is changed
// returns 0 on success, 1 if one of the attributes could not be allocated or they are too many
static u8 http_mpart_attributes_parse_copy (DoubleList *attributes, char *header_str, bool *refused) {

	u8 errors = 0;

	char *cursor = header_str;
	while (*cursor && !errors) {
		cursor += strspn (cursor, http_mpart_spaces);

		if (*cursor) errors = http_mpart_attribute_parse (attributes, &cursor, refused);
	}

	return errors;

}

// returns all the attributes, NULL if one of them could not be allocated, and when the header has more than
// HTTP_MULTI_PART_PARAMS_MAX of them, that refused says
static DoubleList *http_mpart_attributes_parse (const char *str, bool *refused) {

	*refused = false;

	DoubleList *attributes = dlist_init (key_value_pair_delete, NULL);

	char *header_str = strdup (str);
	if (!attributes || !header_str || http_mpart_attributes_parse_copy (attributes, header_str, refused)) {
		dlist_delete (attributes);
		attributes = NULL;
	}

	free (header_str);

	return attributes;

}

// the names of the params of a type are the same with any case (RFC 9110 section 5.6.6)
static const String *http_mpart_attribute_value (const DoubleList *attributes, const char *name) {

	const String *value = NULL;

	for (ListElement *le = dlist_start (attributes); le && !value; le = le->next) {
		const KeyValuePair *pair = (const KeyValuePair *) le->data;
		if (pair->key && !strcasecmp (pair->key->str, name)) value = pair->value;
	}

	return value;

}

unsigned int http_mpart_get_boundary (
	char *boundary,
	const char *content_type, const unsigned int content_type_len
) {

	unsigned int retval = 1;

	// the params start after the first separator
	const size_t type_len = strcspn (content_type, ";");
	if (content_type_len > type_len) {
		bool refused = false;
		DoubleList *attributes = http_mpart_attributes_parse (content_type + type_len + 1, &refused);
		if (attributes) {
			// key_value_pairs_print (attributes);

			const String *original_boundary = http_mpart_attribute_value (attributes, "boundary");
			if (original_boundary) {
				(void) snprintf (
					boundary, HTTP_MULTI_PART_BOUNDARY_MAX_SIZE - 1,
					"--%s", original_boundary->str
				);

				retval = 0;
			}

			dlist_delete (attributes);
		}
	}

	return retval;

}

// a file that could not be saved completely (for example, the uploads file system is full)
// is never reported as saved: the part keeps the error and the request is answered with 500
// returns 1 to stop the parser
static int http_receive_mpart_file_failed (
	HttpReceive *http_receive, MultiPart *multi_part,
	const char *operation, const int error
) {

	multi_part->error = error;

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_error (
		"Failed to %s %s to save multipart file - errno %d (%s) - wrote %" PRIu64,
		operation, multi_part->saved_filename, error,
		strerror_r (error, error_description, sizeof (error_description)),
		multi_part->total_wrote
	);

	// a file that was never opened is not this request's,
	// it may be another one with the same name, so it is never discarded
	if (multi_part->fd == -1) multi_part->saved_filename_len = 0;

	return http_receive_reject (
		http_receive, server_error, HTTP_RECEIVE_STATUS_UPLOAD_ERROR
	);

}

// sets in the part's saved filename the original one with a number,
// before its extension if it has one: "uploads/name.png" -> "uploads/name-1.png"
// returns 0 on success, 1 if the new filename does not fit
static int http_receive_mpart_file_number (
	MultiPart *multi_part, const char *original, const unsigned int number
) {

	const char *basename = strrchr (original, '/');
	const char *extension = strrchr (basename ? basename : original, '.');
	const int name_len = extension ? (int) (extension - original) : (int) strlen (original);

	const int written = snprintf (
		multi_part->saved_filename, HTTP_MULTI_PART_SAVED_FILENAME_SIZE,
		"%.*s-%u%s", name_len, original, number, extension ? extension : ""
	);

	if ((written < 0) || (written >= HTTP_MULTI_PART_SAVED_FILENAME_SIZE)) return 1;

	multi_part->saved_filename_len = written;

	return 0;

}

// opens the file where the part is saved, a file is never overwritten:
// if the filename already exists, a number is added to it
// returns 0 on success, 1 if the request was rejected
static int http_receive_mpart_file_open (
	HttpReceive *http_receive, MultiPart *multi_part
) {

	char original[HTTP_MULTI_PART_SAVED_FILENAME_SIZE] = { 0 };
	(void) snprintf (original, HTTP_MULTI_PART_SAVED_FILENAME_SIZE, "%s", multi_part->saved_filename);

	const int flags = O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC;
	const unsigned int mode = http_receive->http_cerver->uploads_file_mode;

	multi_part->fd = open (multi_part->saved_filename, flags, mode);

	for (
		unsigned int number = 1;
		(multi_part->fd == -1) && (errno == EEXIST) && (number <= HTTP_MULTI_PART_FILENAME_NUMBERS);
		number++
	) {
		if (http_receive_mpart_file_number (multi_part, original, number)) break;

		multi_part->fd = open (multi_part->saved_filename, flags, mode);
	}

	return (multi_part->fd == -1) ?
		http_receive_mpart_file_failed (http_receive, multi_part, "open", errno) : 0;

}

static const size_t http_receive_mpart_microseconds_per_second = 1000000;
static const size_t http_receive_mpart_nanoseconds_per_microsecond = 1000;

// the monotonic clock in microseconds, to measure what a write to the disk takes
static size_t http_receive_mpart_clock (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((size_t) now.tv_sec * http_receive_mpart_microseconds_per_second)
		+ ((size_t) now.tv_nsec / http_receive_mpart_nanoseconds_per_microsecond);

}

// the time and the bytes of a piece of a file that was written, also of one that failed in its middle:
// the write to the disk runs in the thread that receives the request (the event loop, with one)
static void http_receive_mpart_file_wrote (
	HttpCerver *http_cerver, const size_t start, const size_t wrote
) {

	CERVER_STATS_ADD (http_cerver->uploads_write_microseconds, http_receive_mpart_clock () - start);
	CERVER_STATS_ADD (http_cerver->uploads_write_bytes, wrote);

}

// write () can save less bytes than requested
// returns the bytes that were written, less than the requested ones when it failed (errno has why)
static size_t http_receive_mpart_file_write_all (
	MultiPart *multi_part, const char *at, const size_t length
) {

	const char *pending = at;
	size_t pending_length = length;
	while (pending_length > 0) {
		const ssize_t wrote = write (multi_part->fd, pending, pending_length);
		if (wrote < 0) {
			if (errno == EINTR) continue;

			break;
		}

		multi_part->total_wrote += (u64) wrote;
		pending += wrote;
		pending_length -= (size_t) wrote;
	}

	return length - pending_length;

}

// the max size of each file of a request: the one of its endpoint or of one of its groups,
// or the one of its cerver
static size_t http_receive_max_file_size (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return (endpoint && endpoint->resolved.max_file_size) ?
		endpoint->resolved.max_file_size : http_receive->http_cerver->max_file_size;

}

// the max parts of a request: the ones of its endpoint or of one of its groups, or the ones of its cerver
static unsigned int http_receive_max_multipart_parts (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return (endpoint && endpoint->resolved.max_multipart_parts) ?
		endpoint->resolved.max_multipart_parts : http_receive->http_cerver->max_multipart_parts;

}

// the methods of the application that take the parts of a request while its body arrives, NULL when cerver
// takes them: the ones of its endpoint or of one of its groups
static const CerverHttpPartHandlers *http_receive_mpart_callbacks (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	const CerverHttpPartHandlers *callbacks = endpoint ? &endpoint->resolved.part_handlers : NULL;

	return (callbacks && (callbacks->on_part || callbacks->on_data || callbacks->on_end)) ? callbacks : NULL;

}

bool http_receive_takes_multi_part (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return endpoint && (
		(endpoint->resolved.modifier == HTTP_ROUTE_MODIFIER_MULTI_PART) || http_receive_mpart_callbacks (http_receive)
	);

}

// the status of the response of a request that a method of the application rejected: the one that it returned
// when it is an error, a 400 otherwise
static CerverHttpStatus http_receive_mpart_rejection (const CerverHttpStatus status) {

	return ((status >= HTTP_STATUS_BAD_REQUEST) && (status <= HTTP_MPART_REJECTION_LAST_STATUS)) ?
		status : HTTP_STATUS_BAD_REQUEST;

}

// what a method of the application said of a part: HTTP_STATUS_NONE goes on, anything else rejects the request.
// Its status is set before its response is sent: a request that is rejected closes its connection, and its
// response says it
// returns 0 to go on, 1 to stop the parser
static int http_receive_mpart_streamed (HttpReceive *http_receive, const CerverHttpStatus status) {

	int retval = 0;

	if (status != HTTP_STATUS_NONE) {
		if (!http_receive->responded) {
			http_receive->receive_status = HTTP_RECEIVE_STATUS_REJECTED;

			(void) http_response_create_and_send (http_receive_mpart_rejection (status), NULL, 0, http_receive);

			http_receive->responded = true;
		}

		retval = 1;
	}

	return retval;

}

// a part of a request whose parts are of the application starts
static int http_receive_mpart_streamed_start (
	HttpReceive *http_receive, const MultiPart *multi_part, const CerverHttpPartHandlers *callbacks
) {

	return callbacks->on_part ?
		http_receive_mpart_streamed (http_receive, callbacks->on_part (http_receive, multi_part)) : 0;

}

// a piece of a part of a request whose parts are of the application: the bytes of a file count for the max file
// size of the request, like the ones that cerver saves
static int http_receive_mpart_streamed_data (
	HttpReceive *http_receive, MultiPart *multi_part, const CerverHttpPartHandlers *callbacks,
	const char *at, const size_t length
) {

	multi_part->n_reads += 1;

	const size_t max_file_size = http_receive_max_file_size (http_receive);
	if (
		(multi_part->type == MULTI_PART_TYPE_FILE)
		&& max_file_size && ((multi_part->total_wrote + length) > max_file_size)
	) {
		return http_receive_reject (
			http_receive, payload_too_large_error, HTTP_RECEIVE_STATUS_LIMIT
		);
	}

	multi_part->total_wrote += (u64) length;

	return callbacks->on_data ?
		http_receive_mpart_streamed (http_receive, callbacks->on_data (http_receive, multi_part, at, length)) : 0;

}

static int http_receive_mpart_streamed_end (
	HttpReceive *http_receive, const MultiPart *multi_part, const CerverHttpPartHandlers *callbacks
) {

	return callbacks->on_end ?
		http_receive_mpart_streamed (http_receive, callbacks->on_end (http_receive, multi_part)) : 0;

}

// writes a piece of a multi-part file
// returns 0 on success, 1 if the request was rejected
static int http_receive_mpart_file_write (
	HttpReceive *http_receive, MultiPart *multi_part,
	const char *at, const size_t length
) {

	multi_part->n_reads += 1;

	const size_t max_file_size = http_receive_max_file_size (http_receive);
	if (max_file_size && ((multi_part->total_wrote + length) > max_file_size)) {
		return http_receive_reject (
			http_receive, payload_too_large_error, HTTP_RECEIVE_STATUS_LIMIT
		);
	}

	const size_t start = http_receive_mpart_clock ();
	const size_t wrote = http_receive_mpart_file_write_all (multi_part, at, length);
	const int error = errno;

	http_receive_mpart_file_wrote (http_receive->http_cerver, start, wrote);

	return (wrote < length) ?
		http_receive_mpart_file_failed (http_receive, multi_part, "write", error) : 0;

}

// a part whose header value, filename or value could not grow in the arena of its request
static int http_receive_mpart_no_memory (HttpReceive *http_receive) {

	cerver_log_error ("Failed to allocate the text of a multipart part");

	return http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_REJECTED);

}

// adds bytes to a header value, the filename or the value of the part, in the arena of the request:
// the max request size limits them, and in a stream of HTTP/2 the memory that its cerver gives to the bodies of
// a connection too
static int http_receive_mpart_text_append (
	HttpReceive *http_receive, char **text, int *len, int *size,
	const char *at, const size_t length
) {

	if (http_receive_arena_is_over_buffer (http_receive, length)) {
		return http_receive_reject (
			http_receive, payload_too_large_error, HTTP_RECEIVE_STATUS_LIMIT
		);
	}

	return http_multi_part_text_append (
		http_request_get_arena (http_receive->request), text, len, size, at, length
	) ? http_receive_mpart_no_memory (http_receive) : 0;

}

// adds a piece of a multi-part value
static int http_receive_mpart_value_append (
	HttpReceive *http_receive, MultiPart *multi_part, const char *at, const size_t length
) {

	return http_receive_mpart_text_append (
		http_receive, &multi_part->value, &multi_part->value_len, &multi_part->value_size, at, length
	);

}

int http_receive_handle_mpart_part_data_begin (
	CerverHttpMultipart *parser
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	HttpRequest *request = http_receive->request;

	http_receive->n_parts += 1;
	http_receive->part_header_size = 0;

	const unsigned int max_multipart_parts = http_receive_max_multipart_parts (http_receive);
	if (max_multipart_parts && (http_receive->n_parts > max_multipart_parts)) {
		return http_receive_reject (
			http_receive, payload_too_large_error, HTTP_RECEIVE_STATUS_LIMIT
		);
	}

	// create a new multipart structure to handle new data,
	// the callbacks of the part use it without a check and the end of the request releases it from the list
	MultiPart *part = http_multi_parts_get ();
	if (!part || dlist_insert_at_end_unsafe (request->multi_parts, part)) {
		if (part) http_multi_parts_return (part);

		request->current_part = NULL;

		return http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_UPLOAD_ERROR);
	}

	request->current_part = part;

	return 0;

}

// Content-Disposition: form-data; name="mirary"; filename="M.jpg"
// Content-Type: image/jpeg
static inline MultiPartHeader http_receive_handle_mpart_header_field_handle (
	const char *header
) {

	if (!strcasecmp ("Content-Disposition", header)) return MULTI_PART_HEADER_CONTENT_DISPOSITION;
	if (!strcasecmp ("Content-Length", header)) return MULTI_PART_HEADER_CONTENT_LENGTH;
	if (!strcasecmp ("Content-Type", header)) return MULTI_PART_HEADER_CONTENT_TYPE;

	return MULTI_PART_HEADER_INVALID;		// unknown header

}

// the names and the values of all the headers of a part, also the ones that are not kept, have the limit of the ones of
// a request
// returns 0 on success, 1 if the request was rejected
static int http_receive_mpart_header_size_check (HttpReceive *http_receive, const size_t length) {

	http_receive->part_header_size += length;

	return (http_receive->part_header_size > http_receive->http_cerver->max_header_size) ?
		http_receive_reject (http_receive, header_fields_too_large_error, HTTP_RECEIVE_STATUS_LIMIT) : 0;

}

int http_receive_handle_mpart_header_field (
	CerverHttpMultipart *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *mpart = http_receive->request->current_part;

	if (http_receive_mpart_header_size_check (http_receive, length)) return 1;

	#ifdef HTTP_MPART_DEBUG
	(void) printf ("Header field original: /%.*s/\n", (int) length, at);
	#endif

	// build header in a temp location
	char *end = mpart->temp_header.value + mpart->temp_header.len;

	(void) snprintf (
		end, HTTP_HEADER_VALUE_SIZE - mpart->temp_header.len,
		"%.*s", (int) length, at
	);

	mpart->temp_header.len = (int) strlen (mpart->temp_header.value);

	#ifdef HTTP_MPART_DEBUG
	(void) printf ("Header field build: /%s/\n", mpart->temp_header.value);
	#endif

	mpart->next_header = http_receive_handle_mpart_header_field_handle (
		mpart->temp_header.value
	);

	return 0;

}

int http_receive_handle_mpart_header_value (
	CerverHttpMultipart *parser, const char *at, size_t length
) {

	#ifdef HTTP_MPART_DEBUG
	(void) printf ("Header value: %.*s\n", (int) length, at);
	#endif

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *multi_part = http_receive->request->current_part;

	int retval = http_receive_mpart_header_size_check (http_receive, length);

	if (!retval && (multi_part->next_header != MULTI_PART_HEADER_INVALID)) {
		MultiPartHeaderValue *header = &multi_part->headers[multi_part->next_header];

		retval = http_receive_mpart_text_append (
			http_receive, &header->value, &header->len, &header->size, at, length
		);
	}

	// reset temp header after the actual value has been handled
	http_header_reset (&multi_part->temp_header);

	return retval;

}

// the data of the part is ignored
static int http_receive_mpart_discard (MultiPart *multi_part) {

	multi_part->discard = true;

	return 0;

}

// a name that is empty after it was sanitized, or that refers to a directory,
// is replaced, so the file is always saved inside the uploads path
static int http_receive_mpart_filename_fallback (HttpReceive *http_receive, MultiPart *multi_part) {

	const char *filename = multi_part->filename;

	int retval = 0;

	if (!filename[0] || !strcmp (filename, ".") || !strcmp (filename, "..")) {
		multi_part->filename_len = 0;

		retval = http_receive_mpart_text_append (
			http_receive, &multi_part->filename, &multi_part->filename_len, &multi_part->filename_size,
			HTTP_MULTI_PART_DEFAULT_FILENAME, strlen (HTTP_MULTI_PART_DEFAULT_FILENAME)
		);
	}

	return retval;

}

// the filename of the part is the original one, in the arena of the request, sanitized: it is kept whole,
// only the path where its file is saved has a limit (HTTP_MULTI_PART_SAVED_FILENAME_SIZE)
static int http_receive_mpart_filename_set (
	HttpReceive *http_receive, MultiPart *multi_part, const String *original_filename
) {

	if (http_receive_mpart_text_append (
		http_receive, &multi_part->filename, &multi_part->filename_len, &multi_part->filename_size,
		original_filename->str, original_filename->len
	)) {
		return 1;
	}

	files_sanitize_filename (multi_part->filename);
	multi_part->filename_len = (int) strlen (multi_part->filename);

	if (http_receive_mpart_filename_fallback (http_receive, multi_part)) return 1;

	multi_part->filename_len = (int) strlen (multi_part->filename);

	return 0;

}

// the name of the saved file: the one of the uploads filename generator,
// or the sanitized one of the part if there is no generator or it did not set one
static const char *http_receive_mpart_saved_name (
	HttpReceive *http_receive, MultiPart *multi_part
) {

	const char *name = multi_part->filename;

	const CerverHttpHandler filename_generator = http_receive_uploads_filename_generator (http_receive);

	if (filename_generator) {
		multi_part->generated_filename_len = 0;
		multi_part->generated_filename[0] = '\0';

		// a thread that only parses the body does not have the request in its log
		LogContext context;
		cerver_log_context_start (&context, http_receive->request->id, http_receive->request->trace_id);
		filename_generator (http_receive);
		cerver_log_context_end (&context);

		if (multi_part->generated_filename_len > 0) {
			name = multi_part->generated_filename;
		}

		else {
			cerver_log_warning (
				"The uploads filename generator did not set a name, using %s",
				multi_part->filename
			);
		}
	}

	return name;

}

// the name of a saved file that fits in what the file system takes: a longer one is cut from its end, and it keeps its
// extension only when it is short. The sanitized names are ASCII, so a cut never splits a character
static void http_receive_mpart_disk_name (char *disk_name, const char *name) {

	const int name_length = (int) strlen (name);

	const char *dot = strrchr (name, '.');
	const int extension_length = dot ? (int) (name_length - (dot - name)) : 0;

	const bool fits = (name_length <= HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE);
	const int kept_extension = (
		!fits && (extension_length <= HTTP_MULTI_PART_SAVED_EXTENSION_MAX_SIZE)
	) ? extension_length : 0;

	const int kept_name = fits ? name_length : (HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE - kept_extension);

	(void) snprintf (
		disk_name, HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE + 1,
		"%.*s%.*s", kept_name, name, kept_extension, kept_extension ? dot : ""
	);

}

// the request has a directory for its files: the one of its endpoint, of its groups or of its cerver
static bool http_receive_mpart_saves_files (const HttpReceive *http_receive) {

	size_t uploads_path_len = 0;
	(void) http_receive_uploads_path (http_receive, &uploads_path_len);

	return uploads_path_len > 0;

}

// sets the path where the part is saved, inside the uploads path and the request's directory
// returns 0 on success, 1 if the path does not fit
static int http_receive_mpart_saved_filename (
	HttpReceive *http_receive, MultiPart *multi_part
) {

	const HttpRequest *request = http_receive->request;

	size_t uploads_path_len = 0;
	const char *uploads_path = http_receive_uploads_path (http_receive, &uploads_path_len);

	const char *name = http_receive_mpart_saved_name (http_receive, multi_part);

	// the directories of a generated name stay, only its last component is cut
	const char *slash = strrchr (name, '/');
	const char *component = slash ? (slash + 1) : name;
	const int directories_length = (int) (component - name);

	char disk_name[HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE + 1] = { 0 };
	http_receive_mpart_disk_name (disk_name, component);

	const int written = (request->dirname_len > 0) ?
		snprintf (
			multi_part->saved_filename, HTTP_MULTI_PART_SAVED_FILENAME_SIZE,
			"%s/%s/%.*s%s", uploads_path, request->dirname, directories_length, name, disk_name
		) :
		snprintf (
			multi_part->saved_filename, HTTP_MULTI_PART_SAVED_FILENAME_SIZE,
			"%s/%.*s%s", uploads_path, directories_length, name, disk_name
		);

	const bool fits = (written > 0) && (written < HTTP_MULTI_PART_SAVED_FILENAME_SIZE);

	multi_part->saved_filename_len = fits ? written : 0;

	return fits ? 0 : 1;

}

int http_receive_handle_mpart_headers_completed (CerverHttpMultipart *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *multi_part = (http_receive)->request->current_part;

	const CerverHttpPartHandlers *callbacks = http_receive_mpart_callbacks (http_receive);

	#ifdef HTTP_MPART_DEBUG
	http_multi_part_headers_print (multi_part);
	#endif

	if (multi_part->headers[MULTI_PART_HEADER_CONTENT_DISPOSITION].len > 0) {
		if (c_string_starts_with (
			multi_part->headers[MULTI_PART_HEADER_CONTENT_DISPOSITION].value,
			multi_part_form_data
		)) {
			char *end = (char *) multi_part->headers[MULTI_PART_HEADER_CONTENT_DISPOSITION].value;
			// end += strlen ("form-data;");
			end += multi_part_form_data_len;

			// the part already has an empty list from http_multi_part_new ()
			dlist_delete (multi_part->params);
			bool refused = false;
			multi_part->params = http_mpart_attributes_parse (end, &refused);
			if (!multi_part->params) {
				// a header with more params than one can have is of a bad request
				return refused ?
					http_receive_reject (http_receive, bad_request_error, HTTP_RECEIVE_STATUS_REJECTED) :
					http_receive_mpart_no_memory (http_receive);
			}

			multi_part->name = key_value_pairs_get_value (multi_part->params, "name");
			const String *original_filename = key_value_pairs_get_value (
				multi_part->params, "filename"
			);

			multi_part->original_filename = original_filename;

			if (original_filename) {
				multi_part->type = MULTI_PART_TYPE_FILE;

				// a file input without a file, there is nothing to save
				if (!original_filename->len) return http_receive_mpart_discard (multi_part);

				// stats
				http_receive->file_stats->n_uploaded_files += 1;

				if (http_receive_mpart_filename_set (http_receive, multi_part, original_filename)) return 1;

				http_receive->request->n_files += 1;

				// the parts of the request are of the application: its file is not saved
				if (callbacks) return http_receive_mpart_streamed_start (http_receive, multi_part, callbacks);

				if (http_receive_mpart_saves_files (http_receive)) {
					if (http_receive_mpart_saved_filename (http_receive, multi_part)) {
						return http_receive_mpart_file_failed (
							http_receive, multi_part, "name", ENAMETOOLONG
						);
					}

					if (http_receive_mpart_file_open (http_receive, multi_part)) {
						return 1;
					}

					http_receive->stage = HTTP_STAGE_UPLOAD;
				}

				else {
					cerver_log_error ("Can't save multipart file - no uploads path!");
				}
			}

			else {
				multi_part->type = MULTI_PART_TYPE_VALUE;

				http_receive->request->n_values += 1;

				if (callbacks) return http_receive_mpart_streamed_start (http_receive, multi_part, callbacks);
			}
		}

		#ifdef HTTP_MPART_DEBUG
		else {
			cerver_log_error ("c_string_starts_with");
		}
		#endif
	}

	#ifdef HTTP_MPART_DEBUG
	else {
		cerver_log_error ("multi_part->headers[MULTI_PART_HEADER_CONTENT_DISPOSITION].len > 0");
	}
	#endif

	return 0;

}

int http_receive_handle_mpart_data (
	CerverHttpMultipart *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *multi_part = http_receive->request->current_part;

	if (multi_part->discard) return 0;

	const CerverHttpPartHandlers *callbacks = http_receive_mpart_callbacks (http_receive);
	if (callbacks) return http_receive_mpart_streamed_data (http_receive, multi_part, callbacks, at, length);

	if (multi_part->fd != -1) return http_receive_mpart_file_write (http_receive, multi_part, at, length);

	// a file that is not saved, because its request has no uploads path, is not kept as a value
	return (multi_part->type == MULTI_PART_TYPE_FILE) ?
		0 : http_receive_mpart_value_append (http_receive, multi_part, at, length);

}

// the size of a file that is complete counts for the stats of the sizes of its request: only the parts that
// were counted as files. A value is not one (its bytes would be the smallest file of every form with a value,
// and the ones that a part handler takes would add to the sizes), and neither is a file input without a file
static void http_receive_mpart_file_counted (
	HttpReceive *http_receive, const MultiPart *multi_part
) {

	HttpRouteFileStats *file_stats = http_receive->file_stats;

	if ((multi_part->type == MULTI_PART_TYPE_FILE) && !multi_part->discard) {
		if (multi_part->total_wrote < file_stats->min_file_size) file_stats->min_file_size = multi_part->total_wrote;

		if (multi_part->total_wrote > file_stats->max_file_size) file_stats->max_file_size = multi_part->total_wrote;

		file_stats->sum_file_size += multi_part->total_wrote;
	}

}

int http_receive_handle_mpart_data_end (CerverHttpMultipart *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *multi_part = ((HttpReceive *) parser->data)->request->current_part;

	if (multi_part->fd != -1) {
		(void) close (multi_part->fd);
		multi_part->fd = -1;

		// the file is complete, the rest of the body follows
		http_receive->stage = HTTP_STAGE_BODY;
	}

	http_receive_mpart_file_counted (http_receive, multi_part);

	const CerverHttpPartHandlers *callbacks = http_receive_mpart_callbacks (http_receive);

	return (callbacks && !multi_part->discard) ?
		http_receive_mpart_streamed_end (http_receive, multi_part, callbacks) : 0;

}

int http_receive_handle_mpart_body (
	HttpReceive *http_receive, const char *at, size_t length
) {

	if (http_receive_check_body_size (http_receive, length)) return HTTP_RECEIVE_PARSER_STOP;

	// the directory of its uploads is created here, in the thread that parses the body, not in its event loop
	const int prepared = http_receive_uploads_directory_prepare (http_receive);
	if (prepared) return http_receive_parser_result (prepared);

	const size_t parsed = cerver_http_multipart_execute (
		http_receive->mpart_parser, at, length
	);

	// a callback rejected the request, or the multi-part body is not valid
	return http_receive_parser_result (
		(parsed != length) ?
			http_receive_reject (http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR) : 0
	);

}

#pragma endregion
