#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/config.h"

#include "cerver/client/client.h"
#include "cerver/connection/end.h"
#include "cerver/core/cerver.h"
#include "cerver/files/files.h"
#include "cerver/files/internal.h"
#include "cerver/files/receive.h"
#include "cerver/files/send.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/receive.h"
#include "cerver/network/network.h"
#include "cerver/network/socket.h"
#include "cerver/packets/packets.h"

#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

// the rest of a received file is moved in chunks of this size
#define FILES_RECEIVE_CHUNK_SIZE		4096

// how many timeouts of its socket the next bytes of a file can take to come
#define FILES_RECEIVE_MAX_TIMEOUTS		4

#define FILES_RECEIVE_SECOND_MILLISECONDS	1000
#define FILES_RECEIVE_MILLISECOND_MICROSECONDS	1000

// the least milliseconds of the timeout of a socket that has one
#define FILES_RECEIVE_MIN_TIMEOUT		1

// the milliseconds of the timeout of a socket that has none of its own, like the one of a cerver that polls
#define FILES_RECEIVE_DEFAULT_TIMEOUT	(CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT * FILES_RECEIVE_SECOND_MILLISECONDS)

// the most milliseconds that the next bytes of a file can take to come: the most that a poll () waits
#define FILES_RECEIVE_MAX_TIMEOUT		INT_MAX

#define FILES_RECEIVE_SECOND_NANOSECONDS		1000000000L
#define FILES_RECEIVE_MILLISECOND_NANOSECONDS	1000000L

// the time that a file waits for the bytes of its sender
typedef struct FileReceiveWait {

	// the milliseconds that the next bytes can take
	u32 timeout;

	// the bytes per second that the sender has to keep, 0 for none
	u32 min_rate;

	// the nanoseconds that were waited, and the bytes that came
	u64 waited;
	u64 received;

	struct timespec deadline;

} FileReceiveWait;

// a received file is always a new one, a path that exists is not opened
#define FILES_RECEIVE_OPEN_FLAGS		(O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC)
#define FILES_RECEIVE_FILE_MODE			0777

// the bytes that a file of a connection with TLS is decrypted in: 2^16
#define FILES_RECEIVE_DECRYPTED_SIZE	65536

#pragma region receive

// move from socket to pipe buffer
static inline u8 file_receive_internal_receive (
	Connection *connection, int pipefd, int buff_size,
	ssize_t *received
) {

	u8 retval = 1;

	*received = splice (
		connection->socket->sock_fd, NULL,
		pipefd, NULL,
		buff_size,
		SPLICE_F_MOVE | SPLICE_F_MORE
	);

	switch (*received) {
		case -1: {
			#ifdef FILES_DEBUG
			perror ("file_receive_internal_receive () - splice () = -1");
			#endif
		} break;

		case 0: {
			#ifdef FILES_DEBUG
			perror ("file_receive_internal_receive () - splice () = 0");
			#endif
		} break;

		default: {
			#ifdef FILES_DEBUG
			cerver_log_debug (
				"file_receive_internal_receive () - spliced %ld bytes",
				*received
			);
			#endif

			retval = 0;
		} break;
	}

	return retval;

}

// move from pipe buffer to file
static inline u8 file_receive_internal_move (
	int pipefd, int file_fd, int buff_size,
	ssize_t *moved
) {

	u8 retval = 1;

	*moved = splice (
		pipefd, NULL,
		file_fd, NULL,
		buff_size,
		SPLICE_F_MOVE | SPLICE_F_MORE
	);

	switch (*moved) {
		case -1: {
			#ifdef FILES_DEBUG
			perror ("file_receive_internal_move () - splice () = -1");
			#endif
		} break;

		case 0: {
			#ifdef FILES_DEBUG
			perror ("file_receive_internal_move () - splice () = 0");
			#endif
		} break;

		default: {
			#ifdef FILES_DEBUG
			cerver_log_debug (
				"file_receive_internal_move () - spliced %ld bytes",
				*moved
			);
			#endif

			retval = 0;
		} break;
	}

	return retval;

}

// moves every byte that entered the pipe to the file,
// splice () can move less bytes than the ones in the pipe
// returns 0 on success, 1 on error
static u8 file_receive_internal_move_all (
	int pipefd, int file_fd, size_t pending
) {

	u8 retval = 0;

	ssize_t moved = 0;
	while (!retval && pending) {
		if (file_receive_internal_move (pipefd, file_fd, (int) pending, &moved)) retval = 1;
		else pending -= (size_t) moved;
	}

	return retval;

}

// a read that brought nothing is done again when its socket only had no bytes of the file yet
static inline bool file_receive_internal_retry (const ssize_t received) {

	return (received < 0)
		&& ((errno == EAGAIN) || (errno == EWOULDBLOCK) || (errno == EINTR));

}

