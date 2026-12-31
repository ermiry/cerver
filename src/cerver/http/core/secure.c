#include <stdbool.h>
#include <stddef.h>

#include <errno.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/types.h>

#include "cerver/types/types.h"

#include "cerver/events/backend.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/secure.h"

#include "cerver/tls/internal.h"

#ifdef __cplusplus
	#define HTTP_SECURE_STATIC_ASSERT(condition, message)		static_assert (condition, message)
#else
	#define HTTP_SECURE_STATIC_ASSERT(condition, message)		_Static_assert (condition, message)
#endif

// what a loop reads of a socket at once is given whole to the TLS of its connection
HTTP_SECURE_STATIC_ASSERT (
	EVENT_BACKEND_BUFFER_SIZE <= TLS_INPUT_READ_SIZE,
	"A read of the backend of epoll does not fit in what a TLS connection takes at once"
);

#pragma region cursor

// the bytes of a part are in the same memory, after it
static const char *http_secure_part_data (const HttpConnectionOutput *output) {

	return (const char *) (output + 1);

}

size_t http_secure_part_left (const HttpConnectionOutput *output) {

	return (output->length - output->offset) + output->file_length;

}

// the parts whose bytes were all encrypted are passed over, and so are the ones with nothing left
static HttpConnectionOutput *http_secure_cipher_skip (HttpConnectionOutput *output, size_t *done) {

	while (output && (*done >= http_secure_part_left (output))) {
		*done -= http_secure_part_left (output);

		output = output->next;
	}

	return output;

}

HttpConnectionOutput *http_secure_cipher_part (
	HttpConnectionOutput *head, const size_t unsent, size_t *done
) {

	*done = unsent;

	return http_secure_cipher_skip (head, done);

}

size_t http_secure_part_advance (HttpConnectionOutput *output, const size_t plain) {

	const size_t bytes = output->length - output->offset;
	const size_t taken = (plain < bytes) ? plain : bytes;

	output->offset += taken;

	const size_t left = plain - taken;
	const size_t file_taken = (left < output->file_length) ? left : output->file_length;

	output->file_offset += (off_t) file_taken;
	output->file_length -= file_taken;

	return taken + file_taken;

}

#pragma endregion

#pragma region fill

// reads the next bytes of the file of a part, at most a record of them; a read that a signal stopped is done again
// returns 0 on success, HTTP_SECURE_FILE_SHORT when the file has less bytes than its part, the errno of the read
static int http_secure_file_read (
	const HttpConnectionOutput *output, const size_t skipped, HttpFileTaken *taken, char *buffer, size_t *read_size
) {

	int error = 0;

	const size_t left = output->file_length - skipped;
	const size_t size = (left < TLS_RECORD_PLAINTEXT_SIZE) ? left : TLS_RECORD_PLAINTEXT_SIZE;

	const int file = http_connection_output_file_take (output, taken);

	ssize_t result = 0;
	if (file > -1) {
		do {
			result = pread (file, buffer, size, output->file_offset + (off_t) skipped);
		} while ((result < 0) && (errno == EINTR));
	}

	if (result > 0) *read_size = (size_t) result;
	else error = result ? errno : HTTP_SECURE_FILE_SHORT;

	return error;

}

// the next plaintext of a part: its own bytes first, then the ones of its file
static int http_secure_part_plain (
	const HttpConnectionOutput *output, const size_t done, HttpFileTaken *taken, char *file_buffer,
	const char **data, size_t *size
) {

	int error = 0;

	const size_t bytes = output->length - output->offset;

	if (done < bytes) {
		*data = http_secure_part_data (output) + output->offset + done;
		*size = bytes - done;
	}

	else {
		*data = file_buffer;

		error = http_secure_file_read (output, done - bytes, taken, file_buffer, size);
	}

	return error;

}

int http_secure_fill (
	TlsConnection *tls, HttpConnectionOutput *head, char *file_buffer, size_t *unsent, bool *whole
) {

	int error = 0;

	HttpFileTaken taken;
	taken.descriptor = HTTP_FILE_CLOSED;

	size_t done = 0;
	HttpConnectionOutput *output = http_secure_cipher_part (head, *unsent, &done);

	while (!error && output && (tls_connection_output_waiting (tls) <= TLS_OUTPUT_MARK)) {
		const char *data = NULL;
		size_t size = 0;

		error = http_secure_part_plain (output, done, &taken, file_buffer, &data, &size);

		// the mark was checked: a session that takes nothing failed, or its close_notify was written
		size_t written = 0;
		if (!error && (tls_connection_write (tls, data, size, &written) != TLS_STEP_DONE)) error = EPROTO;

		if (!error) {
			*unsent += written;

			done += written;

			output = http_secure_cipher_skip (output, &done);
		}
	}

	http_file_leave (&taken);

	*whole = !error && !output;

	return error;

}

#pragma endregion

#pragma region send

void http_secure_send_now (TlsConnection *tls, const int fd) {

	size_t length = 0;
	const char *data = tls_connection_output_peek (tls, &length);

	if (data) {
		const ssize_t sent = send (fd, data, length, MSG_NOSIGNAL | MSG_DONTWAIT);

		(void) tls_connection_output_sent (tls, (sent > 0) ? (size_t) sent : 0);
	}

}

#pragma endregion
