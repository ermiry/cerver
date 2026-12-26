#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>

#include "cerver/files/files.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pairs.h"
#include "cerver/http/headers/header.h"
#include "cerver/http/requests/multipart.h"

static const char *const multi_part_empty_text = { "" };

#pragma region parts

// the bytes of a text of a part, empty while it has none
static const char *http_multi_part_text (const MultiPartText *text) {

	return text->value ? text->value : multi_part_empty_text;

}

void *http_multi_part_new (void) {

	MultiPart *multi_part = (MultiPart *) malloc (sizeof (MultiPart));
	if (multi_part) {
		multi_part->type = MULTI_PART_TYPE_NONE;

		multi_part->next_header = MULTI_PART_HEADER_INVALID;

		(void) memset (
			multi_part->headers, 0, sizeof (MultiPartText) * MULTI_PART_HEADERS_SIZE
		);

		(void) memset (&multi_part->temp_header, 0, sizeof (HttpHeader));

		multi_part->params = dlist_init (key_value_pair_delete, NULL);

		multi_part->name = NULL;
		multi_part->original_filename = NULL;

		(void) memset (&multi_part->filename, 0, sizeof (MultiPartText));

		multi_part->generated_filename_len = 0;
		(void) memset (multi_part->generated_filename, 0, HTTP_MULTI_PART_GENERATED_FILENAME_SIZE);

		multi_part->fd = -1;
		multi_part->discard = false;
		multi_part->n_reads = 0;
		multi_part->total_wrote = 0;

		multi_part->saved_filename_len = 0;
		(void) memset (multi_part->saved_filename, 0, HTTP_MULTI_PART_SAVED_FILENAME_SIZE);

		multi_part->moved_file = false;

		(void) memset (&multi_part->value, 0, sizeof (MultiPartText));

		multi_part->error = 0;

		multi_part->saved_size = 0;
	}

	return multi_part;

}

void http_multi_part_delete (void *multi_part_ptr) {

	if (multi_part_ptr) {
		MultiPart *multi_part = (MultiPart *) multi_part_ptr;

		dlist_delete (multi_part->params);

		free (multi_part_ptr);
	}

}

void http_multi_part_reset (MultiPart *multi_part) {

	if (multi_part) {
		multi_part->type = MULTI_PART_TYPE_NONE;

		multi_part->next_header = MULTI_PART_HEADER_INVALID;

		(void) memset (
			multi_part->headers, 0, sizeof (MultiPartText) * MULTI_PART_HEADERS_SIZE
		);

		(void) memset (&multi_part->temp_header, 0, sizeof (HttpHeader));

		dlist_reset (multi_part->params);

		multi_part->name = NULL;
		multi_part->original_filename = NULL;

		// the filename lived in the arena of the request that ended
		(void) memset (&multi_part->filename, 0, sizeof (MultiPartText));

		multi_part->generated_filename_len = 0;
		(void) memset (multi_part->generated_filename, 0, HTTP_MULTI_PART_GENERATED_FILENAME_SIZE);

		// a request that was rejected while receiving a file leaves it open
		if (multi_part->fd != -1) (void) close (multi_part->fd);

		multi_part->fd = -1;
		multi_part->discard = false;
		multi_part->n_reads = 0;
		multi_part->total_wrote = 0;

		multi_part->saved_filename_len = 0;
		(void) memset (multi_part->saved_filename, 0, HTTP_MULTI_PART_SAVED_FILENAME_SIZE);

		multi_part->moved_file = false;

		// the value lived in the arena of the request that ended
		(void) memset (&multi_part->value, 0, sizeof (MultiPartText));

		multi_part->error = 0;

		multi_part->saved_size = 0;
	}

}

static bool http_multi_part_name_is_not_empty (const MultiPart *multi_part) {

	bool result = false;

	if (multi_part->name) {
		if (multi_part->name->str && strlen (multi_part->name->str)) {
			result = true;
		}
	}

	return result;

}

bool http_multi_part_is_not_empty (const MultiPart *multi_part) {

	bool result = false;

	switch (multi_part->type) {
		case MULTI_PART_TYPE_FILE: {
			result |= http_multi_part_name_is_not_empty (multi_part);

			result |= (multi_part->filename.len && strlen (multi_part->filename.value));

			result |= (multi_part->saved_filename_len && strlen (multi_part->saved_filename));
		} break;

		case MULTI_PART_TYPE_VALUE: {
			result |= http_multi_part_name_is_not_empty (multi_part);

			result |= (multi_part->value.len && strlen (multi_part->value.value));
		} break;

		default: break;
	}

	return result;

}

