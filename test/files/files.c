#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <dirent.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/client/requests.h>
#include <cerver/connection/connection.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/files/cerver.h>
#include <cerver/files/files.h>
#include <cerver/files/images.h>
#include <cerver/files/receive.h>
#include <cerver/files/send.h>
#include <cerver/handler/receive.h>
#include <cerver/network/network.h>
#include <cerver/network/socket.h>
#include <cerver/packets/packets.h>

#include <cerver/utils/utils.h>

#include "../test.h"

static const char *sanitize_complete_one = { "hola/adios/1234567890-hola.png" };
static const char *sanitize_complete_two = { "1234567890-hola/adios/hola.png.res" };
static const char *sanitize_complete_three = { "12345!67`890-ho#la@/ad$^ios&/h*o)l)a.p+=ng.res" };

static const char *png_extension = { "png" };
static const char *jpg_extension = { "jpg" };
static const char *jpeg_extension = { "jpeg" };

static const char *jpg_file_small = { "test.jpg" };
static const char *jpg_file_complete = { "/home/ermiry/Pictures/test.jpg" };
static const char *jpg_file_bad = { "test" };
static const char *jpg_file_wrong = { "/home/ermiry/Pictures/test" };

static const char *jpeg_file_small = { "test.jpeg" };
static const char *jpeg_file_complete = { "/home/ermiry/Pictures/test.jpeg" };
static const char *jpeg_file_bad = { "test" };
static const char *jpeg_file_wrong = { "/home/ermiry/Pictures/test" };

static const char *png_file_small = { "test.png" };
static const char *png_file_complete = { "/home/ermiry/Pictures/test.png" };
static const char *png_file_bad = { "test" };
static const char *png_file_wrong = { "/home/ermiry/Pictures/test" };

static const char *test_string = { "This is a test file" };
static const char *less_test_string = { "This is a test" };

#pragma region main

static void test_files_sanitize_complete_filename (void) {

	char buffer[FILENAME_DEFAULT_SIZE] = { 0 };

	(void) strncpy (buffer, sanitize_complete_one, FILENAME_DEFAULT_SIZE - 1);
	files_sanitize_complete_filename (buffer);
	test_check_str_eq (buffer, sanitize_complete_one, NULL);
	
	(void) strncpy (buffer, sanitize_complete_two, FILENAME_DEFAULT_SIZE - 1);
	files_sanitize_complete_filename (buffer);
	test_check_str_eq (buffer, sanitize_complete_two, NULL);

	(void) strncpy (buffer, sanitize_complete_three, FILENAME_DEFAULT_SIZE - 1);
	files_sanitize_complete_filename (buffer);
	test_check_str_eq (buffer, sanitize_complete_two, NULL);

}

// the same name in NFC (one character for the accent) and in NFD (a letter and its combining accent)
#define SANITIZE_NFC_NAME				"analcoh\xc3\xb3licos.txt"
#define SANITIZE_NFD_NAME				"analcoho\xcc\x81licos.txt"

typedef struct SanitizeCase {

	const char *name;
	const char *sanitized;

} SanitizeCase;

// the bytes are removed, not replaced, so different names can end up the same, or empty
static const SanitizeCase sanitize_cases[] = {
	{ SANITIZE_NFC_NAME, "analcohlicos.txt" },
	{ SANITIZE_NFD_NAME, "analcoholicos.txt" },
	{ "a b.txt", "ab.txt" },
	{ "ab.txt", "ab.txt" },
	{ "a\tb\n.txt", "ab.txt" },
	{ "r\xc3\xa9sum\xc3\xa9 (1).pdf", "rsum1.pdf" },
	{ "a;b,c=d\"e'f.txt", "abcdef.txt" },
	{ "../etc/passwd", "..etcpasswd" },
	{ "\xc3\xb1\xc3\xb3", "" },
	{ "Image_2-final.PNG", "Image_2-final.PNG" }
};

static void test_files_sanitize_bytes (void) {

	char buffer[FILENAME_DEFAULT_SIZE] = { 0 };

	const size_t count = sizeof (sanitize_cases) / sizeof (sanitize_cases[0]);
	for (size_t i = 0; i < count; i++) {
		(void) memset (buffer, 0, FILENAME_DEFAULT_SIZE);
		(void) strncpy (buffer, sanitize_cases[i].name, FILENAME_DEFAULT_SIZE - 1);
		files_sanitize_filename (buffer);
		test_check_str_eq (buffer, sanitize_cases[i].sanitized, NULL);
	}

	// the complete one keeps the '/', so a path with "../" keeps it
	(void) strncpy (buffer, "../a b/\xc3\xb3.txt", FILENAME_DEFAULT_SIZE - 1);
	files_sanitize_complete_filename (buffer);
	test_check_str_eq (buffer, "../ab/.txt", NULL);

	files_sanitize_filename (NULL);
	files_sanitize_complete_filename (NULL);

}

#define SANITIZE_PARITY_ROUNDS			4096
#define SANITIZE_PARITY_SIZE			64
#define SANITIZE_BYTES					256
#define SANITIZE_LONG_SIZE				(1 << 20)
#define SANITIZE_LONG_SECONDS			2

// the sanitize until the 1.9.5: it moves the rest of the name for each byte that it removes
static void files_sanitize_quadratic (char *filename, const bool keep_separators) {

	for (int i = 0, j; filename[i] != '\0'; ++i) {
		while (
			!(filename[i] >= 'a' && filename[i] <= 'z') && !(filename[i] >= 'A' && filename[i] <= 'Z')
			&& !(filename[i] >= 48 && filename[i] <= 57)
			&& !(keep_separators && (filename[i] == '/'))
			&& !(filename[i] == '-') && !(filename[i] == '_') && !(filename[i] == '.')
			&& !(filename[i] == '\0')
		) {
			for (j = i; filename[j] != '\0'; ++j) {
				filename[j] = filename[j + 1];
			}

			filename[j] = '\0';
		}
	}

	c_string_remove_spaces (filename);

}

static void files_sanitize_check_parity (const char *name) {

	char expected[SANITIZE_BYTES] = { 0 };
	char actual[SANITIZE_BYTES] = { 0 };

	(void) snprintf (expected, SANITIZE_BYTES, "%s", name);
	(void) snprintf (actual, SANITIZE_BYTES, "%s", name);
	files_sanitize_quadratic (expected, false);
	files_sanitize_filename (actual);
	test_check_str_eq (actual, expected, NULL);

	(void) snprintf (expected, SANITIZE_BYTES, "%s", name);
	(void) snprintf (actual, SANITIZE_BYTES, "%s", name);
	files_sanitize_quadratic (expected, true);
	files_sanitize_complete_filename (actual);
	test_check_str_eq (actual, expected, NULL);

}

// the sanitize in one pass keeps the same bytes as the one before it
static void test_files_sanitize_parity (void) {

	char name[SANITIZE_BYTES] = { 0 };

	for (unsigned int byte = 1; byte < SANITIZE_BYTES; byte++) name[byte - 1] = (char) byte;
	files_sanitize_check_parity (name);

	unsigned int seed = 1;
	for (unsigned int round = 0; round < SANITIZE_PARITY_ROUNDS; round++) {
		const unsigned int len = (unsigned int) rand_r (&seed) % SANITIZE_PARITY_SIZE;
		for (unsigned int i = 0; i < len; i++) {
			name[i] = (char) (1 + (rand_r (&seed) % (SANITIZE_BYTES - 1)));
		}

		name[len] = '\0';
		files_sanitize_check_parity (name);
	}

}

// a long name without any clean byte took minutes
static void test_files_sanitize_long (void) {

	char *name = (char *) malloc (SANITIZE_LONG_SIZE + 1);
	test_check_ptr (name);

	(void) memset (name, ' ', SANITIZE_LONG_SIZE);
	name[SANITIZE_LONG_SIZE - 1] = 'a';
	name[SANITIZE_LONG_SIZE] = '\0';

	struct timespec start, end;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);
	files_sanitize_filename (name);
	(void) clock_gettime (CLOCK_MONOTONIC, &end);

	test_check_str_eq (name, "a", NULL);
	test_check (
		(end.tv_sec - start.tv_sec) < (SANITIZE_LONG_SECONDS * test_time_scale ()),
		"the sanitize of a long name is not linear"
	);

	free (name);

}

