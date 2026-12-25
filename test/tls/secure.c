#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <errno.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/types.h>

#include <cerver/types/types.h>

#include "cerver/http/core/connection.h"
#include "cerver/http/core/secure.h"

#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

// what the transport of TLS of the event loops does with the output of a connection, without a loop: a cerver
// encrypts the parts of an output and a client reads them

#define SECURE_TEST_SERVER_NAME			"localhost"
#define SECURE_TEST_DESTINATION			"localhost:443"

// the bytes of a pattern that never repeats inside a record
#define SECURE_TEST_PATTERN_SIZE		251

// a piece that is not a divisor of the size of a block: the sends of a socket that takes little
#define SECURE_TEST_PIECE				1000

// the sizes of some parts: small ones, that share a record, and one of more than a record
#define SECURE_TEST_SMALL				10
#define SECURE_TEST_MEDIUM				700
#define SECURE_TEST_RECORDS				((2 * TLS_RECORD_PLAINTEXT_SIZE) + 77)

// an output of more bytes than the mark of the output of a TLS: 2^20
#define SECURE_TEST_LARGE				1048576

// a file of more than that, and one that has less bytes than its part says
#define SECURE_TEST_FILE_SIZE			(SECURE_TEST_LARGE + 4099)
#define SECURE_TEST_FILE_MISSING		33
#define SECURE_TEST_FILE_TEMPLATE		"/tmp/cerver-secure-XXXXXX"
#define SECURE_TEST_FILE_PATH_SIZE		64

// the rounds of a transfer are never more than these
#define SECURE_TEST_ROUNDS_MAX			(1 << 14)

static const TestCertificates *secure_certificates = NULL;

// a cerver and a client that only share their bytes, after their handshake
typedef struct SecurePair {

	CryptoTlsContext *server_context;
	CryptoTlsContext *client_context;

	TlsConnection *server;
	TlsConnection *client;

	// what the client read
	char *received;
	size_t received_size;
	size_t received_capacity;

} SecurePair;

#pragma region pair

static CryptoTlsContext *secure_context (TlsSettings *settings, const bool server) {

	char error[TLS_ERROR_SIZE] = { 0 };

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (
		settings, server, server, error, sizeof (error)
	);

	if (!context) (void) fprintf (stderr, "%s\n", error);
	test_check_ptr (context);

	return context;

}

// gives what one connection wrote to the other, in pieces
// returns the plaintext bytes that the output of the first one counted as sent
static size_t secure_move (TlsConnection *from, TlsConnection *to, const size_t piece) {

	size_t plain = 0;

	size_t length = 0;
	const char *bytes = NULL;
	while ((bytes = tls_connection_output_peek (from, &length)) != NULL) {
		const size_t size = (piece && (piece < length)) ? piece : length;

		test_check_true (tls_connection_feed (to, bytes, size));

		plain += tls_connection_output_sent (from, size);
	}

	return plain;

}

static void secure_pair_create (SecurePair *pair, const size_t capacity) {

	(void) memset (pair, 0, sizeof (SecurePair));

	TlsSettings *server = tls_settings_create ();
	TlsSettings *client = tls_settings_create ();
	test_check_ptr (server);
	test_check_ptr (client);

	test_check_unsigned_eq (
		tls_settings_add_certificate (server, secure_certificates->server_chain, secure_certificates->server_key),
		0, NULL
	);
	test_check_unsigned_eq (tls_settings_set_ca (client, secure_certificates->authority, NULL), 0, NULL);

	pair->server_context = secure_context (server, true);
	pair->client_context = secure_context (client, false);

	tls_settings_delete (server);
	tls_settings_delete (client);

	pair->server = tls_connection_create (pair->server_context, true, NULL, NULL, NULL);
	pair->client = tls_connection_create (
		pair->client_context, false, SECURE_TEST_SERVER_NAME, SECURE_TEST_DESTINATION, NULL
	);

	test_check_ptr (pair->server);
	test_check_ptr (pair->client);

	TlsStep server_step = TLS_STEP_READ;
	TlsStep client_step = TLS_STEP_READ;

	size_t moved = 1;
	for (unsigned int round = 0; moved && (round < SECURE_TEST_ROUNDS_MAX); round++) {
		moved = 0;

		if (client_step == TLS_STEP_READ) client_step = tls_connection_handshake (pair->client);
		moved += tls_connection_output_waiting (pair->client);
		(void) secure_move (pair->client, pair->server, 0);

		if (server_step == TLS_STEP_READ) server_step = tls_connection_handshake (pair->server);
		moved += tls_connection_output_waiting (pair->server);
		(void) secure_move (pair->server, pair->client, 0);
	}

	test_check_int_eq (server_step, TLS_STEP_DONE, "the handshake of the cerver did not end");
	test_check_int_eq (client_step, TLS_STEP_DONE, "the handshake of the client did not end");

	pair->received = (char *) malloc (capacity ? capacity : 1);
	test_check_ptr (pair->received);
	pair->received_capacity = capacity;

}