MultiPartType http_multi_part_get_type (
	const MultiPart *multi_part
) {

	return multi_part->type;

}

bool http_multi_part_is_file (
	const MultiPart *multi_part
) {

	return (multi_part->type == MULTI_PART_TYPE_FILE);

}

bool http_multi_part_is_value (
	const MultiPart *multi_part
) {

	return (multi_part->type == MULTI_PART_TYPE_VALUE);

}

const String *http_multi_part_get_name (
	const MultiPart *multi_part
) {

	return multi_part->name;

}

const char *http_multi_part_get_original_filename (
	const MultiPart *multi_part
) {

	return (multi_part->original_filename && multi_part->original_filename->str) ?
		multi_part->original_filename->str : multi_part_empty_text;

}

int http_multi_part_get_original_filename_len (
	const MultiPart *multi_part
) {

	return multi_part->original_filename ? (int) multi_part->original_filename->len : 0;

}

const char *http_multi_part_get_filename (
	const MultiPart *multi_part
) {

	return http_multi_part_text (&multi_part->filename);

}

int http_multi_part_get_filename_len (
	const MultiPart *multi_part
) {

	return multi_part->filename.len;

}

const char *http_multi_part_get_generated_filename (
	const MultiPart *multi_part
) {

	return multi_part->generated_filename;

}

int http_multi_part_get_generated_filename_len (
	const MultiPart *multi_part
) {

	return multi_part->generated_filename_len;

}

// a filename that does not fit is truncated, its length is the one that was kept,
// and a format that fails leaves it empty
void http_multi_part_set_generated_filename (
	const MultiPart *multi_part, const char *format, ...
) {

	if (multi_part && format) {
		va_list args;
		va_start (args, format);

		MultiPart *mpart = (MultiPart *) multi_part;

		if (vsnprintf (
			mpart->generated_filename,
			HTTP_MULTI_PART_GENERATED_FILENAME_SIZE - 1,
			format, args
		) < 0) {
			mpart->generated_filename[0] = '\0';
		}

		mpart->generated_filename_len = (int) strlen (mpart->generated_filename);

		va_end (args);
	}

}

u32 http_multi_part_get_n_reads (
	const MultiPart *multi_part
) {

	return multi_part->n_reads;

}

u32 http_multi_part_get_total_wrote (
	const MultiPart *multi_part
) {

	return multi_part->total_wrote;

}

u64 http_multi_part_get_saved_size (
	const MultiPart *multi_part
) {

	return multi_part->saved_size;

}

int http_multi_part_get_error (
	const MultiPart *multi_part
) {

	return multi_part->error;

}

const char *http_multi_part_get_saved_filename (
	const MultiPart *multi_part
) {

	return multi_part->saved_filename;

}

int http_multi_part_get_saved_filename_len (
	const MultiPart *multi_part
) {

	return multi_part->saved_filename_len;

}

bool http_multi_part_get_moved_file (
	const MultiPart *multi_part
) {

	return multi_part->moved_file;

}

const char *http_multi_part_get_value (
	const MultiPart *multi_part
) {

	return http_multi_part_text (&multi_part->value);

}

int http_multi_part_get_value_len (
	const MultiPart *multi_part
) {

	return multi_part->value.len;

}

// a file that was moved is not in its path anymore, another one can have it
// returns 0 on success, 1 on error
static unsigned int http_multi_part_move_file_actual (MultiPart *mpart, const char *destination_path) {

	unsigned int retval = 1;

	if (!mpart->moved_file && !file_move_to (mpart->saved_filename, destination_path)) {
		mpart->moved_file = true;

		retval = 0;
	}

	return retval;

}

// moves multi-part's saved file to the destination path
// returns 0 on success, 1 on error
unsigned int http_multi_part_move_file (
	MultiPart *mpart, const char *destination_path
) {

	unsigned int retval = 1;

	if (mpart && destination_path) retval = http_multi_part_move_file_actual (mpart, destination_path);

	return retval;

}

// works like http_multi_part_move_file ()
// but with the ability to generate dest on the fly
unsigned int http_multi_part_move_file_generate_destination (
	MultiPart *mpart, const char *format, ...
) {

	unsigned int retval = 1;

	if (mpart && format) {
		va_list args;
		va_start (args, format);

		char destination[HTTP_MULTI_PART_GENERATED_DESTINATION_SIZE] = { 0 };
		(void) vsnprintf (
			destination,
			HTTP_MULTI_PART_GENERATED_DESTINATION_SIZE - 1,
			format, args
		);

		retval = http_multi_part_move_file_actual (mpart, destination);

		va_end (args);
	}

	return retval;

}

