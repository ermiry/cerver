/**
 * @file http/core/files.h
 * @internal
 * @brief The file of a response that is not kept open while its client reads it, never exported by libcerver.so.
 */

#ifndef _CERVER_HTTP_CORE_FILES_H_
#define _CERVER_HTTP_CORE_FILES_H_

#include <time.h>

#include <sys/stat.h>
#include <sys/types.h>

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @internal @brief What a file that has to be opened again does not have when it is not the same one. */
#define HTTP_FILE_CLOSED						-1

/**
 * @internal
 * @brief A file that is opened each time that some of it is read, and which one it is.
 *
 * Its path can name another file since the response started, or the same one with other contents: none of them is ever
 * read as if it was the first one.
 */
typedef struct HttpFile {

	/** @internal @brief The device and the number of the file. */
	dev_t device;
	ino_t number;
	/** @internal @brief Its bytes, and the last time that they and what is known of it changed. */
	off_t size;
	struct timespec modified;
	struct timespec changed;

	/** @internal @brief Its path, in the same memory. */
	char path[];

} HttpFile;

/**
 * @internal
 * @brief The last file that was opened again, that stays open while one thread sends what a client takes at once.
 *
 * It starts with #HTTP_FILE_CLOSED, and ends with http_file_leave (). It is looked for by what it is and not by its address:
 * the memory of a response that ended can be the one of the next one.
 */
typedef struct HttpFileTaken {

	/** @internal @brief Its descriptor, or #HTTP_FILE_CLOSED. */
	int descriptor;
	/** @internal @brief Which one it is, while it is open. */
	struct stat status;

} HttpFileTaken;

/**
 * @internal
 * @brief Remembers a file that is open.
 *
 * @param[in] path the path that opened it
 * @param[in] status the status of the file, taken from its descriptor
 * @return the file, that is deleted with http_file_delete (); NULL without memory
 */
CERVER_PRIVATE HttpFile *http_file_create (const char *path, const struct stat *status);

/** @internal @brief Deletes a file; NULL is not an error. */
CERVER_PRIVATE void http_file_delete (HttpFile *file);

/**
 * @internal
 * @brief Opens a file again, as its response did, or gives it when it is the last one that was opened.
 *
 * @param[in,out] taken the last one, that is closed when it is another one
 * @param[in] file the file
 * @return its descriptor, that is of @p taken; #HTTP_FILE_CLOSED when its path does not name it anymore, or when it
 * changed since its response started
 */
CERVER_PRIVATE int http_file_take (HttpFileTaken *taken, const HttpFile *file);

/** @internal @brief Closes the last file that was opened again, when there is one. */
CERVER_PRIVATE void http_file_leave (HttpFileTaken *taken);

#ifdef __cplusplus
}
#endif

#endif