static void secure_pair_delete (SecurePair *pair) {

	tls_connection_delete (pair->server);
	tls_connection_delete (pair->client);

	cerver_crypto_provider_tls_context_release (pair->server_context);
	cerver_crypto_provider_tls_context_release (pair->client_context);

	free (pair->received);

}

// the client reads what it has until it asks for more; returns its last step
static TlsStep secure_pair_read (SecurePair *pair) {

	TlsStep step = TLS_STEP_DONE;

	while (
		((step == TLS_STEP_DONE) || (step == TLS_STEP_AGAIN))
		&& (pair->received_size < pair->received_capacity)
	) {
		size_t read = 0;
		step = tls_connection_read (
			pair->client, pair->received + pair->received_size, pair->received_capacity - pair->received_size, &read
		);

		pair->received_size += read;
	}

	return step;

}

#pragma endregion

#pragma region parts

static char secure_pattern (const size_t index) {

	return (char) (index % SECURE_TEST_PATTERN_SIZE);

}

// a part with these bytes of the pattern from a position, and room for more; without a file
static HttpConnectionOutput *secure_part (const size_t length, const size_t room, const size_t start) {

	HttpConnectionOutput *output = (HttpConnectionOutput *) calloc (1, sizeof (HttpConnectionOutput) + length + room);
	test_check_ptr (output);

	output->capacity = sizeof (HttpConnectionOutput) + length + room;
	output->length = length;
	output->file = -1;

	char *bytes = (char *) (output + 1);
	for (size_t index = 0; index < length; index++) bytes[index] = secure_pattern (start + index);

	return output;

}

// the parts of an output, in their order
static HttpConnectionOutput *secure_parts_link (HttpConnectionOutput **parts, const size_t n_parts) {

	for (size_t index = 0; (index + 1) < n_parts; index++) parts[index]->next = parts[index + 1];

	return n_parts ? parts[0] : NULL;

}

static void secure_parts_delete (HttpConnectionOutput **parts, const size_t n_parts) {

	for (size_t index = 0; index < n_parts; index++) free (parts[index]);

}

// what the loop of a connection does when bytes left: the parts of the head that they were of are counted
// returns the first part with something left
static HttpConnectionOutput *secure_parts_advance (HttpConnectionOutput *head, size_t plain) {

	while (head) {
		plain -= http_secure_part_advance (head, plain);

		if (http_secure_part_left (head)) break;

		head = head->next;
	}

	test_check_unsigned_eq ((unsigned int) plain, 0, "more bytes left than the output had");

	return head;

}