void http_multi_part_headers_print (const MultiPart *mpart) {

	if (mpart) {
		const char *null = "NULL";
		const MultiPartText *header = NULL;
		for (u8 i = 0; i < MULTI_PART_HEADERS_SIZE; i++) {
			header = &mpart->headers[i];

			switch (i) {
				case MULTI_PART_HEADER_CONTENT_DISPOSITION:
					cerver_log_msg ("Content-Disposition: %s", (header->len > 0) ? header->value : null);
					break;
				case MULTI_PART_HEADER_CONTENT_LENGTH:
					cerver_log_msg ("Content-Length: %s", (header->len > 0) ? header->value : null);
					break;
				case MULTI_PART_HEADER_CONTENT_TYPE:
					cerver_log_msg ("Content-Type: %s", (header->len > 0) ? header->value : null);
					break;

				default: break;
			}
		}
	}

}

// a part can arrive without its name
const char *http_multi_part_name_text (const MultiPart *mpart) {

	return (mpart->name && mpart->name->str) ? mpart->name->str : "NULL";

}

void http_multi_part_print (const MultiPart *mpart) {

	if (mpart) {
		if (mpart->type == MULTI_PART_TYPE_FILE) {
			(void) printf (
				"FILE: %s - %s -> %s\n",
				http_multi_part_name_text (mpart), http_multi_part_text (&mpart->filename), mpart->saved_filename
			);
		}

		else if (mpart->type == MULTI_PART_TYPE_VALUE) {
			(void) printf (
				"VALUE: %s - %s\n",
				http_multi_part_name_text (mpart), http_multi_part_text (&mpart->value)
			);
		}
	}

}

#pragma endregion

#pragma region parser