static void test_files_create_dir (void) {

	(void) files_remove_recursive ("hola");

	test_check_unsigned_eq (files_create_dir ("hola", 0777), 0, NULL);
	test_check_true (file_exists ("hola"));

	// a directory that exists is a success, a path that exists and is not a directory is not
	test_check_unsigned_eq (files_create_dir ("test", 0777), 0, "an existing directory was an error");
	test_check_true (file_exists ("test"));

	test_check_unsigned_eq (files_create_dir ("./test/data/test.txt", 0777), 1, NULL);

}

#define FILES_RECURSIVE_DIR_THREADS			8
#define FILES_RECURSIVE_DIR_ROUNDS			64
#define FILES_RECURSIVE_DIR_RACE_PATH		"hola/race/one/two/three"
#define FILES_RECURSIVE_DIR_LONG_SIZE		(DIRNAME_DEFAULT_SIZE * 2)
#define FILES_RECURSIVE_DIR_COMPONENT		200
#define FILES_RECURSIVE_DIR_LONG_ROOT		"/tmp/cerver-recursive"

static pthread_barrier_t files_recursive_dir_barrier;

static void *files_recursive_dir_race (void *result) {

	(void) pthread_barrier_wait (&files_recursive_dir_barrier);

	*(unsigned int *) result = files_create_recursive_dir (
		FILES_RECURSIVE_DIR_RACE_PATH, 0777
	);

	return NULL;

}

// the threads create the same path at the same time,
// a directory that another thread created first is not an error
static void test_files_create_recursive_dir_race (void) {

	pthread_t threads[FILES_RECURSIVE_DIR_THREADS] = { 0 };
	unsigned int results[FILES_RECURSIVE_DIR_THREADS] = { 0 };

	for (unsigned int round = 0; round < FILES_RECURSIVE_DIR_ROUNDS; round++) {
		(void) files_remove_recursive ("hola");

		test_check_int_eq (
			pthread_barrier_init (&files_recursive_dir_barrier, NULL, FILES_RECURSIVE_DIR_THREADS),
			0, NULL
		);

		for (unsigned int i = 0; i < FILES_RECURSIVE_DIR_THREADS; i++) {
			results[i] = 1;
			test_check_int_eq (
				pthread_create (&threads[i], NULL, files_recursive_dir_race, &results[i]), 0, NULL
			);
		}

		for (unsigned int i = 0; i < FILES_RECURSIVE_DIR_THREADS; i++) {
			(void) pthread_join (threads[i], NULL);
			test_check_unsigned_eq (results[i], 0, NULL);
		}

		(void) pthread_barrier_destroy (&files_recursive_dir_barrier);

		test_check_true (file_exists (FILES_RECURSIVE_DIR_RACE_PATH));
	}

	test_check_unsigned_eq (files_remove_recursive ("hola"), 0, NULL);

}

// a path that does not fit is an error and nothing is created,
// neither its truncated prefix
static void test_files_create_recursive_dir_long (void) {

	char path[FILES_RECURSIVE_DIR_LONG_SIZE] = { 0 };

	// in /tmp, so the absolute path is not longer than the one of the file system of the tree
	(void) files_remove_recursive (FILES_RECURSIVE_DIR_LONG_ROOT);

	// components shorter than NAME_MAX, the path ends with a slash
	for (size_t i = 0; i < (sizeof (path) - 1); i++) {
		path[i] = ((i % FILES_RECURSIVE_DIR_COMPONENT) == (FILES_RECURSIVE_DIR_COMPONENT - 1)) ? '/' : 'a';
	}

	(void) memcpy (path, FILES_RECURSIVE_DIR_LONG_ROOT "/", strlen (FILES_RECURSIVE_DIR_LONG_ROOT "/"));
	path[sizeof (path) - 2] = '/';

	test_check_unsigned_eq (files_create_recursive_dir (path, 0777), 1, NULL);
	test_check_false (file_exists (FILES_RECURSIVE_DIR_LONG_ROOT));

	// a path of DIRNAME_DEFAULT_SIZE does not fit with its NUL
	path[DIRNAME_DEFAULT_SIZE] = '\0';
	test_check_unsigned_eq (files_create_recursive_dir (path, 0777), 1, NULL);
	test_check_false (file_exists (FILES_RECURSIVE_DIR_LONG_ROOT));

	path[DIRNAME_DEFAULT_SIZE - 1] = '\0';
	test_check_unsigned_eq (files_create_recursive_dir (path, 0777), 0, NULL);
	test_check_true (file_exists (path));

	test_check_unsigned_eq (files_remove_recursive (FILES_RECURSIVE_DIR_LONG_ROOT), 0, NULL);

}

static void test_files_create_recursive_dir (void) {

	(void) files_remove_recursive ("hola");

	test_check_unsigned_eq (files_create_recursive_dir ("hola", 0777), 0, NULL);
	test_check_true (file_exists ("hola"));

	test_check_unsigned_eq (files_create_recursive_dir ("hola/adios/hola", 0777), 0, NULL);
	test_check_true (file_exists ("hola/adios/hola"));

	// a directory that exists, with and without its trailing slash
	test_check_unsigned_eq (files_create_recursive_dir ("hola/adios", 0777), 0, NULL);
	test_check_unsigned_eq (files_create_recursive_dir ("hola/adios/", 0777), 0, NULL);
	test_check_unsigned_eq (files_create_recursive_dir ("hola//adios///nueva/", 0777), 0, NULL);
	test_check_true (file_exists ("hola/adios/nueva"));

	// a file in the path is not a directory
	FILE *file = fopen ("hola/archivo", "w");
	test_check_ptr (file);
	test_check_int_gt (fputs (test_string, file), -1);
	const int closed = fclose (file);
	test_check_int_eq (closed, 0, NULL);

	test_check_unsigned_eq (files_create_recursive_dir ("hola/archivo", 0777), 1, NULL);
	test_check_unsigned_eq (files_create_recursive_dir ("hola/archivo/dentro", 0777), 1, NULL);
	test_check_false (file_exists ("hola/archivo/dentro"));

	test_check_unsigned_eq (files_remove_recursive ("hola"), 0, NULL);
	test_check_false (file_exists ("hola"));

	test_check_unsigned_eq (files_create_recursive_dir (NULL, 0777), 1, NULL);
	test_check_unsigned_eq (files_create_recursive_dir ("", 0777), 1, NULL);
	test_check_unsigned_eq (files_create_recursive_dir ("/", 0777), 0, NULL);

	test_files_create_recursive_dir_long ();
	test_files_create_recursive_dir_race ();

}

static void test_files_get_file_extension_reference_jpg (void) {

	unsigned int ext_len = 0;
	test_check_str_eq (files_get_file_extension_reference (jpg_file_small, &ext_len), jpg_extension, NULL);
	test_check_unsigned_eq (ext_len, strlen (jpg_extension), NULL);

	ext_len = 0;
	test_check_str_eq (files_get_file_extension_reference (jpg_file_complete, &ext_len), jpg_extension, NULL);
	test_check_unsigned_eq (ext_len, strlen (jpg_extension), NULL);

	ext_len = 0;
	test_check_null_ptr (files_get_file_extension_reference (jpg_file_bad, &ext_len));
	test_check_unsigned_eq (ext_len, 0, NULL);

	ext_len = 0;
	test_check_null_ptr (files_get_file_extension_reference (jpg_file_wrong, &ext_len));
	test_check_unsigned_eq (ext_len, 0, NULL);

}

