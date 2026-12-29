#include <ctype.h>
#include <errno.h>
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
#include "cerver/http/json/json.h"
#include "cerver/http/jwt/alg.h"
#include "cerver/http/jwt/jwt.h"
#include "cerver/http/jwt/key.h"
#include "cerver/http/parser/api.h"
#include "cerver/http/parser/helpers.h"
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
#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

// the first bytes that a text of a part reserves, they grow by this factor while they do not fit
#define MULTI_PART_TEXT_FIRST_SIZE				64
#define MULTI_PART_TEXT_GROWTH					2

static Pool *multi_parts_pool = NULL;

static const char *multi_part_header_value = { "multipart/form-data" };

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
			HTTP_CERVER_MULTI_PARTS_POOL_INIT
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

	return http_content_type_has_mime (content, multi_part_header_value);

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

// a quoted-string value (RFC 7578, RFC 2183): it ends at the quote that is not escaped,
// its escapes are removed in place, and a ';' or a '=' inside it does not separate the params
// returns where the parse continues, the start of the next param
static char *http_mpart_attribute_quoted (char *start, char **value) {

	char *read = start + 1;
	char *write = read;
	*value = write;

	while (*read && (*read != '"')) {
		if ((*read == '\\') && read[1]) read++;
		*write++ = *read++;
	}

	if (*read == '"') read++;
	*write = '\0';

	// what follows the closing quote until the next param is ignored
	read += strcspn (read, ";");

	return (*read == ';') ? (read + 1) : read;

}

// a token value, until the next ';'
// returns where the parse continues, the start of the next param
static char *http_mpart_attribute_token (char *start, char **value) {

	char *end = start + strcspn (start, ";");
	const bool separator = (*end == ';');
	*end = '\0';

	*value = c_string_trim (start);

	return separator ? (end + 1) : end;

}

// parses the param that starts at the cursor
// returns where the next one starts, NULL if the param could not be allocated or the header has too many of them
static char *http_mpart_attribute_parse (DoubleList *attributes, char *cursor, bool *refused) {

	char *name = cursor;
	cursor += strcspn (cursor, "=;");

	// an attribute without a value ("form-data; name") is ignored
	if (*cursor != '=') return (*cursor == ';') ? (cursor + 1) : cursor;

	// nothing is created for the param that the header can not have
	if (dlist_size (attributes) >= HTTP_MULTI_PART_PARAMS_MAX) {
		*refused = true;

		return NULL;
	}

	*cursor = '\0';
	cursor += 1;
	cursor += strspn (cursor, " \t");

	char *value = NULL;
	cursor = (*cursor == '"') ?
		http_mpart_attribute_quoted (cursor, &value) :
		http_mpart_attribute_token (cursor, &value);

	return http_mpart_attribute_add (attributes, c_string_trim (name), value) ? NULL : cursor;

}