// encrypts and sends an output until nothing is left of it, as the loop does: a fill, a send of a piece, the
// bytes that left; the client reads between them
// returns the first part with something left, NULL when all of it left
static HttpConnectionOutput *secure_transfer (
	SecurePair *pair, HttpConnectionOutput *head, char *file_buffer, size_t *unsent, const size_t piece
) {

	bool whole = false;
	unsigned int rounds = 0;

	while ((!whole || *unsent) && (rounds < SECURE_TEST_ROUNDS_MAX)) {
		test_check_int_eq (http_secure_fill (pair->server, head, file_buffer, unsent, &whole), 0, NULL);

		// what waits in the output of a TLS never passes its mark by more than a record
		test_check_true (tls_connection_output_waiting (pair->server) <= (TLS_OUTPUT_MARK + TLS_BLOCK_SIZE));

		const size_t plain = secure_move (pair->server, pair->client, piece);
		test_check_true (plain <= *unsent);

		*unsent -= plain;
		head = secure_parts_advance (head, plain);

		(void) secure_pair_read (pair);

		rounds += 1;
	}

	test_check (rounds < SECURE_TEST_ROUNDS_MAX, "the output never ended");

	return head;

}

static void secure_check_received (const SecurePair *pair, const size_t size) {

	test_check_unsigned_eq ((unsigned int) pair->received_size, (unsigned int) size, "the client did not read all");

	bool equal = (pair->received_size == size);
	for (size_t index = 0; equal && (index < size); index++) {
		equal = (pair->received[index] == secure_pattern (index));
	}

	test_check (equal, "the bytes that the client read are not the ones of the output");

}

#pragma endregion

#pragma region cursor

// what was encrypted is the start of what the output has left: the next byte to encrypt is found from its head,
// and the parts with nothing left are passed over
static void test_secure_cursor (void) {

	HttpConnectionOutput *parts[] = {
		secure_part (SECURE_TEST_SMALL, 0, 0),
		secure_part (0, 0, 0),
		secure_part (SECURE_TEST_SMALL, 0, 0),
		secure_part (SECURE_TEST_SMALL, 0, 0)
	};

	const size_t n_parts = sizeof (parts) / sizeof (parts[0]);
	HttpConnectionOutput *head = secure_parts_link (parts, n_parts);

	// the third one also has a file, that is never read here
	parts[2]->file_length = SECURE_TEST_MEDIUM;

	size_t done = SECURE_TEST_MEDIUM;
	test_check_null_ptr (http_secure_cipher_part (NULL, 0, &done));

	test_check_ptr_eq (http_secure_cipher_part (head, 0, &done), parts[0]);
	test_check_unsigned_eq ((unsigned int) done, 0, NULL);

	test_check_ptr_eq (http_secure_cipher_part (head, SECURE_TEST_SMALL - 1, &done), parts[0]);
	test_check_unsigned_eq ((unsigned int) done, SECURE_TEST_SMALL - 1, NULL);

	// the first one was encrypted whole: the empty one after it is not where the cursor is
	test_check_ptr_eq (http_secure_cipher_part (head, SECURE_TEST_SMALL, &done), parts[2]);
	test_check_unsigned_eq ((unsigned int) done, 0, NULL);

	// inside the file of the third one
	test_check_ptr_eq (http_secure_cipher_part (head, (2 * SECURE_TEST_SMALL) + 3, &done), parts[2]);
	test_check_unsigned_eq ((unsigned int) done, SECURE_TEST_SMALL + 3, NULL);

	test_check_ptr_eq (
		http_secure_cipher_part (head, (2 * SECURE_TEST_SMALL) + SECURE_TEST_MEDIUM, &done), parts[3]
	);
	test_check_unsigned_eq ((unsigned int) done, 0, NULL);

	test_check_null_ptr (http_secure_cipher_part (head, (3 * SECURE_TEST_SMALL) + SECURE_TEST_MEDIUM, &done));

	// a part of which some bytes were sent has only the rest left
	parts[0]->offset = SECURE_TEST_SMALL - 2;
	test_check_unsigned_eq ((unsigned int) http_secure_part_left (parts[0]), 2, NULL);
	test_check_ptr_eq (http_secure_cipher_part (head, 2, &done), parts[2]);

	// an empty part at the head
	test_check_ptr_eq (http_secure_cipher_part (parts[1], 0, &done), parts[2]);
	test_check_unsigned_eq ((unsigned int) done, 0, NULL);

	secure_parts_delete (parts, n_parts);

}