static void test_files_get_file_extension_reference_jpeg (void) {

	unsigned int ext_len = 0;
	test_check_str_eq (files_get_file_extension_reference (jpeg_file_small, &ext_len), jpeg_extension, NULL);
	test_check_unsigned_eq (ext_len, strlen (jpeg_extension), NULL);

	ext_len = 0;
	test_check_str_eq (files_get_file_extension_reference (jpeg_file_complete, &ext_len), jpeg_extension, NULL);
	test_check_unsigned_eq (ext_len, strlen (jpeg_extension), NULL);

	ext_len = 0;
	test_check_null_ptr (files_get_file_extension_reference (jpeg_file_bad, &ext_len));
	test_check_unsigned_eq (ext_len, 0, NULL);

	ext_len = 0;
	test_check_null_ptr (files_get_file_extension_reference (jpeg_file_wrong, &ext_len));
	test_check_unsigned_eq (ext_len, 0, NULL);

}

static void test_files_get_file_extension_reference_png (void) {

	unsigned int ext_len = 0;
	test_check_str_eq (files_get_file_extension_reference (png_file_small, &ext_len), png_extension, NULL);
	test_check_unsigned_eq (ext_len, strlen (png_extension), NULL);

	ext_len = 0;
	test_check_str_eq (files_get_file_extension_reference (png_file_complete, &ext_len), png_extension, NULL);
	test_check_unsigned_eq (ext_len, strlen (png_extension), NULL);

	ext_len = 0;
	test_check_null_ptr (files_get_file_extension_reference (png_file_bad, &ext_len));
	test_check_unsigned_eq (ext_len, 0, NULL);

	ext_len = 0;
	test_check_null_ptr (files_get_file_extension_reference (png_file_wrong, &ext_len));
	test_check_unsigned_eq (ext_len, 0, NULL);

}

#define FILES_TEST_STALE_LENGTH			7

// the length is set (it was added to the value it had), it can be NULL (it crashed),
// and a name that ends with '.' has no extension (it returned an empty one)
static void test_files_get_file_extension_reference_edges (void) {

	unsigned int ext_len = FILES_TEST_STALE_LENGTH;
	test_check_str_eq (files_get_file_extension_reference (png_file_small, &ext_len), png_extension, NULL);
	test_check_unsigned_eq (ext_len, strlen (png_extension), "the length was added to its old value");

	test_check_str_eq (files_get_file_extension_reference (png_file_small, NULL), png_extension, NULL);

	ext_len = FILES_TEST_STALE_LENGTH;
	test_check_null_ptr (files_get_file_extension_reference ("image.", &ext_len));
	test_check_unsigned_eq (ext_len, 0, NULL);

}

static void test_files_get_file_extension_reference (void) {

	test_files_get_file_extension_reference_jpg ();
	test_files_get_file_extension_reference_jpeg ();
	test_files_get_file_extension_reference_png ();
	test_files_get_file_extension_reference_edges ();

}

static void test_file_read_text (void) {

	size_t file_size = 0;
	char *file_contents = file_read ("./test/data/test.txt", &file_size);

	test_check_ptr (file_contents);
	test_check_unsigned_eq (file_size, strlen (test_string), NULL);
	test_check_str_eq (file_contents, test_string, NULL);

	free (file_contents);

}

static void test_file_read_json (void)  {

	size_t file_size = 0;
	char *file_contents = file_read ("./test/data/small.json", &file_size);

	test_check_ptr (file_contents);
	
	(void) printf ("\n/%s/\n\n", file_contents);

	free (file_contents);

}

// the size is the bytes that were read: a directory is opened but nothing is read from it
static void test_file_read_size (void) {

	size_t file_size = 0;
	char *file_contents = file_read ("./test/data", &file_size);

	test_check_unsigned_eq (file_size, 0, "the size of a read is not the bytes that were read");

	free (file_contents);

	file_contents = file_read ("./test/data/test.txt", NULL);
	test_check_ptr (file_contents);
	test_check_str_eq (file_contents, test_string, NULL);

	free (file_contents);

}

static void test_file_read (void) {

	test_file_read_text ();

	test_file_read_json ();

	test_file_read_size ();

}

static void test_file_n_read_less_text (void) {

	size_t n_read = 0;
	char *file_contents = file_n_read ("./test/data/test.txt", 14, &n_read);

	test_check_ptr (file_contents);
	test_check_unsigned_eq (n_read, strlen (less_test_string), NULL);
	test_check_str_eq (file_contents, less_test_string, NULL);

	free (file_contents);

}

static void test_file_n_read_more_text (void) {

	size_t n_read = 0;
	char *file_contents = file_n_read ("./test/data/test.txt", 128, &n_read);

	test_check_ptr (file_contents);
	test_check_unsigned_eq (n_read, strlen (test_string), NULL);
	test_check_str_eq (file_contents, test_string, NULL);

	free (file_contents);

}

// the bytes that were read replace what n_read had, they are not added to it
static void test_file_n_read_count (void) {

	size_t n_read = strlen (test_string);
	char *file_contents = file_n_read ("./test/data/test.txt", strlen (less_test_string), &n_read);

	test_check_ptr (file_contents);
	test_check_unsigned_eq (n_read, strlen (less_test_string), "the bytes that were read were added to n_read");

	free (file_contents);

	file_contents = file_n_read ("./test/data/test.txt", strlen (less_test_string), NULL);
	test_check_ptr (file_contents);
	test_check_str_eq (file_contents, less_test_string, NULL);

	free (file_contents);

}

static void test_file_n_read (void) {

	test_file_n_read_less_text ();

	test_file_n_read_more_text ();

	test_file_n_read_count ();

}

#pragma endregion

#pragma region images

static const char *bmp_type = { "BMP" };
static const char *gif_type = { "GIF" };
static const char *png_type = { "PNG" };
static const char *jpeg_type = { "JPEG" };
static const char *other_type = { "None" };

static void test_files_image_type_to_string (void) {

	test_check_str_eq (files_image_type_to_string (IMAGE_TYPE_NONE), other_type, NULL);

	test_check_str_eq (files_image_type_to_string (IMAGE_TYPE_PNG), png_type, NULL);
	test_check_str_eq (files_image_type_to_string (IMAGE_TYPE_JPEG), jpeg_type, NULL);
	test_check_str_eq (files_image_type_to_string (IMAGE_TYPE_GIF), gif_type, NULL);
	test_check_str_eq (files_image_type_to_string (IMAGE_TYPE_BMP), bmp_type, NULL);

	test_check_str_eq (files_image_type_to_string ((ImageType) 64), other_type, NULL);
	test_check_str_eq (files_image_type_to_string ((ImageType) 100), other_type, NULL);

}

static void test_files_image_get_type_by_extension (void) {
	
	test_check_unsigned_eq (files_image_get_type_with_extension (jpg_file_small), IMAGE_TYPE_JPEG, NULL);
	test_check_unsigned_eq (files_image_get_type_with_extension (jpg_file_complete), IMAGE_TYPE_JPEG, NULL);
	test_check_unsigned_eq (files_image_get_type_with_extension (jpg_file_bad), IMAGE_TYPE_NONE, NULL);
	test_check_unsigned_eq (files_image_get_type_with_extension (jpg_file_wrong), IMAGE_TYPE_NONE, NULL);

	test_check_unsigned_eq (files_image_get_type_with_extension (jpeg_file_small), IMAGE_TYPE_JPEG, NULL);
	test_check_unsigned_eq (files_image_get_type_with_extension (jpeg_file_complete), IMAGE_TYPE_JPEG, NULL);
	test_check_unsigned_eq (files_image_get_type_with_extension (jpeg_file_bad), IMAGE_TYPE_NONE, NULL);
	test_check_unsigned_eq (files_image_get_type_with_extension (jpeg_file_wrong), IMAGE_TYPE_NONE, NULL);

	test_check_unsigned_eq (files_image_get_type_with_extension (png_file_small), IMAGE_TYPE_PNG, NULL);
	test_check_unsigned_eq (files_image_get_type_with_extension (png_file_complete), IMAGE_TYPE_PNG, NULL);
	test_check_unsigned_eq (files_image_get_type_with_extension (png_file_bad), IMAGE_TYPE_NONE, NULL);
	test_check_unsigned_eq (files_image_get_type_with_extension (png_file_wrong), IMAGE_TYPE_NONE, NULL);

}