// the attributes of a copy of the header, that is changed
// returns 0 on success, 1 if one of the attributes could not be allocated or they are too many
static u8 http_mpart_attributes_parse_copy (DoubleList *attributes, char *header_str, bool *refused) {

	char *cursor = header_str + strspn (header_str, " \t;");

	while (*cursor) {
		cursor = http_mpart_attribute_parse (attributes, cursor, refused);
		if (!cursor) return 1;

		cursor += strspn (cursor, " \t;");
	}

	return 0;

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

unsigned int http_mpart_get_boundary (
	char *boundary,
	const char *content_type, const unsigned int content_type_len
) {

	unsigned int retval = 1;

	// the params start after the first separator
	const size_t type_len = strcspn (content_type, ";");
	if (content_type_len > type_len) {
		bool refused = false;
		DoubleList *attributes = http_mpart_attributes_parse (content_type + type_len, &refused);
		if (attributes) {
			// key_value_pairs_print (attributes);

			const String *original_boundary = http_query_pairs_get_value (attributes, "boundary");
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
		"Failed to %s %s to save multipart file - errno %d (%s) - wrote %lu",
		operation, multi_part->saved_filename, error,
		strerror_r (error, error_description, sizeof (error_description)),
		(unsigned long) multi_part->saved_size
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

// a file can have more than 4 GB, its first counter stops in its max
static void http_receive_mpart_file_saved (MultiPart *multi_part, const size_t wrote) {

	multi_part->saved_size += wrote;
	multi_part->total_wrote = (multi_part->saved_size < UINT32_MAX) ? (u32) multi_part->saved_size : UINT32_MAX;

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

		http_receive_mpart_file_saved (multi_part, (size_t) wrote);
		pending += wrote;
		pending_length -= (size_t) wrote;
	}

	return length - pending_length;

}

// writes a piece of a multi-part file
// returns 0 on success, 1 if the request was rejected
static int http_receive_mpart_file_write (
	HttpReceive *http_receive, MultiPart *multi_part,
	const char *at, const size_t length
) {

	multi_part->n_reads += 1;

	const size_t max_file_size = http_receive->http_cerver->max_file_size;
	if (max_file_size && ((multi_part->saved_size + length) > max_file_size)) {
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

// the bytes to reserve for a text that needs at least needed bytes,
// never more than an int can count
static size_t http_mpart_text_size (const MultiPartText *text, const size_t needed) {

	size_t size = text->size ? (size_t) text->size : MULTI_PART_TEXT_FIRST_SIZE;
	while (size < needed) size *= MULTI_PART_TEXT_GROWTH;

	return (size > INT_MAX) ? needed : size;

}

// adds bytes to a text of a part, the text moves to a bigger piece of the arena when they do not fit
// returns 0 on success, 1 without memory or if the text does not fit in an int
static u8 http_mpart_text_append (
	Arena *arena, MultiPartText *text, const char *at, const size_t length
) {

	const size_t needed = (size_t) text->len + length + 1;
	if (needed > INT_MAX) return 1;

	if (needed > (size_t) text->size) {
		const size_t size = http_mpart_text_size (text, needed);

		char *value = (char *) arena_alloc (arena, size);
		if (!value) return 1;

		if (text->len) (void) memcpy (value, text->value, (size_t) text->len);

		text->value = value;
		text->size = (int) size;
	}

	(void) memcpy (text->value + text->len, at, length);
	text->len += (int) length;
	text->value[text->len] = '\0';

	return 0;

}

// a text of a part without memory to grow fails the request
static int http_receive_mpart_text_failed (HttpReceive *http_receive) {

	return http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_UPLOAD_ERROR);

}

// adds a piece of a multi-part value, it grows in the arena of the request
static int http_receive_mpart_value_append (
	HttpReceive *http_receive, MultiPart *multi_part, const char *at, const size_t length
) {

	return http_mpart_text_append (
		http_request_get_arena (http_receive->request), &multi_part->value, at, length
	) ? http_receive_mpart_text_failed (http_receive) : 0;

}

int http_receive_handle_mpart_part_data_begin (
	multipart_parser *parser
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	HttpRequest *request = http_receive->request;

	http_receive->n_parts += 1;
	http_receive->part_header_size = 0;

	const unsigned int max_multipart_parts = http_receive->http_cerver->max_multipart_parts;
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

// checks the size of the headers of the part, with the limit of the headers of a request:
// the names and the values of all of them count, also the ones that are not kept
// returns 0 on success, 1 if the request was rejected
static int http_receive_check_mpart_header_size (
	HttpReceive *http_receive, const size_t length
) {

	http_receive->part_header_size += length;

	const size_t max_header_size = http_receive->http_cerver->max_header_size;

	return (max_header_size && (http_receive->part_header_size > max_header_size)) ?
		http_receive_reject (
			http_receive, header_fields_too_large_error, HTTP_RECEIVE_STATUS_LIMIT
		) : 0;

}

int http_receive_handle_mpart_header_field (
	multipart_parser *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *mpart = http_receive->request->current_part;

	if (http_receive_check_mpart_header_size (http_receive, length)) return 1;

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
	multipart_parser *parser, const char *at, size_t length
) {

	#ifdef HTTP_MPART_DEBUG
	(void) printf ("Header value: %.*s\n", (int) length, at);
	#endif

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *multi_part = http_receive->request->current_part;

	if (http_receive_check_mpart_header_size (http_receive, length)) return 1;

	// reset temp header after the actual value has been handled
	http_header_reset (&multi_part->temp_header);

	return (
		(multi_part->next_header != MULTI_PART_HEADER_INVALID)
		&& http_mpart_text_append (
			http_request_get_arena (http_receive->request),
			&multi_part->headers[multi_part->next_header], at, length
		)
	) ? http_receive_mpart_text_failed (http_receive) : 0;

}

// the data of the part is ignored
static int http_receive_mpart_discard (MultiPart *multi_part) {

	multi_part->discard = true;

	return 0;

}

// a name that is empty after it was sanitized, or that refers to a directory,
// is replaced, so the file is always saved inside the uploads path
// returns 0 on success, 1 without memory for the default name
static u8 http_receive_mpart_filename_fallback (Arena *arena, MultiPart *multi_part) {

	const char *filename = multi_part->filename.value;

	u8 retval = 0;
	if (!filename[0] || !strcmp (filename, ".") || !strcmp (filename, "..")) {
		multi_part->filename.len = 0;
		retval = http_mpart_text_append (
			arena, &multi_part->filename,
			HTTP_MULTI_PART_DEFAULT_FILENAME, strlen (HTTP_MULTI_PART_DEFAULT_FILENAME)
		);
	}

	return retval;

}

// the bytes that files_sanitize_filename () keeps: the letters and the numbers of ASCII, '-', '_' and '.'
static bool http_mpart_filename_byte_is_clean (const char byte) {

	return ((byte >= 'a') && (byte <= 'z'))
		|| ((byte >= 'A') && (byte <= 'Z'))
		|| ((byte >= '0') && (byte <= '9'))
		|| (byte == '-') || (byte == '_') || (byte == '.');

}

// removes in one pass the bytes that files_sanitize_filename () removes, until the first '\0' like it
static void http_mpart_filename_clean (MultiPartText *text) {

	int kept = 0;
	for (int idx = 0; (idx < text->len) && text->value[idx]; idx++) {
		if (http_mpart_filename_byte_is_clean (text->value[idx])) {
			text->value[kept] = text->value[idx];
			kept += 1;
		}
	}

	text->value[kept] = '\0';
	text->len = kept;

}

// the sanitized filename of the part: a copy of the original one in the arena of the request,
// without the bytes that files_sanitize_filename () removes
// returns 0 on success, 1 without memory
static u8 http_receive_mpart_filename_sanitize (
	Arena *arena, MultiPart *multi_part, const String *original_filename
) {

	if (http_mpart_text_append (
		arena, &multi_part->filename, original_filename->str, original_filename->len
	)) return 1;

	http_mpart_filename_clean (&multi_part->filename);

	return http_receive_mpart_filename_fallback (arena, multi_part);

}

// the name of a saved file that fits in HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE,
// a longer one is cut from its end and keeps its extension only if it is short:
// the sanitized names are ASCII, so a cut never splits a character
static void http_receive_mpart_disk_name (char *disk_name, const char *name) {

	const int name_len = (int) strlen (name);

	const char *dot = strrchr (name, '.');
	const int extension_len = dot ? (int) (name_len - (dot - name)) : 0;

	const bool fits = (name_len <= HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE);
	const int kept_extension = (
		!fits && (extension_len <= HTTP_MULTI_PART_SAVED_EXTENSION_MAX_SIZE)
	) ? extension_len : 0;

	const int kept_name = fits ? name_len : (HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE - kept_extension);

	(void) snprintf (
		disk_name, HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE + 1,
		"%.*s%.*s", kept_name, name, kept_extension, kept_extension ? dot : ""
	);

}

// the name of the saved file: the one of the uploads filename generator,
// or the sanitized one of the part if there is no generator or it did not set one
static const char *http_receive_mpart_saved_name (
	HttpReceive *http_receive, MultiPart *multi_part
) {

	const char *name = multi_part->filename.value;

	if (http_receive->http_cerver->uploads_filename_generator) {
		multi_part->generated_filename_len = 0;
		multi_part->generated_filename[0] = '\0';

		http_receive->http_cerver->uploads_filename_generator (
			http_receive, http_receive->request
		);

		if (multi_part->generated_filename_len > 0) {
			name = multi_part->generated_filename;
		}

		else {
			cerver_log_warning (
				"The uploads filename generator did not set a name, using %s",
				multi_part->filename.value
			);
		}
	}

	return name;

}

// sets the path where the part is saved, inside the uploads path and the request's directory
// returns 0 on success, 1 if the path does not fit
static int http_receive_mpart_saved_filename (
	HttpReceive *http_receive, MultiPart *multi_part
) {

	const HttpCerver *http_cerver = http_receive->http_cerver;
	const HttpRequest *request = http_receive->request;

	const char *name = http_receive_mpart_saved_name (http_receive, multi_part);

	// the directories of a generated name stay, only the last component, the final name, is shortened
	const char *slash = strrchr (name, '/');
	const char *component = slash ? (slash + 1) : name;
	const int directories_len = (int) (component - name);

	char disk_name[HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE + 1] = { 0 };
	http_receive_mpart_disk_name (disk_name, component);

	const int written = (request->dirname_len > 0) ?
		snprintf (
			multi_part->saved_filename, HTTP_MULTI_PART_SAVED_FILENAME_SIZE,
			"%s/%s/%.*s%s", http_cerver->uploads_path, request->dirname, directories_len, name, disk_name
		) :
		snprintf (
			multi_part->saved_filename, HTTP_MULTI_PART_SAVED_FILENAME_SIZE,
			"%s/%.*s%s", http_cerver->uploads_path, directories_len, name, disk_name
		);

	const bool fits = (written > 0) && (written < HTTP_MULTI_PART_SAVED_FILENAME_SIZE);

	multi_part->saved_filename_len = fits ? written : 0;

	return fits ? 0 : 1;

}

int http_receive_handle_mpart_headers_completed (multipart_parser *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *multi_part = (http_receive)->request->current_part;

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
					http_receive_mpart_text_failed (http_receive);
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

				if (http_receive_mpart_filename_sanitize (
					http_request_get_arena (http_receive->request), multi_part, original_filename
				)) return http_receive_mpart_text_failed (http_receive);

				http_receive->request->n_files += 1;

				if (http_receive->http_cerver->uploads_path_len > 0) {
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
	multipart_parser *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *multi_part = http_receive->request->current_part;

	if (multi_part->discard) return 0;

	if (multi_part->fd != -1) return http_receive_mpart_file_write (http_receive, multi_part, at, length);

	// a file that is not saved (there is no uploads path) is not kept as a value
	return (multi_part->type == MULTI_PART_TYPE_VALUE) ?
		http_receive_mpart_value_append (http_receive, multi_part, at, length) : 0;

}

// the size of a file that is complete counts for the stats of the sizes of its request: only the parts that
// were counted as files. A value is not one (its bytes would be the smallest file of every form with a value),
// and neither is a file input without a file
static void http_receive_mpart_file_counted (
	HttpReceive *http_receive, const MultiPart *multi_part
) {

	HttpRouteFileStats *file_stats = http_receive->file_stats;

	if ((multi_part->type == MULTI_PART_TYPE_FILE) && !multi_part->discard) {
		if (multi_part->saved_size < file_stats->min_file_size) file_stats->min_file_size = multi_part->saved_size;

		if (multi_part->saved_size > file_stats->max_file_size) file_stats->max_file_size = multi_part->saved_size;

		file_stats->sum_file_size += multi_part->saved_size;
	}

}

int http_receive_handle_mpart_data_end (multipart_parser *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;
	MultiPart *multi_part = ((HttpReceive *) parser->data)->request->current_part;

	if (multi_part->fd != -1) {
		(void) close (multi_part->fd);
		multi_part->fd = -1;

		// the file is complete, the rest of the body follows
		http_receive->stage = HTTP_STAGE_BODY;
	}

	http_receive_mpart_file_counted (http_receive, multi_part);

	return 0;

}

int http_receive_handle_mpart_body (
	llhttp_t *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	if (http_receive_check_body_size (http_receive, length)) return HTTP_RECEIVE_PARSER_STOP;

	return http_receive_parser_result (http_receive_parts_execute (http_receive, at, length));

}

int http_receive_parts_execute (
	HttpReceive *http_receive, const char *at, const size_t length
) {

	const size_t parsed = multipart_parser_execute (
		http_receive->mpart_parser, at, length
	);

	// a callback rejected the request, or the multi-part body is not valid
	return (parsed != length) ?
		http_receive_reject (http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR) : 0;

}

// a multi-part body without its last boundary is not complete: its last part can be cut
int http_receive_parts_end (HttpReceive *http_receive) {

	return (http_receive->mpart_parser && !multipart_parser_is_complete (http_receive->mpart_parser)) ?
		http_receive_reject (http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR) : 0;

}

#pragma endregion
