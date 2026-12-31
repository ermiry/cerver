#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <unistd.h>

#include "cerver/types/string.h"

#include "cerver/collections/pool.h"

#include "cerver/version.h"

#include "cerver/files/files.h"

#include "cerver/threads/thread.h"

#include "cerver/utils/internal.h"
#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region types

static const char *log_get_msg_type (const LogType type) {

	switch (type) {
		#define XX(num, name, string) case LOG_TYPE_##name: return #string;
		LOG_TYPE_MAP(XX)
		#undef XX

		default: return log_get_msg_type (LOG_TYPE_NONE);
	}

}

#pragma endregion

#pragma region configuration

static LogOutputType log_global_output_type = LOG_OUTPUT_TYPE_STD;

static LogTimeType log_time_type = LOG_TIME_TYPE_NONE;
static bool use_local_time = false;

static String *logs_pathname = NULL;
static FILE *logfile = NULL;

// the update thread waits its interval in the condition, cerver_log_end () wakes it and joins it
static pthread_t update_log_thread_id = 0;
static pthread_mutex_t update_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t update_log_cond = PTHREAD_COND_INITIALIZER;
static bool update_log_file = false;
static unsigned int log_file_update_interval = LOG_DEFAULT_UPDATE_INTERVAL;

static bool quiet = false;

static LogFormat log_format = LOG_FORMAT_TEXT;

// returns the current log output type
LogOutputType cerver_log_get_output_type (void) {

	return log_global_output_type;

}

// sets the log output type to use
void cerver_log_set_output_type (const LogOutputType type) {

	log_global_output_type = type;

}

// sets the path where logs files will be stored
// returns 0 on success, 1 on error
unsigned int cerver_log_set_path (const char *pathname) {

	unsigned int retval = 1;

	// a path that is set again replaces the previous one, which is released
	if (pathname) {
		if (file_exists (pathname) || !files_create_dir (pathname, LOG_PATH_MODE)) {
			str_delete (logs_pathname);
			logs_pathname = str_new (pathname);
			retval = 0;
		}
	}

	return retval;

}

// sets the interval in secs which will be used to sync the contents of the log file to disk
void cerver_log_set_update_interval (const unsigned int interval) {

	log_file_update_interval = interval;

}

const char *cerver_log_time_type_to_string (const LogTimeType type) {

	switch (type) {
		#define XX(num, name, string, description) case LOG_TIME_TYPE_##name: return #string;
		LOG_TIME_TYPE_MAP(XX)
		#undef XX

		default: return cerver_log_time_type_to_string (LOG_TIME_TYPE_NONE);
	}

}

const char *cerver_log_time_type_description (const LogTimeType type) {

	switch (type) {
		#define XX(num, name, string, description) case LOG_TIME_TYPE_##name: return #description;
		LOG_TIME_TYPE_MAP(XX)
		#undef XX

		default: return cerver_log_time_type_description (LOG_TIME_TYPE_NONE);
	}

}

// returns the current log time configuration
LogTimeType cerver_log_get_time_config (void) {

	return log_time_type;

}

// sets the log time configuration to be used by log methods
// none: print logs with no dates
// time: 24h time format
// date: day/month/year format
// both: day/month/year - 24h date time format
void cerver_log_set_time_config (const LogTimeType type) {

	log_time_type = type;

}

// set if logs datetimes will use local time or not
void cerver_log_set_local_time (const bool value) {

	use_local_time = value;

}

// if the log's quiet option is set to TRUE,
// only success, warning & error messages will be handled
// any other type will be ignored
void cerver_log_set_quiet (const bool value) {

	quiet = value;

}

void cerver_log_set_format (const LogFormat format) {

	log_format = format;

}

bool cerver_log_is_quiet (void) {

	return quiet;

}

bool cerver_log_is_json (void) {

	return log_format == LOG_FORMAT_JSON;

}

#pragma endregion

#pragma region internal

static Pool *log_pool = NULL;