// the bytes that left are of the bytes of a part first, then of its file; never more than it has left
static void test_secure_advance (void) {

	HttpConnectionOutput *output = secure_part (SECURE_TEST_SMALL, 0, 0);
	output->file_offset = SECURE_TEST_MEDIUM;
	output->file_length = SECURE_TEST_SMALL;

	test_check_unsigned_eq ((unsigned int) http_secure_part_advance (output, 3), 3, NULL);
	test_check_unsigned_eq ((unsigned int) output->offset, 3, NULL);
	test_check_unsigned_eq ((unsigned int) output->file_length, SECURE_TEST_SMALL, NULL);

	test_check_unsigned_eq ((unsigned int) http_secure_part_advance (output, SECURE_TEST_SMALL), SECURE_TEST_SMALL, NULL);
	test_check_unsigned_eq ((unsigned int) output->offset, SECURE_TEST_SMALL, NULL);
	test_check_unsigned_eq ((unsigned int) output->file_offset, SECURE_TEST_MEDIUM + 3, NULL);
	test_check_unsigned_eq ((unsigned int) output->file_length, SECURE_TEST_SMALL - 3, NULL);

	test_check_unsigned_eq (
		(unsigned int) http_secure_part_advance (output, SECURE_TEST_MEDIUM), SECURE_TEST_SMALL - 3, NULL
	);
	test_check_unsigned_eq ((unsigned int) http_secure_part_left (output), 0, NULL);
	test_check_unsigned_eq ((unsigned int) output->file_offset, SECURE_TEST_MEDIUM + SECURE_TEST_SMALL, NULL);

	test_check_unsigned_eq ((unsigned int) http_secure_part_advance (output, 1), 0, NULL);

	free (output);

}

#pragma endregion

#pragma region fill

// parts of many sizes, with empty ones between them: small ones share a record and a large one takes many, the
// client reads the bytes of all in their order, and the parts are only counted as sent when their bytes left
static void secure_fill_parts (const size_t piece) {

	const size_t sizes[] = {
		SECURE_TEST_SMALL, 0, SECURE_TEST_MEDIUM, SECURE_TEST_RECORDS, 0, 0, SECURE_TEST_SMALL, 1
	};

	const size_t n_parts = sizeof (sizes) / sizeof (sizes[0]);
	HttpConnectionOutput *parts[sizeof (sizes) / sizeof (sizes[0])];

	size_t total = 0;
	for (size_t index = 0; index < n_parts; index++) {
		parts[index] = secure_part (sizes[index], 0, total);

		total += sizes[index];
	}

	HttpConnectionOutput *head = secure_parts_link (parts, n_parts);

	SecurePair pair;
	secure_pair_create (&pair, total);

	// nothing was changed in the parts when they were encrypted
	size_t unsent = 0;
	bool whole = false;
	test_check_int_eq (http_secure_fill (pair.server, head, NULL, &unsent, &whole), 0, NULL);
	test_check_true (whole);
	test_check_unsigned_eq ((unsigned int) unsent, (unsigned int) total, NULL);

	for (size_t index = 0; index < n_parts; index++) {
		test_check_unsigned_eq ((unsigned int) parts[index]->offset, 0, NULL);
	}

	// nothing more to encrypt: a fill writes nothing
	const size_t waiting = tls_connection_output_waiting (pair.server);
	test_check_int_eq (http_secure_fill (pair.server, head, NULL, &unsent, &whole), 0, NULL);
	test_check_unsigned_eq ((unsigned int) tls_connection_output_waiting (pair.server), (unsigned int) waiting, NULL);

	test_check_null_ptr (secure_transfer (&pair, head, NULL, &unsent, piece));
	test_check_unsigned_eq ((unsigned int) unsent, 0, NULL);

	for (size_t index = 0; index < n_parts; index++) {
		test_check_unsigned_eq ((unsigned int) http_secure_part_left (parts[index]), 0, NULL);
	}

	secure_check_received (&pair, total);

	secure_pair_delete (&pair);
	secure_parts_delete (parts, n_parts);

}