// the milliseconds that the next bytes of a file can take to come: some timeouts of its socket, never more than
// FILES_RECEIVE_MAX_TIMEOUT
static u32 file_receive_wait_timeout (const Connection *connection) {

	struct timeval timeout = { 0, 0 };
	socklen_t size = sizeof (struct timeval);

	u64 milliseconds = FILES_RECEIVE_DEFAULT_TIMEOUT;
	if (
		!getsockopt (connection->socket->sock_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, &size)
		&& ((timeout.tv_sec > 0) || ((timeout.tv_sec == 0) && (timeout.tv_usec > 0)))
	) {
		const u64 seconds = (u64) timeout.tv_sec;

		milliseconds = (seconds >= (FILES_RECEIVE_MAX_TIMEOUT / FILES_RECEIVE_SECOND_MILLISECONDS)) ?
			FILES_RECEIVE_MAX_TIMEOUT :
			((seconds * FILES_RECEIVE_SECOND_MILLISECONDS)
				+ ((u64) timeout.tv_usec / FILES_RECEIVE_MILLISECOND_MICROSECONDS));

		// a timeout of less than a millisecond is not the one of a socket without one
		if (milliseconds < FILES_RECEIVE_MIN_TIMEOUT) milliseconds = FILES_RECEIVE_MIN_TIMEOUT;
	}

	const u64 wait = milliseconds * FILES_RECEIVE_MAX_TIMEOUTS;

	return (wait < FILES_RECEIVE_MAX_TIMEOUT) ? (u32) wait : FILES_RECEIVE_MAX_TIMEOUT;

}

// the milliseconds that all the waits of a file can take: a whole timeout, and what its bytes take with the minimum
// rate, so a sender that is slower than it runs out of them
static u64 file_receive_wait_allowed (const FileReceiveWait *wait) {

	return wait->timeout + ((wait->received * FILES_RECEIVE_SECOND_MILLISECONDS) / wait->min_rate);

}

static bool file_receive_wait_is_over (const FileReceiveWait *wait) {

	return wait->min_rate
		&& ((wait->waited / FILES_RECEIVE_MILLISECOND_NANOSECONDS) >= file_receive_wait_allowed (wait));

}

// the milliseconds until the next bytes have to come
static u32 file_receive_wait_left (const FileReceiveWait *wait) {

	u64 left = wait->timeout;

	if (wait->min_rate) {
		const u64 waited = wait->waited / FILES_RECEIVE_MILLISECOND_NANOSECONDS;
		const u64 allowed = file_receive_wait_allowed (wait);

		if (allowed < (waited + left)) left = (allowed > waited) ? (allowed - waited) : 0;
	}

	// the bytes that already came are always read
	return (left < FILES_RECEIVE_MIN_TIMEOUT) ? FILES_RECEIVE_MIN_TIMEOUT : (u32) left;

}

static void file_receive_wait_start (FileReceiveWait *wait) {

	socket_deadline_create_milliseconds (&wait->deadline, file_receive_wait_left (wait));

}

static u64 file_receive_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * FILES_RECEIVE_SECOND_NANOSECONDS) + (u64) now.tv_nsec;

}

// waits for the next bytes of the file until their deadline: the socket of a cerver that polls has no timeout
// of its own
// returns true when the socket can be read
static bool file_receive_wait_bytes (const Connection *connection, const struct timespec *deadline) {

	const int sock_fd = connection->socket->sock_fd;

	bool ready = false;

	// a socket that was closed is not waited for
	bool waiting = (sock_fd >= 0);
	while (waiting) {
		struct pollfd descriptor = { sock_fd, POLLIN, 0 };

		// the socket is asked once after the deadline too: the bytes that came while the file was written are there
		const int polled = poll (&descriptor, 1, socket_deadline_remaining (deadline));

		ready = (polled > 0);
		waiting = (polled < 0) && (errno == EINTR);
	}

	return ready;

}

static bool file_receive_wait (const Connection *connection, FileReceiveWait *wait) {

	const u64 start = file_receive_now ();
	const bool ready = file_receive_wait_bytes (connection, &wait->deadline);
	wait->waited += file_receive_now () - start;

	return ready;

}

// a file that failed with bytes still to come leaves them in its socket, where they would be read as packets:
// its connection is ended, like the one of a file that no one receives, and what it already received is discarded
static void file_receive_failed (
	Connection *connection, const FileHeader *file_header, const size_t file_data_len
) {

	if (connection && (file_data_len < file_header->len)) {
		connection->receive_handle.state = RECEIVE_HANDLE_STATE_LOST;

		(void) connection_drop_request (connection);
	}

}