/*
 * The parser of this region is based on multipart-parser-c (https://github.com/iafonov/multipart-parser-c):
 *
 * The MIT License
 *
 * Copyright (c) 2012 Igor Afonov
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
 * to permit persons to whom the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or substantial portions of
 * the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
 * CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#define LF		10
#define CR		13

// static void multipart_log(const char * format, ...) {
// 	#ifdef DEBUG_MULTIPART
// 	va_list args;
// 	va_start(args, format);

// 	fprintf(stderr, "[HTTP_MULTIPART_PARSER] %s:%d: ", __FILE__, __LINE__);
// 	vfprintf(stderr, format, args);
// 	fprintf(stderr, "\n");
// 	#endif
// }

#define NOTIFY_CB(FOR)                                     \
do {                                                       \
	if (p->settings->on_##FOR) {                           \
		if (p->settings->on_##FOR (p) != 0) {               \
			return i;                                      \
		}                                                  \
	}                                                      \
} while (0)

#define EMIT_DATA_CB(FOR, ptr, len)                        \
do {                                                       \
	if (p->settings->on_##FOR) {                           \
		if (p->settings->on_##FOR (p, ptr, len) != 0) {     \
			return i;                                      \
		}                                                  \
	}                                                      \
} while (0)

enum state {
	s_uninitialized = 1,
	s_start,
	s_start_boundary,
	s_header_field_start,
	s_header_field,
	s_headers_almost_done,
	s_header_value_start,
	s_header_value,
	s_header_value_almost_done,
	s_part_data_start,
	s_part_data,
	s_part_data_almost_boundary,
	s_part_data_boundary,
	s_part_data_almost_end,
	s_part_data_end,
	s_part_data_final_hyphen,
	s_end
};

multipart_parser *multipart_parser_init (
	const char *boundary, const multipart_parser_settings *settings
) {

	multipart_parser *p = (multipart_parser *) malloc (
		sizeof (multipart_parser) + strlen (boundary) + strlen (boundary) + 9
	);

	if (p) {
		(void) strcpy (p->multipart_boundary, boundary);
		p->boundary_length = strlen (boundary);

		p->lookbehind = (p->multipart_boundary + p->boundary_length + 1);

		p->index = 0;
		p->state = s_start;
		p->settings = settings;
	}

	return p;

}

// nothing was parsed, or the last boundary was found
bool multipart_parser_is_complete (const multipart_parser *p) {

	return (p->state == s_start) || (p->state == s_end);

}

void multipart_parser_free (multipart_parser *p) {

	if (p) free (p);

}

size_t multipart_parser_execute (
	multipart_parser *p, const char *buf, size_t len
) {

	size_t i = 0;
	size_t mark = 0;
	char c = 0, cl = 0;
	int is_last = 0;

	while (i < len) {
		c = buf[i];
		is_last = (i == (len - 1));
		switch (p->state) {
			case s_start:
				// multipart_log("s_start");
				p->index = 0;
				p->state = s_start_boundary;

			/* fallthrough */
			case s_start_boundary:
				// multipart_log("s_start_boundary");
				if (p->index == p->boundary_length) {
					// the body of a form without parts only has its last boundary
					if (c == '-') {
						p->state = s_part_data_final_hyphen;
						break;
					}
					if (c != CR) {
						return i;
					}
					p->index++;
					break;
				}

				else if (p->index == (p->boundary_length + 1)) {
					if (c != LF) {
						return i;
					}
					p->index = 0;
					NOTIFY_CB (part_data_begin);
					p->state = s_header_field_start;
					break;
				}

				if (c != p->multipart_boundary[p->index]) {
					return i;
				}
				p->index++;
				break;

			case s_header_field_start:
				// multipart_log("s_header_field_start");
				mark = i;
				p->state = s_header_field;

			/* fallthrough */
			case s_header_field:
				// multipart_log("s_header_field");
				if (c == CR) {
					p->state = s_headers_almost_done;
					break;
				}

				if (c == ':') {
					EMIT_DATA_CB (header_field, buf + mark, i - mark);
					p->state = s_header_value_start;
					break;
				}

				cl = tolower (c);
				if ((c != '-') && (cl < 'a' || cl > 'z')) {
					// multipart_log("invalid character in header name");
					return i;
				}
				if (is_last) EMIT_DATA_CB (header_field, buf + mark, (i - mark) + 1);
				break;

			case s_headers_almost_done:
				// multipart_log("s_headers_almost_done");
				if (c != LF) {
					return i;
				}

				p->state = s_part_data_start;
				break;

			case s_header_value_start:
				// multipart_log("s_header_value_start");
				if (c == ' ') {
					break;
				}

				mark = i;
				p->state = s_header_value;

			/* fallthrough */
			case s_header_value:
				// multipart_log("s_header_value");
				if (c == CR) {
					EMIT_DATA_CB (header_value, buf + mark, i - mark);
					p->state = s_header_value_almost_done;
					break;
				}

				if (is_last) EMIT_DATA_CB (header_value, buf + mark, (i - mark) + 1);
				break;

			case s_header_value_almost_done:
				// multipart_log("s_header_value_almost_done");
				if (c != LF) {
					return i;
				}

				p->state = s_header_field_start;
				break;

			case s_part_data_start:
				// multipart_log("s_part_data_start");
				NOTIFY_CB (headers_complete);
				mark = i;
				p->state = s_part_data;

			/* fallthrough */
			case s_part_data:
				// multipart_log("s_part_data");
				if (c == CR) {
					EMIT_DATA_CB (part_data, buf + mark, i - mark);
					mark = i;
					p->state = s_part_data_almost_boundary;
					p->lookbehind[0] = CR;
					break;
				}
				if (is_last) EMIT_DATA_CB (part_data, buf + mark, (i - mark) + 1);
				break;

			case s_part_data_almost_boundary:
				// multipart_log("s_part_data_almost_boundary");
				if (c == LF) {
					p->state = s_part_data_boundary;
					p->lookbehind[1] = LF;
					p->index = 0;
					break;
				}
				EMIT_DATA_CB (part_data, p->lookbehind, 1);
				p->state = s_part_data;
				mark = i --;
				break;

			case s_part_data_boundary:
				// multipart_log("s_part_data_boundary");
				if (p->multipart_boundary[p->index] != c) {
					EMIT_DATA_CB (part_data, p->lookbehind, 2 + p->index);
					p->state = s_part_data;
					mark = i --;
					break;
				}
				p->lookbehind[2 + p->index] = c;
				if ((++ p->index) == p->boundary_length) {
					NOTIFY_CB (part_data_end);
					p->state = s_part_data_almost_end;
				}
				break;

			case s_part_data_almost_end:
				// multipart_log("s_part_data_almost_end");
				if (c == '-') {
					p->state = s_part_data_final_hyphen;
					break;
				}
				if (c == CR) {
					p->state = s_part_data_end;
					break;
				}
				return i;

			case s_part_data_final_hyphen:
				// multipart_log("s_part_data_final_hyphen");
				if (c == '-') {
					NOTIFY_CB (body_end);
					p->state = s_end;
					break;
				}
				return i;

			case s_part_data_end:
				// multipart_log("s_part_data_end");
				if (c == LF) {
					p->state = s_header_field_start;
					NOTIFY_CB (part_data_begin);
					break;
				}
				return i;

			case s_end:
				// multipart_log ("s_end: %02X", (int) c);
				break;

			default:
				// multipart_log ("Multipart parser unrecoverable error");
				return 0;
		}

		++i;
	}

	return len;

}

#pragma endregion
