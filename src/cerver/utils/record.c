#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cerver/config.h"

#include "cerver/utils/internal.h"
#include "cerver/utils/log.h"

#define LOG_RECORD_TIME_SIZE			32
#define LOG_RECORD_VALUE_SIZE			64
#define LOG_RECORD_ESCAPE_SIZE			8
#define LOG_RECORD_NANOSECONDS_PER_MILLISECOND		1000000L
#define LOG_RECORD_MICROSECONDS_PER_SECOND			1000000LL

// what the end of a line can need: the mark of a cut text, both ids and the line break
#define LOG_RECORD_END_SIZE				256

static const char log_record_replacement[] = { "\\ufffd" };
static const char log_record_line_end[] = { "}\n" };
static const char log_record_truncated[] = { ",\"truncated\":true" };

static const char *const log_record_level_error = { "error" };
static const char *const log_record_level_warning = { "warning" };
static const char *const log_record_level_debug = { "debug" };
static const char *const log_record_level_info = { "info" };

// the ids are copied: a request can be released while its thread still writes in the log
static __thread char log_context_request_id[LOG_CONTEXT_ID_SIZE] = { 0 };
static __thread char log_context_trace_id[LOG_CONTEXT_ID_SIZE] = { 0 };

// the parts of the request that the thread is in, one inside another
static __thread unsigned int log_context_levels = 0;

void *log_record_new (void) {

	return malloc (sizeof (LogRecord));

}

void log_record_delete (void *record_ptr) {

	if (record_ptr) free (record_ptr);

}

static void log_context_copy (char *context, const char *id) {

	const size_t length = id ? strnlen (id, LOG_CONTEXT_ID_SIZE - 1) : 0;

	if (length) (void) memcpy (context, id, length);
	context[length] = '\0';

}

void cerver_log_context_set (const char *request_id, const char *trace_id) {

	log_context_copy (log_context_request_id, request_id);
	log_context_copy (log_context_trace_id, trace_id);

}

void cerver_log_context_enter (const char *request_id, const char *trace_id) {

	if (!log_context_levels) cerver_log_context_set (request_id, trace_id);

	log_context_levels += 1;

}

void cerver_log_context_leave (void) {

	log_context_levels -= 1;

	if (!log_context_levels) {
		log_context_request_id[0] = '\0';
		log_context_trace_id[0] = '\0';
	}

}

void cerver_log_context_replace (LogContext *previous, const char *request_id, const char *trace_id) {

	(void) memcpy (previous->request_id, log_context_request_id, LOG_CONTEXT_ID_SIZE);
	(void) memcpy (previous->trace_id, log_context_trace_id, LOG_CONTEXT_ID_SIZE);
	previous->levels = log_context_levels;

	log_context_levels = 1;
	cerver_log_context_set (request_id, trace_id);

}

void cerver_log_context_restore (const LogContext *previous) {

	(void) memcpy (log_context_request_id, previous->request_id, LOG_CONTEXT_ID_SIZE);
	(void) memcpy (log_context_trace_id, previous->trace_id, LOG_CONTEXT_ID_SIZE);
	log_context_levels = previous->levels;

}

#pragma region write

// adds the bytes if they fit before the limit
static bool log_record_append (
	LogRecord *record, const char *bytes, const size_t length, const size_t limit
) {

	const bool fits = (record->length + length) <= limit;
	if (fits) {
		(void) memcpy (record->line + record->length, bytes, length);
		record->length += length;
	}

	return fits;

}

CERVER_PRINTF_FORMAT (2, 3) static void log_record_format (LogRecord *record, const char *format, ...) {

	char value[LOG_RECORD_VALUE_SIZE] = { 0 };

	va_list args;
	va_start (args, format);
	const int written = vsnprintf (value, LOG_RECORD_VALUE_SIZE, format, args);
	va_end (args);

	if ((written > 0) && (written < LOG_RECORD_VALUE_SIZE)) {
		(void) log_record_append (record, value, (size_t) written, LOG_RECORD_SIZE - LOG_RECORD_END_SIZE);
	}

}

static bool log_record_is_continuation (const unsigned char byte) {

	return (byte & 0xc0u) == 0x80u;

}

// the length of the UTF-8 character at the start of the text (RFC 3629), 0 if it is not one
static size_t log_record_character (const unsigned char *text, const size_t length) {

	size_t size = 0;

	const unsigned char first = text[0];
	if (first < 0x80u) size = 1;
	else if ((first >= 0xc2u) && (first <= 0xdfu)) size = 2;
	else if ((first >= 0xe0u) && (first <= 0xefu)) size = 3;
	else if ((first >= 0xf0u) && (first <= 0xf4u)) size = 4;

	if (size > length) size = 0;

	for (size_t i = 1; i < size; i++) {
		if (!log_record_is_continuation (text[i])) size = 0;
	}

	// the overlong forms, the surrogates and what is after U+10FFFF
	if (
		(size > 2)
		&& (
			((first == 0xe0u) && (text[1] < 0xa0u))
			|| ((first == 0xedu) && (text[1] > 0x9fu))
			|| ((first == 0xf0u) && (text[1] < 0x90u))
			|| ((first == 0xf4u) && (text[1] > 0x8fu))
		)
	) {
		size = 0;
	}

	return size;

}

