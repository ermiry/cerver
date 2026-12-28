#ifndef _CERVER_TEST_DESCRIPTORS_H_
#define _CERVER_TEST_DESCRIPTORS_H_

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#define TEST_DESCRIPTORS_DIRECTORY		"/proc/self/fd"
#define TEST_DESCRIPTORS_PATH_SIZE		512

// the descriptors of the process whose path has a text, and the ones of them that other programs would inherit
static inline unsigned int test_descriptors (const char *text, unsigned int *inherited) {

	unsigned int count = 0;
	*inherited = 0;

	DIR *directory = opendir (TEST_DESCRIPTORS_DIRECTORY);
	test_check_ptr (directory);

	const struct dirent *entry = NULL;
	while ((entry = readdir (directory))) {
		char path[TEST_DESCRIPTORS_PATH_SIZE] = { 0 };
		const ssize_t length = readlinkat (dirfd (directory), entry->d_name, path, TEST_DESCRIPTORS_PATH_SIZE - 1);

		if ((length > 0) && strstr (path, text)) {
			const int flags = fcntl (atoi (entry->d_name), F_GETFD);

			count += 1;
			if ((flags >= 0) && !(flags & FD_CLOEXEC)) *inherited += 1;
		}
	}

	(void) closedir (directory);

	return count;

}

#endif