static void test_files_image_extension_is_jpeg (void) {
	
	test_check_bool_eq (files_image_extension_is_jpeg (jpg_file_small), true, NULL);
	test_check_bool_eq (files_image_extension_is_jpeg (jpg_file_complete), true, NULL);
	test_check_bool_eq (files_image_extension_is_jpeg (jpg_file_bad), false, NULL);
	test_check_bool_eq (files_image_extension_is_jpeg (jpg_file_wrong), false, NULL);

	test_check_bool_eq (files_image_extension_is_jpeg (jpeg_file_small), true, NULL);
	test_check_bool_eq (files_image_extension_is_jpeg (jpeg_file_complete), true, NULL);
	test_check_bool_eq (files_image_extension_is_jpeg (jpeg_file_bad), false, NULL);
	test_check_bool_eq (files_image_extension_is_jpeg (jpeg_file_wrong), false, NULL);

}

static void test_files_image_extension_is_png (void) {
	
	test_check_bool_eq (files_image_extension_is_png (png_file_small), true, NULL);
	test_check_bool_eq (files_image_extension_is_png (png_file_complete), true, NULL);
	test_check_bool_eq (files_image_extension_is_png (png_file_bad), false, NULL);
	test_check_bool_eq (files_image_extension_is_png (png_file_wrong), false, NULL);

}

// a missing filename or file is not an image, the bindings of python pass NULL for it
static void test_files_image_get_type_without_file (void) {

	test_check_unsigned_eq (files_image_get_type (NULL), IMAGE_TYPE_NONE, NULL);
	test_check_unsigned_eq (files_image_get_type ("/tmp/cerver-test-missing.png"), IMAGE_TYPE_NONE, NULL);
	test_check_bool_eq (file_exists (NULL), false, NULL);

}

#define FILES_IMAGE_TEMPLATE			"/tmp/cerver-image-XXXXXX"
#define FILES_IMAGE_PATH_SIZE			32
#define FILES_IMAGE_BMP_SIZE			54

// the file header of a BMP of 54 bytes and the start of its BITMAPINFOHEADER (40 bytes)
static const unsigned char files_image_bmp[FILES_IMAGE_BMP_SIZE] = {
	'B', 'M', 54, 0, 0, 0, 0, 0, 0, 0, 54, 0, 0, 0,
	40, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 24, 0
};

static const char *files_image_text = { "BMW is a car, this text is not a bitmap at all" };

// writes the bytes to a new file and returns its type by its bytes
static ImageType files_image_type_of (const void *bytes, const size_t size) {

	char path[FILES_IMAGE_PATH_SIZE] = FILES_IMAGE_TEMPLATE;
	const int fd = mkstemp (path);
	test_check (fd > -1, "failed to create a temporary image");

	test_check_int_eq ((int) write (fd, bytes, size), (int) size, NULL);
	(void) close (fd);

	const ImageType type = files_image_get_type (path);
	(void) unlink (path);

	return type;

}

// a BMP is found by its "BM" and the size of a known DIB header, a text that starts with "BM" is not one
static void test_files_image_get_type_bmp (void) {

	test_check_unsigned_eq (
		files_image_type_of (files_image_bmp, FILES_IMAGE_BMP_SIZE), IMAGE_TYPE_BMP, "a BMP was not found"
	);

	test_check_unsigned_eq (
		files_image_type_of (files_image_text, strlen (files_image_text)), IMAGE_TYPE_NONE, NULL
	);

}

#pragma endregion

#define FILES_RECEIVE_TEMPLATE			"/tmp/cerver-receive-XXXXXX"
#define FILES_RECEIVE_PATH_SIZE			64
#define FILES_RECEIVE_LENGTH			4096
#define FILES_RECEIVE_FIRST				"first"
#define FILES_RECEIVE_SENT				128
#define FILES_RECEIVE_PARTIAL_NAME		"partial.bin"

// a file whose sender goes away in the middle is not left partially written in its path
static void test_files_receive_partial (void) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	connection->socket->sock_fd = fds[0];

	char sent[FILES_RECEIVE_SENT];
	(void) memset (sent, 'f', FILES_RECEIVE_SENT);
	test_check_int_eq ((int) send (fds[1], sent, FILES_RECEIVE_SENT, 0), FILES_RECEIVE_SENT, NULL);
	(void) close (fds[1]);

	// the file is received in a new path, a path that exists is not opened
	char directory[FILES_RECEIVE_PATH_SIZE] = FILES_RECEIVE_TEMPLATE;
	test_check_ptr (mkdtemp (directory));

	char path[FILENAME_DEFAULT_SIZE] = { 0 };
	(void) snprintf (path, FILENAME_DEFAULT_SIZE, "%s/%s", directory, FILES_RECEIVE_PARTIAL_NAME);

	char *saved_filename = strdup (path);
	test_check_ptr (saved_filename);

	FileHeader header;
	(void) memset (&header, 0, sizeof (FileHeader));
	header.len = FILES_RECEIVE_LENGTH;

	test_check_unsigned_eq (
		file_receive_actual (
			NULL, connection, &header, FILES_RECEIVE_FIRST, strlen (FILES_RECEIVE_FIRST), &saved_filename
		), 1, NULL
	);

	test_check (saved_filename == NULL, NULL);
	test_check_bool_eq (file_exists (path), false, "a partial file was left in its path");

	(void) unlink (path);
	(void) rmdir (directory);
	connection_delete (connection);
	(void) close (fds[0]);

}

// the timeouts of its socket that the next bytes of a file can take to come, the seconds of the timeout of a socket
// that has none, and the seconds of the ones that a socket has in these tests: a short one, and one whose wait
// does not fit in the milliseconds of an int (2^30 + 250 milliseconds: its 4 timeouts are a second in 32 bits)
#define FILES_RECEIVE_STALL_TIMEOUTS	4
#define FILES_RECEIVE_STALL_DEFAULT		5
#define FILES_RECEIVE_STALL_OWN			1
#define FILES_RECEIVE_STALL_HUGE		1073742
#define FILES_RECEIVE_STALL_HUGE_MICRO	74000

// the seconds that a wait can take over its deadline, the ones after it that a sender that never left goes away,
// and the ones that the sender of the huge timeout takes to leave
#define FILES_RECEIVE_STALL_MARGIN		3
#define FILES_RECEIVE_STALL_LEFT		8
#define FILES_RECEIVE_STALL_HUGE_LEFT	3

#define FILES_RECEIVE_STALL_STEP		50000

typedef struct FilesReceiveStalled {

	int fd;
	double leaves;
	bool done;

} FilesReceiveStalled;

// the sender that stopped goes away much later than the wait for its bytes, or when the test ended
static void *files_receive_stalled_sender (void *stalled_ptr) {

	FilesReceiveStalled *stalled = (FilesReceiveStalled *) stalled_ptr;

	while (!__atomic_load_n (&stalled->done, __ATOMIC_SEQ_CST) && (test_wait_now () < stalled->leaves)) {
		(void) usleep (FILES_RECEIVE_STALL_STEP);
	}

	(void) close (stalled->fd);

	return NULL;

}