// the lines in JSON, it is empty until the first one
static Pool *log_records = NULL;

typedef struct {

	char datetime[LOG_DATETIME_SIZE];
	char header[LOG_HEADER_SIZE];
	char *second;

	char message[LOG_MESSAGE_SIZE];

} CerverLog;

static void *cerver_log_new (void) {

	CerverLog *log = (CerverLog *) malloc (sizeof (CerverLog));
	if (log) {
		(void) memset (log->datetime, 0, LOG_DATETIME_SIZE);
		(void) memset (log->header, 0, LOG_HEADER_SIZE);
		log->second = log->header + LOG_HEADER_HALF_SIZE;

		(void) memset (log->message, 0, LOG_MESSAGE_SIZE);
	}

	return log;

}

static void cerver_log_delete (void *cerver_log_ptr) {

	if (cerver_log_ptr) free (cerver_log_ptr);

}

static void cerver_log_header_create (
	CerverLog *log,
	const LogType first_type, const LogType second_type
) {

	const char *first = log_get_msg_type (first_type);
	if (second_type != LOG_TYPE_NONE) {
		switch (first_type) {
			case LOG_TYPE_DEBUG:
			case LOG_TYPE_TEST: {
				// first type
				(void) snprintf (
					log->header, LOG_HEADER_HALF_SIZE,
					"%s",
					first
				);

				// second type
				(void) snprintf (
					log->second, LOG_HEADER_HALF_SIZE,
					"%s",
					log_get_msg_type (second_type)
				);
			} break;

			default: {
				(void) snprintf (
					log->header, LOG_HEADER_SIZE,
					"%s%s",
					first, log_get_msg_type (second_type)
				);
			} break;
		}
	}

	else {
		(void) snprintf (
			log->header, LOG_HEADER_SIZE,
			"%s",
			first
		);
	}

}

static FILE *cerver_log_get_stream (const LogType first_type) {

	FILE *retval = stdout;

	if (logfile) retval = logfile;
	else {
		switch (first_type) {
			case LOG_TYPE_ERROR:
			case LOG_TYPE_WARNING:
				retval = stderr;
				break;

			default: break;
		}
	}

	return retval;

}

static void cerver_log_internal_normal_std (
	CerverLog *log,
	const LogType first_type, const LogType second_type
) {

	switch (first_type) {
		case LOG_TYPE_NONE: (void) fprintf (stdout, "%s\n", log->message); break;

		case LOG_TYPE_ERROR: (void) fprintf (stderr, LOG_COLOR_RED "%s: %s\n" LOG_COLOR_RESET, log->header, log->message); break;
		case LOG_TYPE_WARNING: (void) fprintf (stderr, LOG_COLOR_YELLOW "%s: %s\n" LOG_COLOR_RESET, log->header, log->message); break;
		case LOG_TYPE_SUCCESS: (void) fprintf (stdout, LOG_COLOR_GREEN "%s: %s\n" LOG_COLOR_RESET, log->header, log->message); break;

		case LOG_TYPE_DEBUG: {
			if (second_type != LOG_TYPE_NONE)
				(void) fprintf (stdout, LOG_COLOR_MAGENTA "%s" LOG_COLOR_RESET "%s: %s\n", log->header, log->second, log->message);

			else (void) fprintf (stdout, LOG_COLOR_MAGENTA "%s: " LOG_COLOR_RESET "%s\n", log->header, log->message);
		} break;

		case LOG_TYPE_TEST: {
			if (second_type != LOG_TYPE_NONE)
				(void) fprintf (stdout, LOG_COLOR_CYAN "%s" LOG_COLOR_RESET "%s: %s\n", log->header, log->second, log->message);

			else (void) fprintf (stdout, LOG_COLOR_CYAN "%s: " LOG_COLOR_RESET "%s\n", log->header, log->message);
		} break;

		case LOG_TYPE_CERVER: (void) fprintf (stdout, LOG_COLOR_BLUE "%s: %s\n" LOG_COLOR_RESET, log->header, log->message); break;
		case LOG_TYPE_EVENT: (void) fprintf (stdout, LOG_COLOR_MAGENTA "%s: %s\n" LOG_COLOR_RESET, log->header, log->message); break;

		default: (void) fprintf (stdout, "%s: %s\n", log->header, log->message); break;
	}

}

