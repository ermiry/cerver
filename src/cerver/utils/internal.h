/**
 * @file utils/internal.h
 * @internal
 * @brief The lines of the log in JSON, what the log shares with the HTTP requests and never exports.
 */

#ifndef _CERVER_UTILS_INTERNAL_H_
#define _CERVER_UTILS_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "cerver/config.h"

#include "cerver/utils/log.h"

/** @internal @brief The longest line in JSON with its line break: some systems split the ones of more than 16 KB. */
#define LOG_RECORD_SIZE				16000

/** @internal @brief What a text never uses: the short values that follow it, the ids and the end of the line. */
#define LOG_RECORD_RESERVED			1024

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief A line of the log in JSON, while it is written.
 */
typedef struct LogRecord {

	/** @internal @brief The length of #line. */
	size_t length;
	/** @internal @brief A text did not fit. */
	bool truncated;
	/** @internal @brief The stream of its type, for stdout and stderr. */
	FILE *stream;

	/** @internal @brief The line, it does not end with a '\0'. */
	char line[LOG_RECORD_SIZE];
	/** @internal @brief The message before it is escaped. */
	char message[LOG_RECORD_SIZE];

} LogRecord;

/**
 * @internal
 * @brief Allocates a record, its texts are not initialized.
 *
 * @return the new record, NULL if it could not be allocated
 */
CERVER_HIDDEN void *log_record_new (void);

/**
 * @internal
 * @brief Releases a record.
 *
 * @param[in] record_ptr the record, it can be NULL
 */
CERVER_HIDDEN void log_record_delete (void *record_ptr);

/**
 * @internal
 * @brief Starts a line with its time in UTC, its level and its source.
 *
 * @param[out] record the record
 * @param[in] first_type the type that sets the level
 * @param[in] second_type the source, LOG_TYPE_NONE for none
 */
CERVER_HIDDEN void log_record_begin (
	LogRecord *record, const LogType first_type, const LogType second_type
);

/**
 * @internal
 * @brief Adds a text, escaped; one that does not fit is cut between two characters.
 *
 * @param[in,out] record the record
 * @param[in] name the name of the field
 * @param[in] text the text, each byte that is not UTF-8 is written as U+FFFD
 * @param[in] length its length
 */
CERVER_HIDDEN void log_record_text (
	LogRecord *record, const char *name, const char *text, const size_t length
);

/**
 * @internal
 * @brief Adds a short name of cerver, in lowercase and with '_' instead of its spaces.
 *
 * @param[in,out] record the record
 * @param[in] name the name of the field
 * @param[in] label the value
 */
CERVER_HIDDEN void log_record_label (LogRecord *record, const char *name, const char *label);

/**
 * @internal
 * @brief Adds an integer.
 *
 * @param[in,out] record the record
 * @param[in] name the name of the field
 * @param[in] value the value
 */
CERVER_HIDDEN void log_record_integer (LogRecord *record, const char *name, const long long value);

/**
 * @internal
 * @brief Adds some seconds, with their microseconds.
 *
 * @param[in,out] record the record
 * @param[in] name the name of the field
 * @param[in] seconds the value
 */
CERVER_HIDDEN void log_record_seconds (LogRecord *record, const char *name, const double seconds);

/**
 * @internal
 * @brief Ends the line with the ids of the request of the thread and its line break.
 *
 * @param[in,out] record the record
 */
CERVER_HIDDEN void log_record_end (LogRecord *record);

/**
 * @internal
 * @brief Sets the ids of the request that the thread is in, they go in every line that the thread logs in JSON.
 *
 * Only between cerver_log_context_enter () and cerver_log_context_leave ().
 *
 * @param[in] request_id its id, "" or NULL without one; it is copied
 * @param[in] trace_id its trace id, "" or NULL without one; it is copied
 */
CERVER_HIDDEN void cerver_log_context_set (const char *request_id, const char *trace_id);

/**
 * @internal
 * @brief The thread starts a part of a request, that can be inside another part of the same one.
 *
 * A request of an event loop or of HTTP/2 goes from one thread to another: each one enters and leaves.
 *
 * @param[in] request_id its id, "" or NULL without one; it is copied
 * @param[in] trace_id its trace id, "" or NULL without one; it is copied
 */
CERVER_HIDDEN void cerver_log_context_enter (const char *request_id, const char *trace_id);

/**
 * @internal
 * @brief The thread ends the part of the request, the first one that it entered forgets the ids.
 */
CERVER_HIDDEN void cerver_log_context_leave (void);

/**
 * @internal
 * @brief The size of an id of a request and its end, see HTTP_REQUEST_ID_SIZE.
 */
#define LOG_CONTEXT_ID_SIZE				65

/**
 * @internal
 * @brief The request that a thread is in, while it ends another one.
 *
 * @since 2.2
 */
typedef struct LogContext {

	/** @internal @brief Its id. */
	char request_id[LOG_CONTEXT_ID_SIZE];

	/** @internal @brief Its trace id. */
	char trace_id[LOG_CONTEXT_ID_SIZE];

	/** @internal @brief The parts of it that the thread is in. */
	unsigned int levels;

} LogContext;

/**
 * @internal
 * @brief The thread ends another request, that can be from inside the one that it is in.
 *
 * It ends with cerver_log_context_restore (), in the same thread.
 *
 * @param[out] previous the request that the thread was in
 * @param[in] request_id the id of the other one, "" or NULL without one; it is copied
 * @param[in] trace_id its trace id, "" or NULL without one; it is copied
 * @since 2.2
 */
CERVER_HIDDEN void cerver_log_context_replace (LogContext *previous, const char *request_id, const char *trace_id);

/**
 * @internal
 * @brief The thread goes back to the request that it was in.
 *
 * @param[in] previous the one of cerver_log_context_replace ()
 * @since 2.2
 */
CERVER_HIDDEN void cerver_log_context_restore (const LogContext *previous);

/**
 * @internal
 * @brief Returns whether the log only writes the success, warning and error messages: the line of a request, that
 * has no type, is not written.
 *
 * @return true with cerver_log_set_quiet ()
 */
CERVER_HIDDEN bool cerver_log_is_quiet (void);

/**
 * @internal
 * @brief Returns whether the log is written in JSON.
 *
 * @return true with LOG_FORMAT_JSON
 */
CERVER_HIDDEN bool cerver_log_is_json (void);

/**
 * @internal
 * @brief Starts a line of the log in JSON with fields, instead of a message.
 *
 * @param[in] first_type the type that sets the level and the stream
 * @param[in] second_type the source, LOG_TYPE_NONE for none
 * @return the record, that must be sent with cerver_log_record_send (); NULL when the type is quiet or without memory
 */
CERVER_HIDDEN LogRecord *cerver_log_record_start (const LogType first_type, const LogType second_type);

/**
 * @internal
 * @brief Ends a line, writes it to the outputs of the log and releases its record.
 *
 * @param[in] record the record of cerver_log_record_start ()
 */
CERVER_HIDDEN void cerver_log_record_send (LogRecord *record);

#ifdef __cplusplus
}
#endif

#endif