// receives the rest of the file from the socket,
// it counts the bytes that were received, not the ones that were requested
static u8 file_receive_internal (
	Connection *connection, size_t filelen, int file_fd, const u32 min_rate
) {

	u8 retval = 1;

	int pipefds[2] = { -1, -1 };
	if (!pipe (pipefds)) {
		size_t len = filelen;

		FileReceiveWait wait = { file_receive_wait_timeout (connection), min_rate, 0, 0, { 0, 0 } };
		file_receive_wait_start (&wait);

		bool failed = false;
		while (!failed && len) {
			const size_t chunk = (len < FILES_RECEIVE_CHUNK_SIZE) ? len : FILES_RECEIVE_CHUNK_SIZE;

			ssize_t received = 0;
			if (!file_receive_wait (connection, &wait)) {
				failed = true;
			}

			else if (!file_receive_internal_receive (connection, pipefds[1], (int) chunk, &received)) {
				failed = file_receive_internal_move_all (pipefds[0], file_fd, (size_t) received);
				len -= (size_t) received;
				wait.received += (u64) received;

				// the wait starts again once the bytes were written: the time of the disk is not the one of the sender
				file_receive_wait_start (&wait);
			}

			else {
				// a read that brought no bytes of the file after their deadline ends it
				failed = !file_receive_internal_retry (received) || !socket_deadline_remaining (&wait.deadline);
			}
		}

		(void) close (pipefds[0]);
		(void) close (pipefds[1]);

		// a chunk that was received and not written, also the last one, is not a file that was saved
		if (!failed && !len) retval = 0;
	}

	return retval;

}

// writes every byte, write () can write less bytes than the ones requested
// returns 0 on success, 1 on error
static u8 file_receive_write_all (
	int file_fd, const char *data, size_t size
) {

	u8 retval = 0;

	while (!retval && size) {
		const ssize_t wrote = write (file_fd, data, size);
		if (wrote > 0) {
			data += wrote;
			size -= (size_t) wrote;
		}

		else if ((wrote < 0) && (errno == EINTR)) continue;

		else retval = 1;
	}

	return retval;

}

// with TLS the bytes of the socket are encrypted: they can not go to the file with splice (),
// they are decrypted to a buffer and written
static u8 file_receive_decrypted (
	Connection *connection, size_t filelen, int file_fd, const u32 min_rate
) {

	u8 retval = 1;

	char *buffer = (char *) malloc (FILES_RECEIVE_DECRYPTED_SIZE);
	if (buffer) {
		FileReceiveWait wait = { file_receive_wait_timeout (connection), min_rate, 0, 0, { 0, 0 } };
		file_receive_wait_start (&wait);

		bool failed = false;
		while (!failed && filelen) {
			const size_t chunk = (filelen < FILES_RECEIVE_DECRYPTED_SIZE) ? filelen : FILES_RECEIVE_DECRYPTED_SIZE;

			// the handler of the file request runs in the thread that reads the socket
			const u64 start = file_receive_now ();
			const ssize_t received = socket_receive_handler (connection->socket, buffer, chunk, 0);
			wait.waited += file_receive_now () - start;

			if (received > 0) {
				failed = file_receive_write_all (file_fd, buffer, (size_t) received);
				filelen -= (size_t) received;
				wait.received += (u64) received;

				// the read waits with the timeout of its socket, so the time of the file is checked after it
				if (filelen && file_receive_wait_is_over (&wait)) failed = true;

				// the wait starts again once the bytes were written: the time of the disk is not the one of the sender
				file_receive_wait_start (&wait);
			}

			else {
				// a read that brought no bytes of the file after their deadline ends it
				failed = !file_receive_internal_retry (received) || !socket_deadline_remaining (&wait.deadline);
			}
		}

		free (buffer);

		// a write that failed in the last piece left the file incomplete
		if (!failed && !filelen) retval = 0;
	}

	return retval;

}

// the rest of the file goes through splice (), or through the TLS of the socket
static u8 file_receive_select (
	Connection *connection, size_t filelen, int file_fd, const u32 min_rate
) {

	return connection->socket->tls ?
		file_receive_decrypted (connection, filelen, file_fd, min_rate) :
		file_receive_internal (connection, filelen, file_fd, min_rate);

}

// a file that was not received complete is removed, so no partial file is left with its name
static void file_receive_discard (char **saved_filename) {

	(void) unlink (*saved_filename);

	free (*saved_filename);
	*saved_filename = NULL;

}