static void cerver_log_internal_normal_file (
	FILE *__restrict __stream,
	CerverLog *log,
	const LogType first_type, const LogType second_type
) {

	switch (first_type) {
		case LOG_TYPE_NONE: (void) fprintf (__stream, "%s\n", log->message); break;

		case LOG_TYPE_ERROR: (void) fprintf (__stream, "%s: %s\n", log->header, log->message); break;
		case LOG_TYPE_WARNING: (void) fprintf (__stream, "%s: %s\n", log->header, log->message); break;
		case LOG_TYPE_SUCCESS: (void) fprintf (__stream, "%s: %s\n", log->header, log->message); break;

		case LOG_TYPE_DEBUG: {
			if (second_type != LOG_TYPE_NONE) (void) fprintf (__stream, "%s%s: %s\n", log->header, log->second, log->message);
			else (void) fprintf (__stream,  "%s: %s\n", log->header, log->message);
		} break;

		case LOG_TYPE_TEST: {
			if (second_type != LOG_TYPE_NONE) (void) fprintf (__stream, "%s%s: %s\n", log->header, log->second, log->message);
			else (void) fprintf (__stream, "%s: %s\n", log->header, log->message);
		} break;

		case LOG_TYPE_CERVER: (void) fprintf (__stream, "%s: %s\n", log->header, log->message); break;
		case LOG_TYPE_EVENT: (void) fprintf (__stream, "%s: %s\n", log->header, log->message); break;

		default: (void) fprintf (__stream, "%s: %s\n", log->header, log->message); break;
	}

}

static void cerver_log_internal_normal (
	FILE *__restrict __stream,
	CerverLog *log,
	const LogType first_type, const LogType second_type,
	const LogOutputType log_output_type
) {

	switch (log_output_type) {
		case LOG_OUTPUT_TYPE_STD: cerver_log_internal_normal_std (log, first_type, second_type); break;
		case LOG_OUTPUT_TYPE_FILE: cerver_log_internal_normal_file (__stream, log, first_type, second_type); break;

		case LOG_OUTPUT_TYPE_BOTH:
			cerver_log_internal_normal_std (log, first_type, second_type);
			cerver_log_internal_normal_file (__stream, log, first_type, second_type);
			break;

		default: break;
	}

}

static void cerver_log_internal_with_time_std (
	CerverLog *log,
	const LogType first_type, const LogType second_type
) {

	switch (first_type) {
		case LOG_TYPE_NONE: (void) fprintf (stdout, "[%s]: %s\n", log->datetime, log->message); break;

		case LOG_TYPE_ERROR: (void) fprintf (stderr, "[%s]" LOG_COLOR_RED "%s: %s\n" LOG_COLOR_RESET, log->datetime, log->header, log->message); break;
		case LOG_TYPE_WARNING: (void) fprintf (stderr, "[%s]" LOG_COLOR_YELLOW "%s: %s\n" LOG_COLOR_RESET, log->datetime, log->header, log->message); break;
		case LOG_TYPE_SUCCESS: (void) fprintf (stdout, "[%s]" LOG_COLOR_GREEN "%s: %s\n" LOG_COLOR_RESET, log->datetime, log->header, log->message); break;

		case LOG_TYPE_DEBUG: {
			if (second_type != LOG_TYPE_NONE)
				(void) fprintf (stdout, "[%s]" LOG_COLOR_MAGENTA "%s" LOG_COLOR_RESET "%s: %s\n", log->datetime, log->header, log->second, log->message);

			else (void) fprintf (stdout, "[%s]" LOG_COLOR_MAGENTA "%s: " LOG_COLOR_RESET "%s\n", log->datetime, log->header, log->message);
		} break;

		case LOG_TYPE_TEST: {
			if (second_type != LOG_TYPE_NONE)
				(void) fprintf (stdout, "[%s]" LOG_COLOR_CYAN "%s" LOG_COLOR_RESET "%s: %s\n", log->datetime, log->header, log->second, log->message);

			else (void) fprintf (stdout, "[%s]" LOG_COLOR_CYAN "%s: " LOG_COLOR_RESET "%s\n", log->datetime, log->header, log->message);
		} break;

		case LOG_TYPE_CERVER: (void) fprintf (stdout, "[%s]" LOG_COLOR_BLUE "%s: %s\n" LOG_COLOR_RESET, log->datetime, log->header, log->message); break;
		case LOG_TYPE_EVENT: (void) fprintf (stdout, "[%s]" LOG_COLOR_MAGENTA "%s: %s\n" LOG_COLOR_RESET, log->datetime, log->header, log->message); break;

		default: (void) fprintf (stdout, "[%s]%s: %s\n", log->datetime, log->header, log->message); break;
	}

}