// a sender that stops in the middle of its file, without closing, does not keep the thread that receives it
// for more than some timeouts of its socket: the ones of a connection thread when the socket has none of its own,
// like the one of a cerver that polls; the connection is ended, what comes later is not read as packets
// left is the seconds that the sender takes to go away, 0 when it never does before the wait ends
static void test_files_receive_stalled (const long timeout, const long microseconds, const unsigned int left) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	if (timeout) {
		const struct timeval own = { (time_t) timeout, (suseconds_t) microseconds };
		test_check_int_eq (setsockopt (fds[0], SOL_SOCKET, SO_RCVTIMEO, &own, sizeof (struct timeval)), 0, NULL);
	}

	// the wait ends when the sender leaves, or after the timeouts of the socket
	const unsigned int wait = left ?
		left : (unsigned int) (FILES_RECEIVE_STALL_TIMEOUTS * (timeout ? timeout : FILES_RECEIVE_STALL_DEFAULT));
	const unsigned int margin = FILES_RECEIVE_STALL_MARGIN * test_time_scale ();

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	connection->socket->sock_fd = fds[0];

	char sent[FILES_RECEIVE_SENT];
	(void) memset (sent, 'f', FILES_RECEIVE_SENT);
	test_check_int_eq ((int) send (fds[1], sent, FILES_RECEIVE_SENT, 0), FILES_RECEIVE_SENT, NULL);

	const double start = test_wait_now ();

	const unsigned int leaves = left ? left : (wait + margin + (FILES_RECEIVE_STALL_LEFT * test_time_scale ()));

	FilesReceiveStalled stalled = { fds[1], start + (double) leaves, false };

	pthread_t sender;
	test_check_int_eq (pthread_create (&sender, NULL, files_receive_stalled_sender, &stalled), 0, NULL);

	char directory[FILES_RECEIVE_PATH_SIZE] = FILES_RECEIVE_TEMPLATE;
	test_check_ptr (mkdtemp (directory));

	char path[FILENAME_DEFAULT_SIZE] = { 0 };
	(void) snprintf (path, FILENAME_DEFAULT_SIZE, "%s/%s", directory, FILES_RECEIVE_PARTIAL_NAME);

	char *saved_filename = strdup (path);
	test_check_ptr (saved_filename);

	FileHeader header;
	(void) memset (&header, 0, sizeof (FileHeader));
	header.len = FILES_RECEIVE_LENGTH;

	test_check_unsigned_eq (
		file_receive_actual (
			NULL, connection, &header, FILES_RECEIVE_FIRST, strlen (FILES_RECEIVE_FIRST), &saved_filename
		), 1, NULL
	);

	const double elapsed = test_wait_now () - start;

	test_check (elapsed >= (double) (wait - 1), "the file ended before the wait for its bytes");
	test_check (elapsed < (double) (wait + margin), "the file waited for a sender that stopped");

	test_check (saved_filename == NULL, NULL);
	test_check_bool_eq (file_exists (path), false, "a partial file was left in its path");

	// the bytes of the file that come late find no one: they are never read as packets
	test_check_true (connection->shut_down);
	test_check_int_eq (
		(int) connection->receive_handle.state, (int) RECEIVE_HANDLE_STATE_LOST,
		"what the connection of the file already received is not discarded"
	);
	if (!left) {
		test_check (
			send (fds[1], sent, FILES_RECEIVE_SENT, MSG_NOSIGNAL) < 0, "the connection of the file was left open"
		);
	}

	__atomic_store_n (&stalled.done, true, __ATOMIC_SEQ_CST);
	test_check_int_eq (pthread_join (sender, NULL), 0, NULL);

	(void) unlink (path);
	(void) rmdir (directory);
	connection_delete (connection);
	(void) close (fds[0]);

}

// the bytes that a file can have in this test, the ones of it that come with its packet and the ones that come
// through its socket
#define FILES_RECEIVE_DISK_LIMIT		300
#define FILES_RECEIVE_DISK_FIRST		100
#define FILES_RECEIVE_DISK_REST			1000

// a file whose last bytes were received and could not be written is not a file that was saved: it is an error,
// and nothing is left in its path
static void test_files_receive_disk (void) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	connection->socket->sock_fd = fds[0];

	char sent[FILES_RECEIVE_DISK_REST];
	(void) memset (sent, 'f', FILES_RECEIVE_DISK_REST);
	test_check_int_eq ((int) send (fds[1], sent, FILES_RECEIVE_DISK_REST, 0), FILES_RECEIVE_DISK_REST, NULL);

	char directory[FILES_RECEIVE_PATH_SIZE] = FILES_RECEIVE_TEMPLATE;
	test_check_ptr (mkdtemp (directory));

	char path[FILENAME_DEFAULT_SIZE] = { 0 };
	(void) snprintf (path, FILENAME_DEFAULT_SIZE, "%s/%s", directory, FILES_RECEIVE_PARTIAL_NAME);

	char *saved_filename = strdup (path);
	test_check_ptr (saved_filename);

	FileHeader header;
	(void) memset (&header, 0, sizeof (FileHeader));
	header.len = FILES_RECEIVE_DISK_FIRST + FILES_RECEIVE_DISK_REST;

	// the file can not grow over its limit, and the signal of the limit does not end the test
	// the limit is the one of the whole process: what any thread writes to a file meanwhile is lost
	void (*previous) (int) = signal (SIGXFSZ, SIG_IGN);

	struct rlimit whole = { 0, 0 };
	test_check_int_eq (getrlimit (RLIMIT_FSIZE, &whole), 0, NULL);

	const struct rlimit limit = { FILES_RECEIVE_DISK_LIMIT, whole.rlim_max };
	test_check_int_eq (setrlimit (RLIMIT_FSIZE, &limit), 0, NULL);

	const u8 result = file_receive_actual (
		NULL, connection, &header, sent, FILES_RECEIVE_DISK_FIRST, &saved_filename
	);

	test_check_int_eq (setrlimit (RLIMIT_FSIZE, &whole), 0, NULL);
	(void) signal (SIGXFSZ, previous);

	test_check_unsigned_eq (result, 1, "a file that was not written whole was saved");

	test_check (saved_filename == NULL, NULL);
	test_check_bool_eq (file_exists (path), false, "a partial file was left in its path");

	(void) unlink (path);
	(void) rmdir (directory);
	connection_delete (connection);
	(void) close (fds[0]);
	(void) close (fds[1]);

}

// the rest of a file is not waited for in a socket that was already closed
static void test_files_receive_closed (void) {

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);

	char directory[FILES_RECEIVE_PATH_SIZE] = FILES_RECEIVE_TEMPLATE;
	test_check_ptr (mkdtemp (directory));

	char path[FILENAME_DEFAULT_SIZE] = { 0 };
	(void) snprintf (path, FILENAME_DEFAULT_SIZE, "%s/%s", directory, FILES_RECEIVE_PARTIAL_NAME);

	char *saved_filename = strdup (path);
	test_check_ptr (saved_filename);

	FileHeader header;
	(void) memset (&header, 0, sizeof (FileHeader));
	header.len = FILES_RECEIVE_LENGTH;

	const double start = test_wait_now ();

	test_check_unsigned_eq (
		file_receive_actual (
			NULL, connection, &header, FILES_RECEIVE_FIRST, strlen (FILES_RECEIVE_FIRST), &saved_filename
		), 1, NULL
	);

	test_check (
		(test_wait_now () - start) < (double) (FILES_RECEIVE_STALL_MARGIN * test_time_scale ()),
		"the file waited for a socket that was closed"
	);

	test_check (saved_filename == NULL, NULL);
	test_check_bool_eq (file_exists (path), false, "a partial file was left in its path");

	test_check_true (connection->shut_down);

	(void) rmdir (directory);
	connection_delete (connection);

}

#pragma region names

#define FILES_UNIQUE_TEMPLATE			"/tmp/cerver-unique-XXXXXX"
#define FILES_UNIQUE_SEED				1953
#define FILES_UNIQUE_NAME				"upload.txt"
#define FILES_UNIQUE_TAKEN				"taken"
#define FILES_UNIQUE_DATA				"uploaded"
#define FILES_UNIQUE_CONTENT_SIZE		32

// the names are taken for the current second and the next one, in case the second changes before the receive
#define FILES_UNIQUE_SECONDS			2

#define FILES_UNIQUE_CERVER_NAME		"files-unique"
#define FILES_UNIQUE_CERVER_PORT		7590
#define FILES_UNIQUE_CERVER_QUEUE		4