// writes the escape of a character that a string of JSON can not have as it is, returns its length, 0 for any other
static size_t log_record_escape (const unsigned char character, char *escaped) {

	char letter = '\0';
	switch (character) {
		case '"': letter = '"'; break;
		case '\\': letter = '\\'; break;
		case '\n': letter = 'n'; break;
		case '\r': letter = 'r'; break;
		case '\t': letter = 't'; break;

		default: break;
	}

	int length = 0;
	if (letter) length = snprintf (escaped, LOG_RECORD_ESCAPE_SIZE, "\\%c", letter);
	else if (character < ' ') length = snprintf (escaped, LOG_RECORD_ESCAPE_SIZE, "\\u%04x", (unsigned int) character);

	return (size_t) length;

}

// adds the character at the start of the text, returns the bytes that it used, 0 if it does not fit
static size_t log_record_text_character (
	LogRecord *record, const char *text, const size_t length
) {

	const size_t limit = LOG_RECORD_SIZE - LOG_RECORD_RESERVED;

	size_t used = log_record_character ((const unsigned char *) text, length);

	char escaped[LOG_RECORD_ESCAPE_SIZE] = { 0 };
	const size_t escaped_length = (used == 1) ? log_record_escape ((unsigned char) *text, escaped) : 0;

	bool added = false;
	if (!used) {
		added = log_record_append (record, log_record_replacement, sizeof (log_record_replacement) - 1, limit);
		used = 1;
	}

	else if (escaped_length) added = log_record_append (record, escaped, escaped_length, limit);
	else added = log_record_append (record, text, used, limit);

	return added ? used : 0;

}

void log_record_text (
	LogRecord *record, const char *name, const char *text, const size_t length
) {

	log_record_format (record, ",\"%s\":\"", name);

	size_t position = 0;
	size_t used = 1;
	while (used && (position < length)) {
		used = log_record_text_character (record, text + position, length - position);
		position += used;
	}

	if (!used) record->truncated = true;

	log_record_format (record, "\"");

}

void log_record_label (LogRecord *record, const char *name, const char *label) {

	char value[LOG_RECORD_VALUE_SIZE / 2] = { 0 };
	for (size_t i = 0; (i < (sizeof (value) - 1)) && label[i]; i++) {
		value[i] = (label[i] == ' ') ? '_' : (char) tolower ((unsigned char) label[i]);
	}

	log_record_format (record, ",\"%s\":\"%s\"", name, value);

}

void log_record_integer (LogRecord *record, const char *name, const long long value) {

	log_record_format (record, ",\"%s\":%lld", name, value);

}

void log_record_seconds (LogRecord *record, const char *name, const double seconds) {

	// a double is written with the decimal point of the locale, and the clock can go back during a request
	const long long microseconds = (seconds > 0) ? (long long) (seconds * LOG_RECORD_MICROSECONDS_PER_SECOND) : 0;

	log_record_format (
		record, ",\"%s\":%lld.%06lld", name,
		microseconds / LOG_RECORD_MICROSECONDS_PER_SECOND, microseconds % LOG_RECORD_MICROSECONDS_PER_SECOND
	);

}

#pragma endregion

#pragma region line

static const char *log_record_level (const LogType type) {

	const char *level = log_record_level_info;
	switch (type) {
		case LOG_TYPE_ERROR: level = log_record_level_error; break;
		case LOG_TYPE_WARNING: level = log_record_level_warning; break;
		case LOG_TYPE_DEBUG: level = log_record_level_debug; break;

		default: break;
	}

	return level;

}

static const char *log_record_source (const LogType type) {

	switch (type) {
		#define XX(num, name, string) case LOG_TYPE_##name: return #name;
		LOG_TYPE_MAP(XX)
		#undef XX

		default: return log_record_source (LOG_TYPE_NONE);
	}

}

void log_record_begin (
	LogRecord *record, const LogType first_type, const LogType second_type
) {

	record->length = 0;
	record->truncated = false;

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &now);

	struct tm time_storage = CERVER_ZERO_INITIALIZER;
	char datetime[LOG_RECORD_TIME_SIZE] = { 0 };
	(void) strftime (datetime, LOG_RECORD_TIME_SIZE, "%Y-%m-%dT%H:%M:%S", gmtime_r (&now.tv_sec, &time_storage));

	log_record_format (
		record, "{\"time\":\"%s.%03ldZ\"", datetime, now.tv_nsec / LOG_RECORD_NANOSECONDS_PER_MILLISECOND
	);

	log_record_label (record, "level", log_record_level (first_type));

	if (second_type != LOG_TYPE_NONE) log_record_label (record, "source", log_record_source (second_type));

}

static void log_record_end_id (LogRecord *record, const char *name, const char *id) {

	if (id && id[0]) {
		char value[LOG_RECORD_END_SIZE] = { 0 };
		const int written = snprintf (value, LOG_RECORD_END_SIZE, ",\"%s\":\"%s\"", name, id);

		if ((written > 0) && (written < LOG_RECORD_END_SIZE)) {
			(void) log_record_append (record, value, (size_t) written, LOG_RECORD_SIZE - (sizeof (log_record_line_end) - 1));
		}
	}

}

void log_record_end (LogRecord *record) {

	if (record->truncated) {
		(void) log_record_append (record, log_record_truncated, sizeof (log_record_truncated) - 1, LOG_RECORD_SIZE);
	}

	// both have only letters, digits and "._-"
	log_record_end_id (record, "request_id", log_context_request_id);
	log_record_end_id (record, "trace_id", log_context_trace_id);

	(void) log_record_append (record, log_record_line_end, sizeof (log_record_line_end) - 1, LOG_RECORD_SIZE);

}

#pragma endregion