static void cerver_log_internal_with_time_file (
	FILE *__restrict __stream,
	CerverLog *log,
	const LogType first_type, const LogType second_type
) {

	switch (first_type) {
		case LOG_TYPE_NONE: (void) fprintf (__stream, "[%s]: %s\n", log->datetime, log->message); break;

		case LOG_TYPE_ERROR: (void) fprintf (__stream, "[%s]%s: %s\n", log->datetime, log->header, log->message); break;
		case LOG_TYPE_WARNING: (void) fprintf (__stream, "[%s]%s: %s\n", log->datetime, log->header, log->message); break;
		case LOG_TYPE_SUCCESS: (void) fprintf (__stream, "[%s]%s: %s\n", log->datetime, log->header, log->message); break;

		case LOG_TYPE_DEBUG: {
			if (second_type != LOG_TYPE_NONE)
				(void) fprintf (__stream, "[%s]%s%s: %s\n", log->datetime, log->header, log->second, log->message);

			else (void) fprintf (__stream, "[%s]%s: %s\n", log->datetime, log->header, log->message);
		} break;

		case LOG_TYPE_TEST: {
			if (second_type != LOG_TYPE_NONE)
				(void) fprintf (__stream, "[%s]%s%s: %s\n", log->datetime, log->header, log->second, log->message);

			else (void) fprintf (__stream, "[%s]%s: %s\n", log->datetime, log->header, log->message);
		} break;

		case LOG_TYPE_CERVER: (void) fprintf (__stream, "[%s]%s: %s\n", log->datetime, log->header, log->message); break;
		case LOG_TYPE_EVENT: (void) fprintf (__stream, "[%s]%s: %s\n", log->datetime, log->header, log->message); break;

		default: (void) fprintf (__stream, "[%s]%s: %s\n", log->datetime, log->header, log->message); break;
	}

}

static void cerver_log_internal_with_time_actual (
	FILE *__restrict __stream,
	CerverLog *log,
	const LogType first_type, const LogType second_type,
	const LogTimeType log_time_type,
	const LogOutputType log_output_type
) {

	// the _r versions write in this thread's struct tm, the others share a static one between threads
	time_t datetime = time (NULL);
	struct tm time_storage = CERVER_ZERO_INITIALIZER;
	struct tm *timeinfo = use_local_time ?
		localtime_r (&datetime, &time_storage) : gmtime_r (&datetime, &time_storage);

	switch (log_time_type) {
		case LOG_TIME_TYPE_TIME: (void) strftime (log->datetime, LOG_DATETIME_SIZE, "%T", timeinfo); break;
		case LOG_TIME_TYPE_DATE: (void) strftime (log->datetime, LOG_DATETIME_SIZE, "%d/%m/%y", timeinfo); break;
		case LOG_TIME_TYPE_BOTH: (void) strftime (log->datetime, LOG_DATETIME_SIZE, "%d/%m/%y - %T", timeinfo); break;

		default: break;
	}

	switch (log_output_type) {
		case LOG_OUTPUT_TYPE_STD: cerver_log_internal_with_time_std (log, first_type, second_type); break;
		case LOG_OUTPUT_TYPE_FILE: cerver_log_internal_with_time_file (__stream, log, first_type, second_type); break;

		case LOG_OUTPUT_TYPE_BOTH:
			cerver_log_internal_with_time_std (log, first_type, second_type);
			cerver_log_internal_with_time_file (__stream, log, first_type, second_type);
			break;

		default: break;
	}

}

