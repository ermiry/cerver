#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>


#include <cerver/json/document.h>
#include <cerver/json/json.h>
#include <cerver/json/value.h>

#include <cerver/utils/log.h>

#include "../test.h"
#include "utils.h"

#define LOG_TEST_PATH_FORMAT			"/tmp/cerver-log-%d"
#define LOG_TEST_PATH_SIZE				64
#define LOG_TEST_FILE_SIZE				320
#define LOG_TEST_MESSAGE				"a message in the log file"
#define LOG_TEST_UPDATE_INTERVAL		1
#define LOG_TEST_FLUSH_NANOSECONDS		200000000L
#define LOG_TEST_END_MAX_SECONDS		0.5

// the longest line in JSON with its line break
#define LOG_TEST_JSON_LINE_SIZE			16000
#define LOG_TEST_JSON_CONTENTS_SIZE		(1 << 23)
#define LOG_TEST_JSON_TEXT_SIZE			(1 << 15)
#define LOG_TEST_JSON_TIME_LENGTH		24
#define LOG_TEST_JSON_THREADS			4
#define LOG_TEST_JSON_MESSAGES			500

// returns the size of the first log file in the directory, and removes it
static long log_test_file_size (const char *path) {

	long size = -1;

	DIR *directory = opendir (path);
	test_check_ptr (directory);

	const struct dirent *entry = NULL;
	while ((entry = readdir (directory))) {
		if (entry->d_name[0] != '.') {
			char filename[LOG_TEST_FILE_SIZE] = { 0 };
			(void) snprintf (filename, LOG_TEST_FILE_SIZE, "%s/%s", path, entry->d_name);

			struct stat file_stat;
			if (!stat (filename, &file_stat)) size = (long) file_stat.st_size;

			(void) unlink (filename);
		}
	}

	(void) closedir (directory);

	return size;

}

// the update thread syncs the file every interval, the end wakes it up and joins it
// before the file is closed, it used to sleep in a detached thread that could flush a closed file
static void test_log_file (void) {

	char path[LOG_TEST_PATH_SIZE] = { 0 };
	(void) snprintf (path, LOG_TEST_PATH_SIZE, LOG_TEST_PATH_FORMAT, (int) getpid ());

	cerver_log_set_output_type (LOG_OUTPUT_TYPE_FILE);
	test_check_unsigned_eq (cerver_log_set_path (path), 0, NULL);
	cerver_log_set_update_interval (LOG_TEST_UPDATE_INTERVAL);

	cerver_log_init ();

	unsigned int inherited = 0;
	test_check_unsigned_eq (test_descriptors (path, &inherited), 1, NULL);
	test_check_unsigned_eq (inherited, 0, "the file of the log is inherited by other programs");

	cerver_log_msg (LOG_TEST_MESSAGE);

	const struct timespec flush = { 0, LOG_TEST_FLUSH_NANOSECONDS };
	(void) nanosleep (&flush, NULL);

	const double start = test_wait_now ();
	cerver_log_end ();
	test_check ((test_wait_now () - start) < LOG_TEST_END_MAX_SECONDS, "the end waited the update interval");

	test_check (log_test_file_size (path) > 0, "the log file is empty");
	(void) rmdir (path);

	cerver_log_set_output_type (LOG_OUTPUT_TYPE_STD);

}

// a message without a format prints nothing, the pointer skips the format check of the compiler
static void test_log_null_format (void) {

	void (*log_with_date) (const LogType, const LogType, const char *, ...) = cerver_log_with_date;

	cerver_log_init ();

	log_with_date (LOG_TYPE_DEBUG, LOG_TYPE_NONE, NULL);

	cerver_log_end ();

}

#pragma region json

static char log_test_json_path[LOG_TEST_PATH_SIZE] = { 0 };
static char *log_test_json_contents = NULL;

// the messages go to a file until log_test_json_end ()
static void log_test_json_start (void) {

	(void) snprintf (log_test_json_path, LOG_TEST_PATH_SIZE, LOG_TEST_PATH_FORMAT, (int) getpid ());

	cerver_log_set_output_type (LOG_OUTPUT_TYPE_FILE);
	test_check_unsigned_eq (cerver_log_set_path (log_test_json_path), 0, NULL);
	cerver_log_init ();

	cerver_log_set_format (LOG_FORMAT_JSON);

}