static char files_unique_directory[FILES_RECEIVE_PATH_SIZE] = { 0 };

static void files_unique_header (FileHeader *file_header) {

	(void) memset (file_header, 0, sizeof (FileHeader));
	(void) strncpy (file_header->filename, FILES_UNIQUE_NAME, FILENAME_DEFAULT_SIZE - 1);
	file_header->len = strlen (FILES_UNIQUE_DATA);

}

// the random numbers that the next names get, and the seed again so the receive gets the same ones
static void files_unique_randoms (int *randoms, const unsigned int count) {

	random_set_seed (FILES_UNIQUE_SEED);
	for (unsigned int i = 0; i < count; i++) {
		randoms[i] = random_int_in_range (0, FILE_RECEIVE_NAME_RANDOM_MAX);
	}

	random_set_seed (FILES_UNIQUE_SEED);

}

static const char *files_unique_path (
	char *path, const time_t now, const unsigned int second, const int random
) {

	(void) snprintf (
		path, FILENAME_DEFAULT_SIZE, "%s/%ld-%d-%s",
		files_unique_directory, (long) (now + (time_t) second), random, FILES_UNIQUE_NAME
	);

	return path;

}

static void files_unique_write (const char *path, const char *content) {

	FILE *file = fopen (path, "w");
	test_check_ptr (file);
	test_check_int_gt (fputs (content, file), -1);
	test_check_int_eq (fclose (file), 0, NULL);

}

static void files_unique_check_content (const char *path, const char *expected) {

	char content[FILES_UNIQUE_CONTENT_SIZE] = { 0 };

	FILE *file = fopen (path, "r");
	test_check_ptr (file);
	const size_t length = fread (content, 1, FILES_UNIQUE_CONTENT_SIZE - 1, file);
	(void) fclose (file);

	test_check_unsigned_eq (length, strlen (expected), "a file that existed was overwritten");
	test_check_str_eq (content, expected, NULL);

}

// creates the files of the first count names, as another upload of the same name would
static void files_unique_take (const time_t now, const int *randoms, const unsigned int count) {

	char path[FILENAME_DEFAULT_SIZE] = { 0 };
	for (unsigned int second = 0; second < FILES_UNIQUE_SECONDS; second++) {
		for (unsigned int i = 0; i < count; i++) {
			files_unique_write (files_unique_path (path, now, second, randoms[i]), FILES_UNIQUE_TAKEN);
		}
	}

}

static void files_unique_check_taken (const time_t now, const int *randoms, const unsigned int count) {

	char path[FILENAME_DEFAULT_SIZE] = { 0 };
	for (unsigned int second = 0; second < FILES_UNIQUE_SECONDS; second++) {
		for (unsigned int i = 0; i < count; i++) {
			files_unique_check_content (files_unique_path (path, now, second, randoms[i]), FILES_UNIQUE_TAKEN);
		}
	}

}

static unsigned int files_unique_count (void) {

	unsigned int count = 0;

	DIR *directory = opendir (files_unique_directory);
	test_check_ptr (directory);
	for (struct dirent *entry = readdir (directory); entry; entry = readdir (directory)) {
		if (entry->d_name[0] != '.') count += 1;
	}

	(void) closedir (directory);

	return count;

}

static void files_unique_start (void) {

	(void) strncpy (files_unique_directory, FILES_UNIQUE_TEMPLATE, FILES_RECEIVE_PATH_SIZE - 1);
	test_check_ptr (mkdtemp (files_unique_directory));

}

static void files_unique_end (void) {

	test_check_unsigned_eq (files_remove_recursive (files_unique_directory), 0, NULL);

}

static u8 files_unique_cerver_receive (Cerver *cerver, FileHeader *file_header, char **saved_filename) {

	FileCerver *file_cerver = (FileCerver *) cerver->cerver_data;

	return file_cerver->file_upload_handler (
		cerver, NULL, NULL, file_header,
		FILES_UNIQUE_DATA, strlen (FILES_UNIQUE_DATA), saved_filename
	);

}

static Cerver *files_unique_cerver (void) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_FILES, FILES_UNIQUE_CERVER_NAME,
		FILES_UNIQUE_CERVER_PORT, PROTOCOL_TCP, false, FILES_UNIQUE_CERVER_QUEUE
	);

	test_check_ptr (cerver);
	file_cerver_set_uploads_path ((FileCerver *) cerver->cerver_data, files_unique_directory);

	return cerver;

}

// a path that exists is not opened, its file is left as it was
static void test_files_receive_existing (void) {

	files_unique_start ();

	char path[FILENAME_DEFAULT_SIZE] = { 0 };
	(void) snprintf (path, FILENAME_DEFAULT_SIZE, "%s/%s", files_unique_directory, FILES_UNIQUE_NAME);
	files_unique_write (path, FILES_UNIQUE_TAKEN);

	char *saved_filename = strdup (path);
	test_check_ptr (saved_filename);

	FileHeader file_header;
	files_unique_header (&file_header);

	test_check_unsigned_eq (
		file_receive_actual (
			NULL, NULL, &file_header, FILES_UNIQUE_DATA, strlen (FILES_UNIQUE_DATA), &saved_filename
		), 1, NULL
	);

	test_check_null_ptr (saved_filename);
	files_unique_check_content (path, FILES_UNIQUE_TAKEN);

	files_unique_end ();

}

// an upload whose name exists takes another random number, the file that existed is not overwritten
static void test_files_receive_taken_name (void) {

	files_unique_start ();
	Cerver *cerver = files_unique_cerver ();

	int randoms[FILE_RECEIVE_NAME_ATTEMPTS] = { 0 };
	const time_t now = time (NULL);
	files_unique_randoms (randoms, FILE_RECEIVE_NAME_ATTEMPTS);
	files_unique_take (now, randoms, 1);

	FileHeader file_header;
	files_unique_header (&file_header);

	char *saved_filename = NULL;
	test_check_unsigned_eq (files_unique_cerver_receive (cerver, &file_header, &saved_filename), 0, NULL);
	test_check_ptr (saved_filename);

	files_unique_check_taken (now, randoms, 1);
	files_unique_check_content (saved_filename, FILES_UNIQUE_DATA);
	test_check_unsigned_eq (files_unique_count (), FILES_UNIQUE_SECONDS + 1, NULL);

	free (saved_filename);
	(void) cerver_teardown (cerver);
	files_unique_end ();

}

// when every name that it tries exists, the upload fails and leaves every file as it was
static void test_files_receive_names_exhausted (void) {

	files_unique_start ();
	Cerver *cerver = files_unique_cerver ();

	int randoms[FILE_RECEIVE_NAME_ATTEMPTS] = { 0 };
	const time_t now = time (NULL);
	files_unique_randoms (randoms, FILE_RECEIVE_NAME_ATTEMPTS);
	files_unique_take (now, randoms, FILE_RECEIVE_NAME_ATTEMPTS);

	FileHeader file_header;
	files_unique_header (&file_header);

	char *saved_filename = NULL;
	test_check_unsigned_eq (files_unique_cerver_receive (cerver, &file_header, &saved_filename), 1, NULL);
	test_check_null_ptr (saved_filename);

	files_unique_check_taken (now, randoms, FILE_RECEIVE_NAME_ATTEMPTS);
	test_check_unsigned_eq (files_unique_count (), FILES_UNIQUE_SECONDS * FILE_RECEIVE_NAME_ATTEMPTS, NULL);

	(void) cerver_teardown (cerver);
	files_unique_end ();

}

// the name that a client used before the 1.9.5, without its random number
static void files_unique_take_plain (const time_t now) {

	char path[FILENAME_DEFAULT_SIZE] = { 0 };
	for (unsigned int second = 0; second < FILES_UNIQUE_SECONDS; second++) {
		(void) snprintf (
			path, FILENAME_DEFAULT_SIZE, "%s/%ld-%s",
			files_unique_directory, (long) (now + (time_t) second), FILES_UNIQUE_NAME
		);

		files_unique_write (path, FILES_UNIQUE_TAKEN);
	}

}