// each output gets the whole line in a single write
static void cerver_log_record_write (const LogRecord *record, const LogOutputType log_output_type) {

	const bool std_output = (log_output_type == LOG_OUTPUT_TYPE_STD) || (log_output_type == LOG_OUTPUT_TYPE_BOTH);
	const bool file_output = (log_output_type == LOG_OUTPUT_TYPE_FILE) || (log_output_type == LOG_OUTPUT_TYPE_BOTH);

	if (std_output) (void) fwrite (record->line, sizeof (char), record->length, record->stream);

	// without its file, the text also goes to the stream of its type
	if (file_output) (void) fwrite (record->line, sizeof (char), record->length, logfile ? logfile : record->stream);

}

static LogRecord *cerver_log_record_get (const LogType first_type, const LogType second_type) {

	LogRecord *record = (LogRecord *) pool_pop (log_records);
	if (record) {
		record->stream = ((first_type == LOG_TYPE_ERROR) || (first_type == LOG_TYPE_WARNING)) ? stderr : stdout;

		log_record_begin (record, first_type, second_type);
	}

	return record;

}

// a pool that can not grow does not take it
static void cerver_log_record_return (LogRecord *record) {

	if (pool_push (log_records, record)) log_record_delete (record);

}

LogRecord *cerver_log_record_start (const LogType first_type, const LogType second_type) {

	const bool is_quiet = quiet
		&& (first_type != LOG_TYPE_ERROR) && (first_type != LOG_TYPE_WARNING) && (first_type != LOG_TYPE_SUCCESS);

	return is_quiet ? NULL : cerver_log_record_get (first_type, second_type);

}

void cerver_log_record_send (LogRecord *record) {

	log_record_end (record);

	cerver_log_record_write (record, log_global_output_type);

	cerver_log_record_return (record);

}

// a message in JSON; a raw one is written without its last line break, and not at all if it has nothing else
CERVER_PRINTF_FORMAT (3, 0) static void cerver_log_internal_json (
	const LogType first_type, const LogType second_type,
	const char *format, va_list args,
	const LogOutputType log_output_type, const bool raw
) {

	LogRecord *record = cerver_log_record_get (first_type, second_type);
	if (record) {
		const int written = vsnprintf (record->message, LOG_RECORD_SIZE, format, args);

		size_t length = (written > 0) ? (size_t) written : 0;
		if (length >= LOG_RECORD_SIZE) length = LOG_RECORD_SIZE - 1;
		else if (raw && length && (record->message[length - 1] == '\n')) length -= 1;

		if (length || !raw) {
			log_record_text (record, "message", record->message, length);
			log_record_end (record);

			cerver_log_record_write (record, log_output_type);
		}

		cerver_log_record_return (record);
	}

}

CERVER_PRINTF_FORMAT (4, 0) static void cerver_log_internal_text (
	FILE *__restrict __stream,
	const LogType first_type, const LogType second_type,
	const char *format, va_list args,
	const LogOutputType log_output_type
) {

	CerverLog *log = (CerverLog *) pool_pop (log_pool);
	if (log) {
		if (first_type != LOG_TYPE_NONE) cerver_log_header_create (log, first_type, second_type);
		(void) vsnprintf (log->message, LOG_MESSAGE_SIZE, format, args);

		if (log_time_type != LOG_TIME_TYPE_NONE) {
			cerver_log_internal_with_time_actual (
				__stream, log,
				first_type, second_type,
				log_time_type, log_output_type
			);
		}

		else {
			cerver_log_internal_normal (
				__stream, log,
				first_type, second_type,
				log_output_type
			);
		}

		if (pool_push (log_pool, log)) cerver_log_delete (log);
	}

}

