#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/collections/arena.h>

#include <cerver/http/core/http.h>
#include <cerver/http/requests/multipart.h>

#include "../../test.h"

static void test_http_multi_part_fields (MultiPart *mpart) {

	test_check_unsigned_eq (mpart->type, MULTI_PART_TYPE_NONE, NULL);

	test_check_unsigned_eq (mpart->next_header, MULTI_PART_HEADER_INVALID, NULL);
	for (u8 i = 0; i < MULTI_PART_HEADERS_SIZE; i++) {
		test_check_int_eq (mpart->headers[i].len, 0, NULL);
		test_check_int_eq (mpart->headers[i].size, 0, NULL);
		test_check_null_ptr (mpart->headers[i].value);
	}

	test_check_int_eq (mpart->temp_header.len, 0, NULL);
	test_check_str_empty (mpart->temp_header.value);

	test_check_ptr (mpart->params);

	test_check_null_ptr (mpart->name);

	test_check_int_eq (mpart->filename_len, 0, NULL);
	test_check_int_eq (mpart->filename_size, 0, NULL);
	test_check_null_ptr (mpart->filename);
	test_check_str_empty (http_multi_part_get_filename (mpart));

	test_check_int_eq (mpart->generated_filename_len, 0, NULL);
	test_check_str_empty (mpart->generated_filename);

	test_check_int_eq (mpart->fd, -1, NULL);
	test_check_unsigned_eq (mpart->n_reads, 0, NULL);
	test_check_unsigned_eq (mpart->total_wrote, 0, NULL);

	test_check_int_eq (mpart->saved_filename_len, 0, NULL);
	test_check_str_empty (mpart->saved_filename);

	test_check_false (mpart->moved_file);

	test_check_int_eq (mpart->value_len, 0, NULL);
	test_check_int_eq (mpart->value_size, 0, NULL);
	test_check_null_ptr (mpart->value);
	test_check_str_empty (http_multi_part_get_value (mpart));

}

// the arena where a test puts the texts of its parts, like the one of a request
#define TEST_MULTI_PART_ARENA_CHUNK			(1 << 12)

static Arena *test_multi_part_arena (void) {

	Arena *arena = arena_create (TEST_MULTI_PART_ARENA_CHUNK);
	test_check_ptr (arena);

	return arena;

}

static void test_multi_part_set_filename (Arena *arena, MultiPart *mpart, const char *filename) {

	test_check_unsigned_eq (
		http_multi_part_text_append (
			arena, &mpart->filename, &mpart->filename_len, &mpart->filename_size, filename, strlen (filename)
		),
		0, NULL
	);

}

static void test_multi_part_set_value (Arena *arena, MultiPart *mpart, const char *value) {

	test_check_unsigned_eq (
		http_multi_part_text_append (
			arena, &mpart->value, &mpart->value_len, &mpart->value_size, value, strlen (value)
		),
		0, NULL
	);

}

static MultiPart *test_http_multi_part_new (void) {

	MultiPart *mpart = (MultiPart *) http_multi_part_new ();

	test_check_ptr (mpart);

	test_http_multi_part_fields (mpart);

	return mpart;

}

static void test_http_multi_part_create (void) {

	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	test_check_unsigned_eq (http_multi_part_get_type (mpart), MULTI_PART_TYPE_NONE, NULL);

	test_check_false (http_multi_part_is_file (mpart));
	test_check_false (http_multi_part_is_value (mpart));

	test_check_null_ptr (http_multi_part_get_name (mpart));

	test_check_ptr (http_multi_part_get_filename (mpart));
	test_check_str_empty (http_multi_part_get_filename (mpart));
	test_check_int_eq (http_multi_part_get_filename_len (mpart), 0, NULL);

	test_check_ptr (http_multi_part_get_generated_filename (mpart));
	test_check_str_empty (http_multi_part_get_generated_filename (mpart));
	test_check_int_eq (http_multi_part_get_generated_filename_len (mpart), 0, NULL);

	test_check_int_eq (http_multi_part_get_n_reads (mpart), 0, NULL);
	test_check_int_eq (http_multi_part_get_total_wrote (mpart), 0, NULL);

	test_check_ptr (http_multi_part_get_saved_filename (mpart));
	test_check_str_empty (http_multi_part_get_saved_filename (mpart));
	test_check_int_eq (http_multi_part_get_saved_filename_len (mpart), 0, NULL);

	test_check_false (http_multi_part_get_moved_file (mpart));

	test_check_ptr (http_multi_part_get_value (mpart));
	test_check_str_empty (http_multi_part_get_value (mpart));
	test_check_int_eq (http_multi_part_get_value_len (mpart), 0, NULL);

	http_multi_part_delete (mpart);

}