static void test_secure_fill_parts (void) {

	secure_fill_parts (0);
	secure_fill_parts (SECURE_TEST_PIECE);
	secure_fill_parts (1);

}

// the loop adds bytes to the last part of an output after it was encrypted, also while its bytes are being sent:
// the bytes that were added are encrypted from where the part was left
static void test_secure_fill_joined (void) {

	HttpConnectionOutput *parts[] = {
		secure_part (SECURE_TEST_MEDIUM, 0, 0),
		secure_part (SECURE_TEST_SMALL, SECURE_TEST_MEDIUM, SECURE_TEST_MEDIUM)
	};

	const size_t n_parts = sizeof (parts) / sizeof (parts[0]);
	HttpConnectionOutput *head = secure_parts_link (parts, n_parts);
	const size_t total = (2 * SECURE_TEST_MEDIUM) + SECURE_TEST_SMALL;

	SecurePair pair;
	secure_pair_create (&pair, total);

	size_t unsent = 0;
	bool whole = false;
	test_check_int_eq (http_secure_fill (pair.server, head, NULL, &unsent, &whole), 0, NULL);
	test_check_true (whole);

	// a piece of what was encrypted leaves: less than the first record, so no plaintext is counted
	size_t length = 0;
	const char *bytes = tls_connection_output_peek (pair.server, &length);
	test_check_ptr (bytes);
	test_check_true (length > SECURE_TEST_SMALL);
	test_check_true (tls_connection_feed (pair.client, bytes, SECURE_TEST_SMALL));
	test_check_unsigned_eq ((unsigned int) tls_connection_output_sent (pair.server, SECURE_TEST_SMALL), 0, NULL);

	// the join
	char *joined = (char *) (parts[1] + 1) + parts[1]->length;
	for (size_t index = 0; index < SECURE_TEST_MEDIUM; index++) {
		joined[index] = secure_pattern (SECURE_TEST_MEDIUM + SECURE_TEST_SMALL + index);
	}

	parts[1]->length += SECURE_TEST_MEDIUM;

	size_t done = 0;
	test_check_ptr_eq (http_secure_cipher_part (head, unsent, &done), parts[1]);
	test_check_unsigned_eq ((unsigned int) done, SECURE_TEST_SMALL, NULL);

	test_check_null_ptr (secure_transfer (&pair, head, NULL, &unsent, SECURE_TEST_PIECE));

	secure_check_received (&pair, total);

	secure_pair_delete (&pair);
	secure_parts_delete (parts, n_parts);

}

// an output of more bytes than the output of a TLS takes: a fill stops at its mark and goes on from there once
// bytes left, the part is the same one all the time
static void test_secure_fill_mark (void) {

	HttpConnectionOutput *parts[] = { secure_part (SECURE_TEST_LARGE, 0, 0) };
	HttpConnectionOutput *head = secure_parts_link (parts, 1);

	SecurePair pair;
	secure_pair_create (&pair, SECURE_TEST_LARGE);

	size_t unsent = 0;
	bool whole = true;
	test_check_int_eq (http_secure_fill (pair.server, head, NULL, &unsent, &whole), 0, NULL);
	test_check_false (whole);
	test_check_true (unsent > TLS_OUTPUT_MARK / 2);
	test_check_true (unsent <= (TLS_OUTPUT_MARK + TLS_RECORD_PLAINTEXT_SIZE));

	// without a send, another fill encrypts nothing more
	const size_t encrypted = unsent;
	test_check_int_eq (http_secure_fill (pair.server, head, NULL, &unsent, &whole), 0, NULL);
	test_check_unsigned_eq ((unsigned int) unsent, (unsigned int) encrypted, NULL);

	test_check_null_ptr (secure_transfer (&pair, head, NULL, &unsent, SECURE_TEST_PIECE));

	secure_check_received (&pair, SECURE_TEST_LARGE);

	secure_pair_delete (&pair);
	secure_parts_delete (parts, 1);

}

