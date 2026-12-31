#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/stat.h>

#include "cerver/http/core/files.h"

#include "cerver/utils/log.h"

HttpFile *http_file_create (const char *path, const struct stat *status) {

	const size_t length = strlen (path) + 1;

	HttpFile *file = (HttpFile *) malloc (sizeof (HttpFile) + length);
	if (file) {
		file->device = status->st_dev;
		file->number = status->st_ino;

		file->size = status->st_size;
		file->modified = status->st_mtim;
		file->changed = status->st_ctim;

		(void) memcpy (file->path, path, length);
	}

	return file;

}

void http_file_delete (HttpFile *file) {

	free (file);

}

static bool http_file_same_time (const struct timespec *first, const struct timespec *second) {

	return (first->tv_sec == second->tv_sec) && (first->tv_nsec == second->tv_nsec);

}

static bool http_file_is_same (const HttpFile *file, const struct stat *status) {

	return (status->st_dev == file->device) && (status->st_ino == file->number)
		&& (status->st_size == file->size)
		&& http_file_same_time (&status->st_mtim, &file->modified)
		&& http_file_same_time (&status->st_ctim, &file->changed);

}

int http_file_take (HttpFileTaken *taken, const HttpFile *file) {

	if ((taken->descriptor < 0) || !http_file_is_same (file, &taken->status)) {
		http_file_leave (taken);

		// asked to the file that was opened, and not to its path, that could name another one in the meantime
		taken->descriptor = open (file->path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (
			(taken->descriptor > -1)
			&& (fstat (taken->descriptor, &taken->status) || !http_file_is_same (file, &taken->status))
		) {
			http_file_leave (taken);
		}

		if (taken->descriptor < 0) cerver_log_error ("%s is not the file that its response started with", file->path);
	}

	return taken->descriptor;

}

void http_file_leave (HttpFileTaken *taken) {

	if (taken->descriptor > -1) (void) close (taken->descriptor);

	taken->descriptor = HTTP_FILE_CLOSED;

}