static void test_http_multi_part_is_not_empty (void) {

	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	test_check_false (http_multi_part_is_not_empty (mpart));

	http_multi_part_delete (mpart);

}

static void test_http_multi_part_get_type (void) {

	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	test_check_int_eq (http_multi_part_get_type (mpart), MULTI_PART_TYPE_NONE, NULL);

	http_multi_part_delete (mpart);

}

static void test_http_multi_part_is_file (void) {

	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	mpart->type = MULTI_PART_TYPE_FILE;

	test_check_true (http_multi_part_is_file (mpart));

	http_multi_part_delete (mpart);

}

static void test_http_multi_part_is_value (void) {

	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	mpart->type = MULTI_PART_TYPE_VALUE;

	test_check_true (http_multi_part_is_value (mpart));

	http_multi_part_delete (mpart);

}

static void test_http_multi_part_get_filename (void) {

	const char *filename = "file";

	Arena *arena = test_multi_part_arena ();
	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	mpart->type = MULTI_PART_TYPE_FILE;

	test_multi_part_set_filename (arena, mpart, filename);

	test_check_str_eq (http_multi_part_get_filename (mpart), filename, NULL);

	test_check_int_eq (http_multi_part_get_filename_len (mpart), (int) strlen (filename), NULL);

	test_check_true (http_multi_part_is_not_empty (mpart));

	http_multi_part_delete (mpart);
	arena_delete (arena);

}

static void test_http_multi_part_set_generated_filename (void) {

	static const char *path = "/var/uploads";
	static const char *filename = "test-file.png";

	char buffer[HTTP_MULTI_PART_GENERATED_FILENAME_SIZE] = { 0 };
	int len = snprintf (buffer, HTTP_MULTI_PART_GENERATED_FILENAME_SIZE, "%s/%s", path, filename);

	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	mpart->type = MULTI_PART_TYPE_FILE;

	http_multi_part_set_generated_filename (mpart, "%s/%s", path, filename);

	test_check_str_eq (http_multi_part_get_generated_filename (mpart), buffer, NULL);

	test_check_int_eq (http_multi_part_get_generated_filename_len (mpart), len, NULL);

	// generated filename is not taken into account for this check
	// test_check_true (http_multi_part_is_not_empty (mpart));

	http_multi_part_delete (mpart);

}

// a generated filename that does not fit is truncated and its length is the one that was kept
static void test_http_multi_part_set_generated_filename_truncated (void) {

	char long_filename[HTTP_MULTI_PART_GENERATED_FILENAME_SIZE * 2] = { 0 };
	(void) memset (long_filename, 'a', sizeof (long_filename) - 1);

	MultiPart *mpart = test_http_multi_part_new ();
	test_check_ptr (mpart);

	http_multi_part_set_generated_filename (mpart, "%s", long_filename);

	test_check_int_eq (
		http_multi_part_get_generated_filename_len (mpart),
		(int) strlen (http_multi_part_get_generated_filename (mpart)),
		"the length of a truncated generated filename is not the one that was kept"
	);

	http_multi_part_delete (mpart);

}

static void test_http_multi_part_get_n_reads (void) {

	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	test_check_int_eq (http_multi_part_get_n_reads (mpart), 0, NULL);

	http_multi_part_delete (mpart);

}

static void test_http_multi_part_get_total_wrote (void) {

	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	test_check_int_eq (http_multi_part_get_total_wrote (mpart), 0, NULL);

	http_multi_part_delete (mpart);

}

static void test_http_multi_part_get_value (void) {

	static const char *value = "hola";

	Arena *arena = test_multi_part_arena ();
	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	mpart->type = MULTI_PART_TYPE_VALUE;

	test_multi_part_set_value (arena, mpart, value);

	test_check_str_eq (http_multi_part_get_value (mpart), value, NULL);

	test_check_int_eq (http_multi_part_get_value_len (mpart), (int) strlen (value), NULL);

	test_check_true (http_multi_part_is_not_empty (mpart));

	http_multi_part_delete (mpart);
	arena_delete (arena);

}