CERVER_PRINTF_FORMAT (4, 0) static void cerver_log_internal_with_time_text (
	FILE *__restrict __stream,
	const LogType first_type, const LogType second_type,
	const char *format, va_list args,
	const LogOutputType log_output_type
) {

	CerverLog *log = (CerverLog *) pool_pop (log_pool);
	if (log) {
		if (first_type != LOG_TYPE_NONE) cerver_log_header_create (log, first_type, second_type);
		(void) vsnprintf (log->message, LOG_MESSAGE_SIZE, format, args);

		cerver_log_internal_with_time_actual (
			__stream, log,
			first_type, second_type,
			LOG_TIME_TYPE_BOTH, log_output_type
		);

		if (pool_push (log_pool, log)) cerver_log_delete (log);
	}

}

CERVER_PRINTF_FORMAT (2, 0) static void cerver_log_internal_raw_text (
	FILE *__restrict __stream,
	const char *format, va_list args,
	const LogOutputType log_output_type
) {

	CerverLog *log = (CerverLog *) pool_pop (log_pool);
	if (log) {
		(void) vsnprintf (log->message, LOG_MESSAGE_SIZE, format, args);

		switch (log_output_type) {
			case LOG_OUTPUT_TYPE_STD: (void) fprintf (stdout, "%s", log->message); break;
			case LOG_OUTPUT_TYPE_FILE: (void) fprintf (__stream, "%s", log->message); break;

			case LOG_OUTPUT_TYPE_BOTH: {
				(void) fprintf (stdout, "%s", log->message);
				(void) fprintf (__stream, "%s", log->message);
			} break;

			default: break;
		}

		if (pool_push (log_pool, log)) cerver_log_delete (log);
	}

}

CERVER_PRINTF_FORMAT (4, 0) static void cerver_log_internal (
	FILE *__restrict __stream,
	const LogType first_type, const LogType second_type,
	const char *format, va_list args,
	const LogOutputType log_output_type
) {

	if (cerver_log_is_json ()) {
		cerver_log_internal_json (first_type, second_type, format, args, log_output_type, false);
	}

	else cerver_log_internal_text (__stream, first_type, second_type, format, args, log_output_type);

}

// every line in JSON has its time
CERVER_PRINTF_FORMAT (4, 0) static void cerver_log_internal_with_time (
	FILE *__restrict __stream,
	const LogType first_type, const LogType second_type,
	const char *format, va_list args,
	const LogOutputType log_output_type
) {

	if (cerver_log_is_json ()) {
		cerver_log_internal_json (first_type, second_type, format, args, log_output_type, false);
	}

	else cerver_log_internal_with_time_text (__stream, first_type, second_type, format, args, log_output_type);

}

CERVER_PRINTF_FORMAT (2, 0) static void cerver_log_internal_raw (
	FILE *__restrict __stream,
	const char *format, va_list args,
	const LogOutputType log_output_type
) {

	if (cerver_log_is_json ()) {
		cerver_log_internal_json (LOG_TYPE_NONE, LOG_TYPE_NONE, format, args, log_output_type, true);
	}

	else cerver_log_internal_raw_text (__stream, format, args, log_output_type);

}

#pragma endregion

#pragma region public

// creates and prints a message of custom types
// based on the first type, the message can be printed with colors to stdout
void cerver_log (
	const LogType first_type, const LogType second_type,
	const char *format, ...
) {

	if (format) {
		va_list args;
		va_start (args, format);

		if (quiet) {
			switch (first_type) {
				case LOG_TYPE_ERROR:
				case LOG_TYPE_WARNING:
				case LOG_TYPE_SUCCESS:
					cerver_log_internal (
						cerver_log_get_stream (first_type),
						first_type, second_type,
						format, args,
						log_global_output_type
					);
					break;

				default: break;
			}
		}

		else {
			cerver_log_internal (
				cerver_log_get_stream (first_type),
				first_type, second_type,
				format, args,
				log_global_output_type
			);
		}

		va_end (args);
	}

}