// a file with the pattern from a position, open to be read; its path is removed at once
static int secure_file (const size_t size, const size_t start) {

	char path[SECURE_TEST_FILE_PATH_SIZE] = SECURE_TEST_FILE_TEMPLATE;

	const int fd = mkstemp (path);
	test_check_true (fd >= 0);
	(void) unlink (path);

	char *bytes = (char *) malloc (size ? size : 1);
	test_check_ptr (bytes);
	for (size_t index = 0; index < size; index++) bytes[index] = secure_pattern (start + index);

	test_check_true (write (fd, bytes, size) == (ssize_t) size);

	free (bytes);

	return fd;

}

// the head of a response and its file, of more than the output of a TLS takes, with sends of a piece: the file is
// read from its position as it is encrypted, and its position only moves with the bytes that left
static void test_secure_fill_file (void) {

	// the part sends the file from a position, not from its start
	const size_t skipped = SECURE_TEST_SMALL;

	HttpConnectionOutput *parts[] = {
		secure_part (SECURE_TEST_MEDIUM, 0, 0),
		secure_part (0, 0, 0)
	};

	parts[1]->file = secure_file (skipped + SECURE_TEST_FILE_SIZE, SECURE_TEST_MEDIUM - skipped);
	parts[1]->file_offset = (off_t) skipped;
	parts[1]->file_length = SECURE_TEST_FILE_SIZE;

	HttpConnectionOutput *head = secure_parts_link (parts, 2);
	const size_t total = SECURE_TEST_MEDIUM + SECURE_TEST_FILE_SIZE;

	char *file_buffer = (char *) malloc (TLS_RECORD_PLAINTEXT_SIZE);
	test_check_ptr (file_buffer);

	SecurePair pair;
	secure_pair_create (&pair, total);

	size_t unsent = 0;
	bool whole = true;
	test_check_int_eq (http_secure_fill (pair.server, head, file_buffer, &unsent, &whole), 0, NULL);
	test_check_false (whole);
	test_check_true (unsent > SECURE_TEST_MEDIUM);

	// nothing left yet: the file is where it was
	test_check_unsigned_eq ((unsigned int) parts[1]->file_offset, (unsigned int) skipped, NULL);
	test_check_unsigned_eq ((unsigned int) parts[1]->file_length, SECURE_TEST_FILE_SIZE, NULL);

	test_check_null_ptr (secure_transfer (&pair, head, file_buffer, &unsent, SECURE_TEST_PIECE));

	test_check_unsigned_eq ((unsigned int) parts[1]->file_offset, (unsigned int) (skipped + SECURE_TEST_FILE_SIZE), NULL);

	secure_check_received (&pair, total);

	secure_pair_delete (&pair);
	(void) close (parts[1]->file);
	secure_parts_delete (parts, 2);
	free (file_buffer);

}