static void test_http_multi_part_reset (void) {

	static const char *path = "/var/uploads";
	static const char *filename = "test-file.png";

	char buffer[HTTP_MULTI_PART_GENERATED_FILENAME_SIZE] = { 0 };
	(void) snprintf (buffer, HTTP_MULTI_PART_GENERATED_FILENAME_SIZE, "%s/%s", path, filename);

	static const char *value = "hola";

	Arena *arena = test_multi_part_arena ();
	MultiPart *mpart = test_http_multi_part_new ();

	test_check_ptr (mpart);

	test_multi_part_set_filename (arena, mpart, filename);

	http_multi_part_set_generated_filename (mpart, "%s/%s", path, filename);

	test_multi_part_set_value (arena, mpart, value);

	http_multi_part_reset (mpart);

	test_check_false (http_multi_part_is_not_empty (mpart));

	// check individual fields
	test_http_multi_part_fields (mpart);

	http_multi_part_delete (mpart);
	arena_delete (arena);

}

// a text of a part grows in its arena: the whole bytes, longer than the 256 of the buffers of the 3.0b-15,
// added in pieces, with its '\0'
#define TEST_MULTI_PART_LONG_TEXT			(1 << 10)
#define TEST_MULTI_PART_PIECE				100
#define TEST_MULTI_PART_FIRST_LETTER		'a'
#define TEST_MULTI_PART_LETTERS				26

static void test_http_multi_part_text_append_long (void) {

	char long_value[TEST_MULTI_PART_LONG_TEXT + 1] = { 0 };
	for (size_t idx = 0; idx < TEST_MULTI_PART_LONG_TEXT; idx++) {
		long_value[idx] = (char) (TEST_MULTI_PART_FIRST_LETTER + (idx % TEST_MULTI_PART_LETTERS));
	}

	Arena *arena = test_multi_part_arena ();
	MultiPart *mpart = test_http_multi_part_new ();

	mpart->type = MULTI_PART_TYPE_VALUE;

	for (size_t offset = 0; offset < TEST_MULTI_PART_LONG_TEXT; offset += TEST_MULTI_PART_PIECE) {
		const size_t left = TEST_MULTI_PART_LONG_TEXT - offset;

		test_check_unsigned_eq (
			http_multi_part_text_append (
				arena, &mpart->value, &mpart->value_len, &mpart->value_size,
				long_value + offset, (left < TEST_MULTI_PART_PIECE) ? left : TEST_MULTI_PART_PIECE
			),
			0, NULL
		);
	}

	test_check_int_eq (http_multi_part_get_value_len (mpart), TEST_MULTI_PART_LONG_TEXT, NULL);
	test_check_str_eq (http_multi_part_get_value (mpart), long_value, NULL);
	test_check (mpart->value_size > mpart->value_len, "a text has no room for its terminator");

	http_multi_part_delete (mpart);
	arena_delete (arena);

}

// without an arena a text does not change
static void test_http_multi_part_text_append_no_arena (void) {

	static const char *value = "hola";

	MultiPart *mpart = test_http_multi_part_new ();

	test_check_unsigned_eq (
		http_multi_part_text_append (
			NULL, &mpart->value, &mpart->value_len, &mpart->value_size, value, strlen (value)
		),
		1, NULL
	);

	test_check_null_ptr (mpart->value);
	test_check_int_eq (mpart->value_len, 0, NULL);

	http_multi_part_delete (mpart);

}

void http_tests_multiparts (void) {

	(void) printf ("Testing HTTP multi-parts...\n");

	test_http_multi_part_create ();

	test_http_multi_part_is_not_empty ();

	test_http_multi_part_get_type ();
	test_http_multi_part_is_file ();
	test_http_multi_part_is_value ();

	test_http_multi_part_get_filename ();
	test_http_multi_part_set_generated_filename ();
	test_http_multi_part_set_generated_filename_truncated ();
	test_http_multi_part_get_n_reads ();
	test_http_multi_part_get_total_wrote ();
	// test_http_multi_part_get_saved_filename ();
	test_http_multi_part_get_value ();

	test_http_multi_part_reset ();

	test_http_multi_part_text_append_long ();
	test_http_multi_part_text_append_no_arena ();

	(void) printf ("Done!\n");

}