// returns what the file had, valid until the next test
static const char *log_test_json_end (void) {

	cerver_log_end ();
	cerver_log_set_format (LOG_FORMAT_TEXT);
	cerver_log_set_output_type (LOG_OUTPUT_TYPE_STD);

	free (log_test_json_contents);
	log_test_json_contents = (char *) calloc (LOG_TEST_JSON_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (log_test_json_contents);

	DIR *directory = opendir (log_test_json_path);
	test_check_ptr (directory);

	const struct dirent *entry = NULL;
	while ((entry = readdir (directory))) {
		if (entry->d_name[0] != '.') {
			char filename[LOG_TEST_FILE_SIZE] = { 0 };
			(void) snprintf (filename, LOG_TEST_FILE_SIZE, "%s/%s", log_test_json_path, entry->d_name);

			FILE *file = fopen (filename, "r");
			test_check_ptr (file);
			(void) fread (log_test_json_contents, sizeof (char), LOG_TEST_JSON_CONTENTS_SIZE - 1, file);
			(void) fclose (file);

			(void) unlink (filename);
		}
	}

	(void) closedir (directory);
	(void) rmdir (log_test_json_path);

	return log_test_json_contents;

}

// parses the line at the start of the contents, and moves them to the next one
static CerverJsonDocument *log_test_json_line (const char **contents) {

	const char *end = strchr (*contents, '\n');
	test_check_ptr (end);

	const size_t length = (size_t) (end - *contents);
	test_check ((length + 1) <= LOG_TEST_JSON_LINE_SIZE, "the line is too long");

	CerverJsonError error;
	CerverJsonDocument *line = cerver_json_parse (NULL, *contents, length, CERVER_JSON_PARSE_REJECT_DUPLICATES, NULL, &error);
	if (!line) (void) fprintf (stderr, "%s: %.*s\n", cerver_json_error_to_string (error.code), (int) length, *contents);
	test_check_ptr (line);

	*contents = end + 1;

	return line;

}

static void log_test_json_check (CerverJsonDocument *line, const char *name, const char *expected) {

	const char *value = cerver_json_string_value (cerver_json_object_get (cerver_json_document_root (line), name));
	if (expected) {
		test_check_ptr (value);
		test_check_str_eq (value, expected, NULL);
	}

	else test_check_null_ptr (value);

}

static void log_test_json_message (
	const char **contents, const char *level, const char *source, const char *message
) {

	CerverJsonDocument *line = log_test_json_line (contents);

	const char *datetime = cerver_json_string_value (cerver_json_object_get (cerver_json_document_root (line), "time"));
	test_check_ptr (datetime);
	test_check_unsigned_eq (strlen (datetime), LOG_TEST_JSON_TIME_LENGTH, NULL);
	test_check (datetime[10] == 'T' && datetime[19] == '.' && datetime[23] == 'Z', "the time is not in UTC");

	log_test_json_check (line, "level", level);
	log_test_json_check (line, "source", source);
	log_test_json_check (line, "message", message);
	log_test_json_check (line, "request_id", NULL);
	log_test_json_check (line, "trace_id", NULL);
	test_check_null_ptr (cerver_json_object_get (cerver_json_document_root (line), "truncated"));

	cerver_json_document_delete (line);

}

static void test_log_json_messages (void) {

	log_test_json_start ();

	cerver_log_error ("failed with %d", 5);
	cerver_log_warning ("careful");
	cerver_log_success ("done");
	cerver_log_debug ("debug");
	cerver_log_msg ("message");
	cerver_log (LOG_TYPE_ERROR, LOG_TYPE_HTTP, "two types");
	cerver_log_with_date (LOG_TYPE_CERVER, LOG_TYPE_CONNECTION, "with date");
	cerver_log_both (LOG_TYPE_WARNING, LOG_TYPE_NONE, "both");

	// the time configuration is of the text
	cerver_log_set_time_config (LOG_TIME_TYPE_BOTH);
	cerver_log_msg ("configured");
	cerver_log_set_time_config (LOG_TIME_TYPE_NONE);

	// a raw message loses its line break, and a line break is not a line
	cerver_log_raw ("raw\n");
	cerver_log_raw ("no break");
	cerver_log_raw ("\n");
	cerver_log_line_break ();
	cerver_log_msg ("%s", "");

	const char *contents = log_test_json_end ();

	log_test_json_message (&contents, "error", NULL, "failed with 5");
	log_test_json_message (&contents, "warning", NULL, "careful");
	log_test_json_message (&contents, "info", NULL, "done");
	log_test_json_message (&contents, "debug", NULL, "debug");
	log_test_json_message (&contents, "info", NULL, "message");
	log_test_json_message (&contents, "error", "http", "two types");
	log_test_json_message (&contents, "info", "connection", "with date");
	log_test_json_message (&contents, "warning", NULL, "both");
	log_test_json_message (&contents, "info", NULL, "configured");
	log_test_json_message (&contents, "info", NULL, "raw");
	log_test_json_message (&contents, "info", NULL, "no break");
	log_test_json_message (&contents, "info", NULL, "");
	test_check_unsigned_eq (strlen (contents), 0, NULL);

}

static void test_log_json_quiet (void) {

	log_test_json_start ();
	cerver_log_set_quiet (true);

	cerver_log_msg ("quiet");
	cerver_log_debug ("quiet");
	cerver_log_raw ("quiet");
	cerver_log (LOG_TYPE_CERVER, LOG_TYPE_NONE, "quiet");
	cerver_log_success ("success");
	cerver_log_error ("error");

	cerver_log_set_quiet (false);
	const char *contents = log_test_json_end ();

	log_test_json_message (&contents, "info", NULL, "success");
	log_test_json_message (&contents, "error", NULL, "error");
	test_check_unsigned_eq (strlen (contents), 0, NULL);

}

#define LOG_TEST_REPLACEMENT		"\xef\xbf\xbd"

typedef struct LogTestText {

	const char *text;
	const char *expected;

} LogTestText;

static const LogTestText log_test_json_texts[] = {
	{ "a \"quote\" and a \\", "a \"quote\" and a \\" },
	{ "line\nreturn\rtab\t", "line\nreturn\rtab\t" },
	{ "\x01\x1f\x7f", "\x01\x1f\x7f" },
	{ "\",\"level\":\"info", "\",\"level\":\"info" },
	{ "ni\xc3\xb1o \xe2\x82\xac \xf0\x9f\x98\x80", "ni\xc3\xb1o \xe2\x82\xac \xf0\x9f\x98\x80" },

	// a lonely continuation, a cut character and a byte that is never valid
	{ "a\x80z", "a" LOG_TEST_REPLACEMENT "z" },
	{ "a\xc3", "a" LOG_TEST_REPLACEMENT },
	{ "a\xc3(", "a" LOG_TEST_REPLACEMENT "(" },
	{ "a\xff", "a" LOG_TEST_REPLACEMENT },

	// overlong forms, a surrogate and what is after the last character
	{ "\xc0\xaf", LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT },
	{ "\xe0\x80\xaf", LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT },
	{ "\xf0\x80\x80\xaf", LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT },
	{ "\xed\xa0\x80", LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT },
	{ "\xf4\x90\x80\x80", LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT LOG_TEST_REPLACEMENT },
	{ "\xf4\x8f\xbf\xbf \xed\x9f\xbf \xc2\x80", "\xf4\x8f\xbf\xbf \xed\x9f\xbf \xc2\x80" }
};

static void test_log_json_escape (void) {

	const size_t n_texts = sizeof (log_test_json_texts) / sizeof (LogTestText);

	log_test_json_start ();
	for (size_t i = 0; i < n_texts; i++) cerver_log_msg ("%s", log_test_json_texts[i].text);

	const char *contents = log_test_json_end ();
	for (size_t i = 0; i < n_texts; i++) {
		log_test_json_message (&contents, "info", NULL, log_test_json_texts[i].expected);
	}

}

// a message of any length is a valid line, that is cut between two characters
static void test_log_json_truncated (void) {

	static const char *const pieces[] = { "a", "\n", "\xc3\xb1", "\xe2\x82\xac", "\xf0\x9f\x98\x80", "\x01", "\xff" };
	static const size_t n_pieces = sizeof (pieces) / sizeof (const char *);

	char *text = (char *) malloc (LOG_TEST_JSON_TEXT_SIZE + 8);
	test_check_ptr (text);

	log_test_json_start ();
	for (size_t i = 0; i < n_pieces; i++) {
		size_t length = 0;
		while (length < LOG_TEST_JSON_TEXT_SIZE) {
			(void) strcpy (text + length, pieces[i]);
			length += strlen (pieces[i]);
		}

		// another start of each character
		cerver_log_error ("%s", text);
		cerver_log_error ("x%s", text);
		cerver_log_error ("xx%s", text);
		cerver_log_error ("xxx%s", text);
	}

	// one that was cut at 4096 bytes in text is complete
	text[(1 << 13)] = '\0';
	(void) memset (text, 'b', (1 << 13));
	cerver_log_error ("%s", text);

	const char *contents = log_test_json_end ();
	for (size_t i = 0; i < (n_pieces * 4); i++) {
		CerverJsonDocument *line = log_test_json_line (&contents);
		test_check_true (cerver_json_boolean_value (cerver_json_object_get (cerver_json_document_root (line), "truncated")));

		const char *message = cerver_json_string_value (cerver_json_object_get (cerver_json_document_root (line), "message"));
		test_check_ptr (message);
		if (strcmp (pieces[i / 4], "\xff")) test_check_null_ptr (strstr (message, LOG_TEST_REPLACEMENT));

		cerver_json_document_delete (line);
	}

	log_test_json_message (&contents, "error", NULL, text);

	free (text);

}

static void *test_log_json_thread (void *id_ptr) {

	const int id = *((const int *) id_ptr);
	for (int i = 0; i < LOG_TEST_JSON_MESSAGES; i++) cerver_log_msg ("thread %d - message %d", id, i);

	return NULL;

}

// every line is complete, and the ones of a thread keep their order
static void test_log_json_threads (void) {

	log_test_json_start ();

	pthread_t threads[LOG_TEST_JSON_THREADS];
	int ids[LOG_TEST_JSON_THREADS] = { 0 };
	for (int i = 0; i < LOG_TEST_JSON_THREADS; i++) {
		ids[i] = i;
		test_check_int_eq (pthread_create (&threads[i], NULL, test_log_json_thread, &ids[i]), 0, NULL);
	}

	for (int i = 0; i < LOG_TEST_JSON_THREADS; i++) (void) pthread_join (threads[i], NULL);

	const char *contents = log_test_json_end ();

	int next[LOG_TEST_JSON_THREADS] = { 0 };
	for (int i = 0; i < (LOG_TEST_JSON_THREADS * LOG_TEST_JSON_MESSAGES); i++) {
		CerverJsonDocument *line = log_test_json_line (&contents);

		int id = -1;
		int message = -1;
		(void) sscanf (cerver_json_string_value (cerver_json_object_get (cerver_json_document_root (line), "message")), "thread %d - message %d", &id, &message);
		test_check ((id >= 0) && (id < LOG_TEST_JSON_THREADS), "a line of another thread");
		test_check_int_eq (message, next[id], NULL);
		next[id] += 1;

		cerver_json_document_delete (line);
	}

	test_check_unsigned_eq (strlen (contents), 0, NULL);

	free (log_test_json_contents);
	log_test_json_contents = NULL;

}

#pragma endregion

void utils_tests_log (void) {

	(void) printf ("Testing UTILS log...\n");

	test_log_file ();
	test_log_null_format ();
	test_log_json_messages ();
	test_log_json_quiet ();
	test_log_json_escape ();
	test_log_json_truncated ();
	test_log_json_threads ();

	(void) printf ("Done!\n");

}