// creates and prints a message of custom types
// and adds the date & time
// if the log_time_type has been configured, it will be kept
void cerver_log_with_date (
	const LogType first_type, const LogType second_type,
	const char *format, ...
) {

	if (format) {
		va_list args;
		va_start (args, format);

		if (quiet) {
			switch (first_type) {
				case LOG_TYPE_ERROR:
				case LOG_TYPE_WARNING:
				case LOG_TYPE_SUCCESS:
					cerver_log_internal_with_time (
						cerver_log_get_stream (first_type),
						first_type, second_type,
						format, args,
						log_global_output_type
					);
					break;

				default: break;
			}
		}

		else {
			cerver_log_internal_with_time (
				cerver_log_get_stream (first_type),
				first_type, second_type,
				format, args,
				log_global_output_type
			);
		}

		va_end (args);
	}

}

// creates and prints a message of custom types
// to stdout or stderr based on type
// and to log file if available
// this messages ignore the quiet flag
void cerver_log_both (
	const LogType first_type, const LogType second_type,
	const char *format, ...
) {

	if (format) {
		va_list args;
		va_start (args, format);

		cerver_log_internal (
			cerver_log_get_stream (first_type),
			first_type, second_type,
			format, args,
			logfile ? LOG_OUTPUT_TYPE_BOTH : LOG_OUTPUT_TYPE_STD
		);

		va_end (args);
	}

}

// prints a message with no type, effectively making this a custom printf ()
void cerver_log_msg (const char *msg, ...) {

	if (msg && !quiet) {
		va_list args;
		va_start (args, msg);

		cerver_log_internal (
			cerver_log_get_stream (LOG_TYPE_NONE),
			LOG_TYPE_NONE, LOG_TYPE_NONE,
			msg, args,
			log_global_output_type
		);

		va_end (args);
	}

}

// prints a red error message to stderr
void cerver_log_error (const char *msg, ...) {

	if (msg) {
		va_list args;
		va_start (args, msg);

		cerver_log_internal (
			cerver_log_get_stream (LOG_TYPE_ERROR),
			LOG_TYPE_ERROR, LOG_TYPE_NONE,
			msg, args,
			log_global_output_type
		);

		va_end (args);
	}

}

// prints a yellow warning message to stderr
void cerver_log_warning (const char *msg, ...) {

	if (msg) {
		va_list args;
		va_start (args, msg);

		cerver_log_internal (
			cerver_log_get_stream (LOG_TYPE_WARNING),
			LOG_TYPE_WARNING, LOG_TYPE_NONE,
			msg, args,
			log_global_output_type
		);

		va_end (args);
	}

}

// prints a green success message to stdout
void cerver_log_success (const char *msg, ...) {

	if (msg) {
		va_list args;
		va_start (args, msg);

		cerver_log_internal (
			cerver_log_get_stream (LOG_TYPE_SUCCESS),
			LOG_TYPE_SUCCESS, LOG_TYPE_NONE,
			msg, args,
			log_global_output_type
		);

		va_end (args);
	}

}

// prints a debug message to stdout
void cerver_log_debug (const char *msg, ...) {

	if (msg && !quiet) {
		va_list args;
		va_start (args, msg);

		cerver_log_internal (
			cerver_log_get_stream (LOG_TYPE_DEBUG),
			LOG_TYPE_DEBUG, LOG_TYPE_NONE,
			msg, args,
			log_global_output_type
		);

		va_end (args);
	}

}

// prints a message with no type or format
void cerver_log_raw (const char *msg, ...) {

	if (msg && !quiet) {
		va_list args;
		va_start (args, msg);

		cerver_log_internal_raw (
			cerver_log_get_stream (LOG_TYPE_NONE),
			msg, args,
			log_global_output_type
		);

		va_end (args);
	}

}