// saves the file in the fd that was opened for it, and closes it
static u8 file_receive_with_fd (
	Connection *connection,
	FileHeader *file_header,
	const char *file_data, size_t file_data_len,
	int file_fd, const u32 min_rate, char **saved_filename
) {

	u8 retval = 1;

	// ssize_t received = splice (
	// 	connection->socket->sock_fd, NULL,
	// 	file_fd, NULL,
	// 	file_header->len,
	// 	0
	// );

	// we received some part of the file when reading packets,
	// they should be the first ones to be saved into the file
	// the bytes after the file belong to the next packets
	if (file_data_len > file_header->len) file_data_len = file_header->len;

	bool failed = false;
	if (file_data && file_data_len) {
		failed = file_receive_write_all (file_fd, file_data, file_data_len);
		if (failed) {
			cerver_log_error ("file_receive_with_fd () - write () has failed!");
			perror ("Error");
			cerver_log_line_break ();
		}
	}

	// the whole file was in the buffer, it was always an error before
	if (!failed && (file_data_len == file_header->len)) {
		retval = 0;
	}

	// there is still more data to be received
	else if (!failed) {
		size_t real_filelen = file_header->len - file_data_len;
		#ifdef FILES_DEBUG
		cerver_log_debug (
			"\nfilelen: %lu - file data len %zu = %zu\n\n",
			file_header->len, file_data_len, real_filelen
		);
		#endif
		if (!file_receive_select (
			connection,
			real_filelen,
			file_fd, min_rate
		)) {
			#ifdef FILES_DEBUG
			cerver_log_success ("file_receive_internal () has finished");
			#endif

			retval = 0;
		}
	}

	(void) close (file_fd);

	if (retval) {
		file_receive_discard (saved_filename);

		file_receive_failed (connection, file_header, file_data_len);
	}

	return retval;

}

static void file_receive_release_name (char **saved_filename) {

	free (*saved_filename);
	*saved_filename = NULL;

}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

// opens the file using an already created filename
// and use the fd to receive and save the file
// a file that already exists is never opened, so another upload can not overwrite it
u8 file_receive_actual (
	Client *client, Connection *connection,
	FileHeader *file_header,
	const char *file_data, size_t file_data_len,
	char **saved_filename
) {

	u8 retval = 1;

	int file_fd = open (*saved_filename, FILES_RECEIVE_OPEN_FLAGS, FILES_RECEIVE_FILE_MODE);
	if (file_fd > -1) {
		retval = file_receive_with_fd (
			connection, file_header, file_data, file_data_len, file_fd, FILE_RECEIVE_NO_MIN_RATE, saved_filename
		);
	}

	else {
		cerver_log_error ("file_receive_actual () - failed to open file");

		file_receive_release_name (saved_filename);
	}

	return retval;

}

#pragma GCC diagnostic pop

// opens "<path>/<time>-<random>-<filename>", taken tells if it failed because the name exists,
// errno is read before the name is released
static int file_receive_unique_attempt (
	const char *path, const time_t now, const char *filename,
	char **saved_filename, bool *taken
) {

	int file_fd = -1;
	*taken = false;

	*saved_filename = c_string_create (
		"%s/%ld-%d-%s",
		path, (long) now, random_int_in_range (0, FILE_RECEIVE_NAME_RANDOM_MAX), filename
	);

	if (*saved_filename) {
		file_fd = open (*saved_filename, FILES_RECEIVE_OPEN_FLAGS, FILES_RECEIVE_FILE_MODE);
		*taken = (file_fd < 0) && (errno == EEXIST);
		if (file_fd < 0) file_receive_release_name (saved_filename);
	}

	return file_fd;

}

// two files with the same name in the same second can get the same random number,
// the second one tries another number instead of overwriting the first one
// taken tells if it failed because every name that it tried exists
static int file_receive_unique_open (
	const char *path, const char *filename, char **saved_filename, bool *taken
) {

	int file_fd = -1;
	*taken = true;

	const time_t now = time (NULL);
	for (unsigned int attempt = 0; (file_fd < 0) && *taken && (attempt < FILE_RECEIVE_NAME_ATTEMPTS); attempt++) {
		file_fd = file_receive_unique_attempt (path, now, filename, saved_filename, taken);
	}

	return file_fd;

}

static void file_receive_unique_open_failed (const char *filename, const bool taken) {

	if (taken) {
		cerver_log_error (
			"file_receive_unique () - the %d names for %s already exist",
			FILE_RECEIVE_NAME_ATTEMPTS, filename
		);
	}

	else {
		cerver_log_error ("file_receive_unique () - failed to open a new file for %s", filename);
	}

}

u8 file_receive_unique (
	Connection *connection,
	FileHeader *file_header,
	const char *file_data, size_t file_data_len,
	const char *path, const u32 min_rate, char **saved_filename
) {

	u8 retval = 1;

	bool taken = false;
	int file_fd = file_receive_unique_open (path, file_header->filename, saved_filename, &taken);
	if (file_fd > -1) {
		retval = file_receive_with_fd (
			connection, file_header, file_data, file_data_len, file_fd, min_rate, saved_filename
		);
	}

	else {
		file_receive_unique_open_failed (file_header->filename, taken);

		file_receive_failed (connection, file_header, file_data_len);
	}

	return retval;

}

#pragma endregion