// a file with less bytes than its part says fails the output: the head of its response already promised them.
// A file that can not be read fails it with its errno
static void test_secure_fill_file_short (void) {

	HttpConnectionOutput *parts[] = { secure_part (SECURE_TEST_SMALL, 0, 0) };
	HttpConnectionOutput *head = secure_parts_link (parts, 1);

	parts[0]->file = secure_file (SECURE_TEST_MEDIUM, SECURE_TEST_SMALL);
	parts[0]->file_length = SECURE_TEST_MEDIUM + SECURE_TEST_FILE_MISSING;

	char *file_buffer = (char *) malloc (TLS_RECORD_PLAINTEXT_SIZE);
	test_check_ptr (file_buffer);

	SecurePair pair;
	secure_pair_create (&pair, SECURE_TEST_SMALL + SECURE_TEST_MEDIUM);

	size_t unsent = 0;
	bool whole = true;
	test_check_int_eq (http_secure_fill (pair.server, head, file_buffer, &unsent, &whole), HTTP_SECURE_FILE_SHORT, NULL);
	test_check_false (whole);

	// what the file had was encrypted, and its part was not changed
	test_check_unsigned_eq ((unsigned int) unsent, SECURE_TEST_SMALL + SECURE_TEST_MEDIUM, NULL);
	test_check_unsigned_eq ((unsigned int) parts[0]->file_length, SECURE_TEST_MEDIUM + SECURE_TEST_FILE_MISSING, NULL);

	secure_pair_delete (&pair);

	// a file that was closed
	(void) close (parts[0]->file);

	secure_pair_create (&pair, 1);

	unsent = SECURE_TEST_SMALL;
	test_check_int_eq (http_secure_fill (pair.server, head, file_buffer, &unsent, &whole), EBADF, NULL);
	test_check_false (whole);
	test_check_unsigned_eq ((unsigned int) unsent, SECURE_TEST_SMALL, NULL);

	secure_pair_delete (&pair);
	secure_parts_delete (parts, 1);
	free (file_buffer);

}

// a session whose close_notify was written takes no more bytes: the output fails, and nothing is counted
static void test_secure_fill_closed (void) {

	HttpConnectionOutput *parts[] = { secure_part (SECURE_TEST_MEDIUM, 0, 0) };
	HttpConnectionOutput *head = secure_parts_link (parts, 1);

	SecurePair pair;
	secure_pair_create (&pair, 1);

	test_check_int_eq (tls_connection_close (pair.server), TLS_STEP_DONE, NULL);

	size_t unsent = 0;
	bool whole = true;
	test_check_int_eq (http_secure_fill (pair.server, head, NULL, &unsent, &whole), EPROTO, NULL);
	test_check_false (whole);
	test_check_unsigned_eq ((unsigned int) unsent, 0, NULL);

	// without parts there is nothing to fail
	test_check_int_eq (http_secure_fill (pair.server, NULL, NULL, &unsent, &whole), 0, NULL);
	test_check_true (whole);

	secure_pair_delete (&pair);
	secure_parts_delete (parts, 1);

}

#pragma endregion

#pragma region send

// what a TLS has is sent to its socket once: the close_notify of a cerver reaches its client, and the output
// has nothing left
static void test_secure_send_now (void) {

	int sockets[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, sockets), 0, NULL);

	SecurePair pair;
	secure_pair_create (&pair, 1);

	// nothing to send: nothing is written
	http_secure_send_now (pair.server, sockets[0]);

	test_check_int_eq (tls_connection_close (pair.server), TLS_STEP_DONE, NULL);
	const size_t waiting = tls_connection_output_waiting (pair.server);
	test_check_true (waiting > 0);

	http_secure_send_now (pair.server, sockets[0]);
	test_check_unsigned_eq ((unsigned int) tls_connection_output_waiting (pair.server), 0, NULL);

	char record[TLS_BLOCK_SIZE];
	const ssize_t received = recv (sockets[1], record, sizeof (record), MSG_DONTWAIT);
	test_check_true (received == (ssize_t) waiting);

	if (received > 0) test_check_true (tls_connection_feed (pair.client, record, (size_t) received));
	test_check_int_eq (secure_pair_read (&pair), TLS_STEP_CLOSED, NULL);

	// a socket that takes nothing: what was not sent stays, and nothing fails
	(void) close (sockets[1]);
	(void) close (sockets[0]);

	secure_pair_delete (&pair);

}

#pragma endregion

void tls_tests_secure (const TestCertificates *certificates) {

	secure_certificates = certificates;

	(void) printf ("Testing TLS secure...\n");

	test_run (test_secure_cursor);
	test_run (test_secure_advance);
	test_run (test_secure_fill_parts);
	test_run (test_secure_fill_joined);
	test_run (test_secure_fill_mark);
	test_run (test_secure_fill_file);
	test_run (test_secure_fill_file_short);
	test_run (test_secure_fill_closed);
	test_run (test_secure_send_now);

}