static void files_unique_check_plain (const time_t now) {

	char path[FILENAME_DEFAULT_SIZE] = { 0 };
	for (unsigned int second = 0; second < FILES_UNIQUE_SECONDS; second++) {
		(void) snprintf (
			path, FILENAME_DEFAULT_SIZE, "%s/%ld-%s",
			files_unique_directory, (long) (now + (time_t) second), FILES_UNIQUE_NAME
		);

		files_unique_check_content (path, FILES_UNIQUE_TAKEN);
	}

}

// a file that a client receives gets a new name like the uploads of a files cerver
static void test_client_receive_taken_name (void) {

	files_unique_start ();

	Client *client = client_create ();
	test_check_ptr (client);
	client_files_set_uploads_path (client, files_unique_directory);

	int randoms[FILE_RECEIVE_NAME_ATTEMPTS] = { 0 };
	const time_t now = time (NULL);
	files_unique_take_plain (now);
	files_unique_randoms (randoms, FILE_RECEIVE_NAME_ATTEMPTS);
	files_unique_take (now, randoms, 1);

	FileHeader file_header;
	files_unique_header (&file_header);

	char *saved_filename = NULL;
	test_check_unsigned_eq (
		client->file_upload_handler (
			client, NULL, &file_header,
			FILES_UNIQUE_DATA, strlen (FILES_UNIQUE_DATA), &saved_filename
		), 0, NULL
	);

	test_check_ptr (saved_filename);

	files_unique_check_plain (now);
	files_unique_check_taken (now, randoms, 1);
	files_unique_check_content (saved_filename, FILES_UNIQUE_DATA);
	// the plain names, the taken ones and the new one
	test_check_unsigned_eq (files_unique_count (), FILES_UNIQUE_SECONDS + FILES_UNIQUE_SECONDS + 1, NULL);

	free (saved_filename);
	(void) client_teardown (client);
	files_unique_end ();

}

static void test_files_receive_names (void) {

	test_files_receive_existing ();
	test_files_receive_taken_name ();
	test_files_receive_names_exhausted ();
	test_client_receive_taken_name ();

}

#pragma endregion

#define FILES_HEADER_NAME			"image.png"
#define FILES_HEADER_LENGTH			256

static void files_header_set (FileHeader *file_header, const char *filename) {

	(void) memset (file_header, 0, sizeof (FileHeader));
	(void) strncpy (file_header->filename, filename, FILENAME_DEFAULT_SIZE - 1);
	file_header->len = FILES_HEADER_LENGTH;

}

// only a single, NUL terminated name is a valid filename of a FileHeader
static void test_files_header_is_valid (void) {

	FileHeader file_header;

	files_header_set (&file_header, FILES_HEADER_NAME);
	test_check_true (file_header_is_valid (&file_header));

	files_header_set (&file_header, "");
	test_check_false (file_header_is_valid (&file_header));

	files_header_set (&file_header, ".");
	test_check_false (file_header_is_valid (&file_header));

	files_header_set (&file_header, "..");
	test_check_false (file_header_is_valid (&file_header));

	files_header_set (&file_header, "../secret");
	test_check_false (file_header_is_valid (&file_header));

	files_header_set (&file_header, "/etc/passwd");
	test_check_false (file_header_is_valid (&file_header));

	files_header_set (&file_header, "directory/image.png");
	test_check_false (file_header_is_valid (&file_header));

	// a name with dots that is not a directory reference is valid
	files_header_set (&file_header, "..image.png");
	test_check_true (file_header_is_valid (&file_header));

	// a filename without its NUL would be read past the header
	(void) memset (file_header.filename, 'a', FILENAME_DEFAULT_SIZE);
	test_check_false (file_header_is_valid (&file_header));

	test_check_false (file_header_is_valid (NULL));

}

// the header is decoded from the data of a packet, that must be a complete FileHeader object
static void test_files_header_get (void) {

	Packet *packet = file_header_packet_create (
		REQUEST_PACKET_TYPE_SEND_FILE, FILES_HEADER_NAME, FILES_HEADER_LENGTH
	);

	test_check_ptr (packet);
	test_check_true ((packet->header.flags & PACKET_FLAG_SERIALIZED) != 0);

	FileHeader file_header;
	test_check_true (file_header_get (packet, &file_header));
	test_check_str_eq (file_header.filename, FILES_HEADER_NAME, NULL);
	test_check_unsigned_eq (file_header.len, FILES_HEADER_LENGTH, NULL);

	// a truncated object is not a header
	packet->data_size -= 1;
	test_check_false (file_header_get (packet, &file_header));
	packet->data_size += 1;

	// the data of a packet without the flag is not an object
	packet->header.flags = 0;
	test_check_false (file_header_get (packet, &file_header));

	test_check_false (file_header_get (NULL, &file_header));

	packet_delete (packet);

	// a name that is not valid is never decoded
	Packet *parent = file_header_packet_create (REQUEST_PACKET_TYPE_SEND_FILE, "..", 0);
	test_check_ptr (parent);
	test_check_false (file_header_get (parent, &file_header));
	packet_delete (parent);

}

#pragma region copy

#define FILES_TEST_TEMPLATE				"/tmp/cerver-files-XXXXXX"
#define FILES_TEST_TEMPLATE_SIZE		32
#define FILES_TEST_PATH_SIZE			256
#define FILES_TEST_MODE					0640
#define FILES_TEST_DIRECTORY_MODE		0750
#define FILES_TEST_PERMISSIONS			07777
#define FILES_TEST_LINK_TARGET			"a.txt"
#define FILES_TEST_BIG_SIZE				(1 << 21)
#define FILES_TEST_BYTE_MASK			0xFF

static char files_test_root[FILES_TEST_TEMPLATE_SIZE] = { 0 };

static const char *files_test_path (char path[FILES_TEST_PATH_SIZE], const char *name) {

	(void) snprintf (path, FILES_TEST_PATH_SIZE, "%s/%s", files_test_root, name);

	return path;

}

static void files_test_write (const char *path, const char *content) {

	FILE *file = fopen (path, "w");
	test_check_ptr (file);
	test_check_int_gt (fputs (content, file), -1);

	// the check prints its value again when it fails
	const int closed = fclose (file);
	test_check_int_eq (closed, 0, NULL);

}

static void files_test_check_content (const char *path, const char *expected) {

	char content[FILES_TEST_PATH_SIZE] = { 0 };

	FILE *file = fopen (path, "r");
	test_check_ptr (file);
	const size_t length = fread (content, 1, FILES_TEST_PATH_SIZE - 1, file);
	(void) fclose (file);

	test_check_unsigned_eq (length, strlen (expected), NULL);
	test_check_str_eq (content, expected, NULL);

}

static mode_t files_test_mode (const char *path) {

	struct stat st;
	test_check_int_eq (lstat (path, &st), 0, NULL);

	return st.st_mode;

}