// prints a line break, equivalent to printf ("\n")
void cerver_log_line_break (void) {

	// an empty line is not a line of JSON
	switch (cerver_log_is_json () ? LOG_OUTPUT_TYPE_NONE : log_global_output_type) {
		case LOG_OUTPUT_TYPE_STD:
			(void) fprintf (stdout, "\n");
			break;
		case LOG_OUTPUT_TYPE_FILE:
			(void) fprintf (cerver_log_get_stream (LOG_TYPE_NONE), "\n");
			break;
		case LOG_OUTPUT_TYPE_BOTH:
			(void) fprintf (stdout, "\n");
			(void) fprintf (cerver_log_get_stream (LOG_TYPE_NONE), "\n");
			break;

		default: break;
	}

}

#pragma endregion

#pragma region main

// syncs the log file every interval until cerver_log_end () wakes it up
static void *cerver_log_update (void *data) {

	(void) data;

	(void) pthread_mutex_lock (&update_log_mutex);

	while (update_log_file) {
		struct timespec deadline = { 0, 0 };
		(void) clock_gettime (CLOCK_REALTIME, &deadline);
		deadline.tv_sec += (time_t) log_file_update_interval;

		(void) pthread_cond_timedwait (&update_log_cond, &update_log_mutex, &deadline);

		if (update_log_file) (void) fflush (logfile);
	}

	(void) pthread_mutex_unlock (&update_log_mutex);

	return NULL;

}

// the file is closed only after the update thread ended
static void cerver_log_update_end (void) {

	(void) pthread_mutex_lock (&update_log_mutex);

	update_log_file = false;
	(void) pthread_cond_signal (&update_log_cond);

	(void) pthread_mutex_unlock (&update_log_mutex);

	if (update_log_thread_id) {
		(void) pthread_join (update_log_thread_id, NULL);
		update_log_thread_id = 0;
	}

}

static void cerver_log_init_file (void) {

	char filename[LOG_FILENAME_SIZE] = { 0 };
	(void) snprintf (
		filename, LOG_FILENAME_SIZE,
		"%s/%ld.log",
		logs_pathname->str, time (NULL)
	);

	logfile = fopen (filename, "w+e");
	if (logfile) {
		update_log_file = true;
		if (thread_create_joinable (&update_log_thread_id, cerver_log_update, NULL)) {
			update_log_file = false;
			update_log_thread_id = 0;
		}
	}

	else {
		(void) fprintf (stderr, "\n\nFailed to open %s log file!\n", filename);
		perror ("Error");
		(void) fprintf (stderr, "\n\n");
	}

}

void cerver_log_init (void) {

	if (!log_pool) {
		log_pool = pool_create (cerver_log_delete);
		pool_set_create (log_pool, cerver_log_new);
		pool_set_produce_if_empty (log_pool, true);
		pool_init (log_pool, cerver_log_new, LOG_POOL_INIT);
	}

	if (!log_records) {
		log_records = pool_create (log_record_delete);
		pool_set_create (log_records, log_record_new);
		pool_set_produce_if_empty (log_records, true);
	}

	if (!logs_pathname) {
		logs_pathname = str_new (LOG_DEFAULT_PATH);
	}

	switch (log_global_output_type) {
		case LOG_OUTPUT_TYPE_FILE:
		case LOG_OUTPUT_TYPE_BOTH: {
			cerver_log_init_file ();
		} break;

		default: break;
	}

}

void cerver_log_end (void) {

	cerver_log_update_end ();

	if (logfile) {
		(void) fclose (logfile);
		logfile = NULL;
	}

	// a new cerver_log_init () uses the default path again
	str_delete (logs_pathname);
	logs_pathname = NULL;

	pool_delete (log_pool);
	log_pool = NULL;

	pool_delete (log_records);
	log_records = NULL;

}

#pragma endregion