// #323: a copy keeps the content and the permissions, and replaces the destination
static void test_files_copy (void) {

	char source[FILES_TEST_PATH_SIZE];
	char destination[FILES_TEST_PATH_SIZE];
	char missing[FILES_TEST_PATH_SIZE];

	files_test_write (files_test_path (source, "source.txt"), test_string);
	test_check_int_eq (chmod (source, FILES_TEST_MODE), 0, NULL);

	// a destination that has more bytes is replaced
	files_test_write (files_test_path (destination, "destination.txt"), sanitize_complete_three);

	test_check_unsigned_eq (files_copy (source, destination), 0, NULL);
	files_test_check_content (destination, test_string);
	test_check_unsigned_eq ((files_test_mode (destination) & FILES_TEST_PERMISSIONS), FILES_TEST_MODE, NULL);

	// a big file needs more than one range
	char big_path[FILES_TEST_PATH_SIZE];
	char big_copy[FILES_TEST_PATH_SIZE];
	FILE *big = fopen (files_test_path (big_path, "big.bin"), "w");
	test_check_ptr (big);
	for (unsigned int i = 0; i < FILES_TEST_BIG_SIZE; i++) (void) fputc ((int) (i & FILES_TEST_BYTE_MASK), big);
	(void) fclose (big);

	test_check_unsigned_eq (files_copy (big_path, files_test_path (big_copy, "big.copy")), 0, NULL);

	struct stat st;
	test_check_int_eq (stat (big_copy, &st), 0, NULL);
	test_check_unsigned_eq ((unsigned int) st.st_size, FILES_TEST_BIG_SIZE, NULL);

	// what can not be copied
	test_check_unsigned_ne (files_copy (files_test_path (missing, "missing.txt"), destination), 0);
	test_check_false (file_exists (missing));
	test_check_unsigned_ne (files_copy (files_test_root, destination), 0);
	test_check_unsigned_ne (files_copy (NULL, destination), 0);
	test_check_unsigned_ne (files_copy (source, NULL), 0);

	// a destination in a directory that does not exist
	char nowhere[FILES_TEST_PATH_SIZE];
	test_check_unsigned_ne (files_copy (source, files_test_path (nowhere, "nowhere/copy.txt")), 0);

}

// a directory is copied with its files, its directories and its links, that are not followed
static void test_files_copy_recursive (void) {

	char tree[FILES_TEST_PATH_SIZE];
	char path[FILES_TEST_PATH_SIZE];
	char copy[FILES_TEST_PATH_SIZE];

	test_check_int_eq (mkdir (files_test_path (tree, "tree"), FILES_TEST_DIRECTORY_MODE), 0, NULL);
	test_check_int_eq (mkdir (files_test_path (path, "tree/sub"), FILES_TEST_DIRECTORY_MODE), 0, NULL);
	files_test_write (files_test_path (path, "tree/a.txt"), test_string);
	files_test_write (files_test_path (path, "tree/sub/b.txt"), less_test_string);
	test_check_int_eq (symlink (FILES_TEST_LINK_TARGET, files_test_path (path, "tree/link")), 0, NULL);

	test_check_unsigned_eq (files_copy_recursive (tree, files_test_path (copy, "copy")), 0, NULL);

	files_test_check_content (files_test_path (path, "copy/a.txt"), test_string);
	files_test_check_content (files_test_path (path, "copy/sub/b.txt"), less_test_string);
	test_check_unsigned_eq ((files_test_mode (files_test_path (path, "copy/sub")) & FILES_TEST_PERMISSIONS), FILES_TEST_DIRECTORY_MODE, NULL);

	files_test_path (path, "copy/link");
	test_check_true (S_ISLNK (files_test_mode (path)));

	char target[FILES_TEST_PATH_SIZE] = { 0 };
	test_check_int_gt ((int) readlink (path, target, FILES_TEST_PATH_SIZE - 1), 0);
	test_check_str_eq (target, FILES_TEST_LINK_TARGET, NULL);

	// again into the copy that exists
	test_check_unsigned_eq (files_copy_recursive (tree, copy), 0, NULL);

	// a directory inside itself
	test_check_unsigned_ne (files_copy_recursive (tree, files_test_path (path, "tree/sub/inside")), 0);
	test_check_unsigned_ne (files_copy_recursive (tree, tree), 0);

	test_check_unsigned_ne (files_copy_recursive (files_test_path (path, "missing"), copy), 0);
	test_check_unsigned_ne (files_copy_recursive (NULL, copy), 0);

}

// the links are removed, not what they point to
static void test_files_remove_recursive (void) {

	char path[FILES_TEST_PATH_SIZE];
	char link[FILES_TEST_PATH_SIZE];

	test_check_int_eq (symlink ("../tree", files_test_path (link, "copy/tree-link")), 0, NULL);

	test_check_unsigned_eq (files_remove_recursive (files_test_path (path, "copy")), 0, NULL);
	test_check_false (file_exists (path));
	test_check_true (file_exists (files_test_path (path, "tree/sub/b.txt")));

	test_check_unsigned_eq (files_remove_recursive (files_test_path (path, "source.txt")), 0, NULL);
	test_check_false (file_exists (path));

	test_check_unsigned_ne (files_remove_recursive (files_test_path (path, "missing")), 0);
	test_check_unsigned_ne (files_remove_recursive (NULL), 0);

}

// a move renames, goes inside a directory that exists, and copies between file systems
static void test_file_move_to (void) {

	char source[FILES_TEST_PATH_SIZE];
	char destination[FILES_TEST_PATH_SIZE];
	char path[FILES_TEST_PATH_SIZE];

	files_test_write (files_test_path (source, "move.txt"), test_string);
	test_check_int_eq (file_move_to (source, files_test_path (destination, "moved.txt")), 0, NULL);
	test_check_false (file_exists (source));
	files_test_check_content (destination, test_string);

	// inside a directory
	test_check_int_eq (file_move_to (destination, files_test_path (path, "tree/sub")), 0, NULL);
	files_test_check_content (files_test_path (path, "tree/sub/moved.txt"), test_string);

	test_check_int_ne (file_move_to (files_test_path (path, "missing"), destination), 0);
	test_check_int_ne (file_move_to (NULL, destination), 0);

	// the tests run from the repository, that is in another file system than /tmp in the containers
	struct stat root;
	struct stat here;
	test_check_int_eq (stat (files_test_root, &root), 0, NULL);
	test_check_int_eq (stat (".", &here), 0, NULL);

	if (root.st_dev != here.st_dev) {
		const char *moved_tree = "moved-tree";
		(void) files_remove_recursive (moved_tree);

		test_check_int_eq (file_move_to (files_test_path (path, "tree"), moved_tree), 0, NULL);
		test_check_false (file_exists (path));
		files_test_check_content ("moved-tree/sub/b.txt", less_test_string);
		test_check_true (S_ISLNK (files_test_mode ("moved-tree/link")));

		test_check_unsigned_eq (files_remove_recursive (moved_tree), 0, NULL);
	}

	else {
		(void) printf ("The move between file systems was not tested: /tmp is in the same one\n");
	}

}

static void test_files_copy_all (void) {

	(void) snprintf (files_test_root, FILES_TEST_TEMPLATE_SIZE, "%s", FILES_TEST_TEMPLATE);
	test_check_ptr (mkdtemp (files_test_root));

	test_files_copy ();
	test_files_copy_recursive ();
	test_files_remove_recursive ();
	test_file_move_to ();

	test_check_unsigned_eq (files_remove_recursive (files_test_root), 0, NULL);
	test_check_false (file_exists (files_test_root));

}

#pragma endregion

int main (void) {

	test_output_init ();

	(void) printf ("Testing FILES...\n");

	// main
	test_files_sanitize_complete_filename ();
	test_files_sanitize_bytes ();
	test_files_sanitize_parity ();
	test_files_sanitize_long ();
	test_files_create_dir ();
	test_files_create_recursive_dir ();
	test_files_get_file_extension_reference ();
	test_file_read ();
	test_file_n_read ();
	test_files_header_is_valid ();
	test_files_receive_partial ();
	test_files_receive_stalled (0, 0, 0);
	test_files_receive_stalled (FILES_RECEIVE_STALL_OWN, 0, 0);
	test_files_receive_stalled (
		FILES_RECEIVE_STALL_HUGE, FILES_RECEIVE_STALL_HUGE_MICRO, FILES_RECEIVE_STALL_HUGE_LEFT
	);
	test_files_receive_closed ();
	test_files_receive_disk ();
	test_files_receive_names ();
	test_files_header_get ();

	// copy, remove and move
	test_files_copy_all ();

	// images
	test_files_image_type_to_string ();
	test_files_image_get_type_by_extension ();
	test_files_image_extension_is_jpeg ();
	test_files_image_extension_is_png ();
	test_files_image_get_type_without_file ();
	test_files_image_get_type_bmp ();

	(void) printf ("\nDone with FILES tests!\n\n");

	return 0;

}
