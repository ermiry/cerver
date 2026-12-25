#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cerver/core/cerver.h>
#include <cerver/core/listener.h>
#include <cerver/events/events.h>
#include "cerver/events/internal.h"

#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>
#include "cerver/tls/internal.h"

#include "../handler.h"
#include "fuzz.h"

// bytes to a connection with TLS of an event loop, over a socket: the loop reads them in pieces, its TLS takes
// their records and what they decrypt to is parsed and handled as in the target of the loop without TLS
// the first byte selects what the bytes are, and whether the handlers run in the loop itself:
// - the plaintext of a client of OpenSSL whose handshake ended, in records of a size and some of them in each
//   send, so a read of the loop has many records and its connection takes them one by one
// - changes to the hello of that client, a byte each, and its handshake goes on from what the cerver answers
// - what a client sends as it is after its handshake ended, without its session: records that nobody encrypted
// the second byte selects the size of the records or of the pieces, the records of each send, and whether the
// client ends its session with its close_notify before it ends its socket
// the backend of the loop is the one that CERVER_TEST_BACKEND asks for (test/handler.h)

#define SECURE_HEADER_SIZE				2

#define SECURE_MODE_SESSION				0
#define SECURE_MODE_HELLO				1
#define SECURE_MODE_RAW					2
#define SECURE_MODES					3

// the bit of the first byte that runs the handlers in the loop
#define SECURE_HANDLERS_BIT				0x80

// the second byte: the size of its pieces, the records of each send and its close_notify
#define SECURE_PIECE_MASK				0x07
#define SECURE_RECORDS_SHIFT			3
#define SECURE_RECORDS_MASK				0x03
#define SECURE_CLOSE_BIT				0x20

#define SECURE_PIECE_SIZES				8

// the steps that the loop takes at most to end a connection whose client is done, and some more for each byte
#define SECURE_STEPS_MAX				64
#define SECURE_STEPS_PER_BYTE			4

// the steps that the loop takes after each send of its client
#define SECURE_STEPS_PER_SEND			2

// the flights of a handshake, at most
#define SECURE_HANDSHAKE_ROUNDS			32

// the changes of a hello, at most, and the bytes of each one: the two of its place and its value
#define SECURE_HELLO_CHANGES			64
#define SECURE_HELLO_CHANGE_SIZE		3
#define SECURE_HELLO_SIZE				(1 << 12)
#define SECURE_BYTE_BITS				8

#define SECURE_WIRE_SIZE				(1 << 14)

// the days of the certificate of the fuzzer
#define SECURE_VALID_SECONDS			(60L * 60L * 24L * 365L)

#define SECURE_PATH_SIZE				256

static const size_t secure_piece_sizes[SECURE_PIECE_SIZES] = { 1, 2, 5, 7, 64, 512, 4096, 1 << 14 };

static EventDispatcher secure_dispatcher;
static EventLoop *secure_events = NULL;

static SSL_CTX *secure_client_context = NULL;

static char secure_chain[SECURE_PATH_SIZE];
static char secure_key[SECURE_PATH_SIZE];

#pragma region cerver

static void secure_write_certificate (void) {

	EVP_PKEY *key = EVP_EC_gen ("P-256");
	X509 *certificate = X509_new ();

	(void) X509_set_version (certificate, 2);
	(void) ASN1_INTEGER_set (X509_get_serialNumber (certificate), 1);
	(void) X509_gmtime_adj (X509_getm_notBefore (certificate), 0);
	(void) X509_gmtime_adj (X509_getm_notAfter (certificate), SECURE_VALID_SECONDS);
	(void) X509_set_pubkey (certificate, key);

	X509_NAME *name = X509_get_subject_name (certificate);
	(void) X509_NAME_add_entry_by_txt (name, "CN", MBSTRING_ASC, (const unsigned char *) "localhost", -1, -1, 0);
	(void) X509_set_issuer_name (certificate, name);

	X509V3_CTX context;
	X509V3_set_ctx_nodb (&context);
	X509V3_set_ctx (&context, certificate, certificate, NULL, NULL, 0);
	X509_EXTENSION *extension = X509V3_EXT_conf_nid (NULL, &context, NID_subject_alt_name, "DNS:localhost");
	(void) X509_add_ext (certificate, extension, -1);
	X509_EXTENSION_free (extension);

	(void) X509_sign (certificate, key, EVP_sha256 ());

	(void) snprintf (secure_chain, sizeof (secure_chain), "/tmp/cerver-fuzz-secure-%d.pem", (int) getpid ());
	(void) snprintf (secure_key, sizeof (secure_key), "/tmp/cerver-fuzz-secure-%d.key", (int) getpid ());

	FILE *file = fopen (secure_chain, "w");
	if (file) { (void) PEM_write_X509 (file, certificate); (void) fclose (file); }

	file = fopen (secure_key, "w");
	if (file) { (void) PEM_write_PrivateKey (file, key, NULL, NULL, 0, NULL, NULL); (void) fclose (file); }

	X509_free (certificate);
	EVP_PKEY_free (key);

}

// the cerver is the one of the other targets, without its WebSocket endpoint and with TLS, that is started as
// cerver_start () does; its loop is made after it, so its connections start with their handshake
static void secure_create (void) {

	if (secure_events) return;

	fuzz_web_sockets = false;

	fuzz_cerver_create ();

	// a response that does not fit in the socket fails instead of waiting for its client
	cerver_set_send_timeout (fuzz_cerver, FUZZ_SEND_TIMEOUT_SECONDS);

	cerver_http_set_keep_alive ((HttpCerver *) fuzz_cerver->cerver_data, true);

	cerver_set_events_backend (fuzz_cerver, test_events_backend ());

	secure_write_certificate ();

	TlsSettings *settings = tls_settings_create ();
	if (!settings || tls_settings_add_certificate (settings, secure_chain, secure_key)) abort ();

	if (cerver_set_tls (fuzz_cerver, settings) || cerver_tls_start (fuzz_cerver)) abort ();

	(void) unlink (secure_chain);
	(void) unlink (secure_key);

	// the client does not check the certificate of the cerver: the one of the fuzzer is signed by itself
	secure_client_context = SSL_CTX_new (TLS_client_method ());
	if (!secure_client_context) abort ();

	event_dispatcher_inline (&secure_dispatcher);

	secure_events = event_loop_create (fuzz_cerver, &secure_dispatcher);
	if (!secure_events) abort ();

}

#pragma endregion

#pragma region client

// a client of OpenSSL over the socket of a connection of the loop
typedef struct SecureClient {

	int fd;
	SSL *ssl;

	// what the cerver sent, and what the client sends
	BIO *input;
	BIO *output;

	bool established;

	// its session takes what the cerver sends: false once it sends bytes that its session did not write
	bool listens;

} SecureClient;

static bool secure_is_open (void) {

	return event_loop_connections (secure_events) > 0;

}

static void secure_steps (void) {

	for (unsigned int step = 0; step < SECURE_STEPS_PER_SEND; step++) (void) event_loop_step (secure_events, 0);

}

// what the cerver sent is given to the session of the client, or dropped when it does not listen anymore
static void secure_client_receive (SecureClient *client) {

	char wire[SECURE_WIRE_SIZE];

	ssize_t received = 0;
	while ((received = recv (client->fd, wire, sizeof (wire), MSG_DONTWAIT)) > 0) {
		if (client->listens) (void) BIO_write (client->input, wire, (int) received);
	}

}

// bytes to the socket as they are, whole: the loop takes its steps while its socket is full
// returns false when the connection ended, the rest of the bytes is not sent
static bool secure_client_send_raw (SecureClient *client, const uint8_t *bytes, const size_t length) {

	size_t sent = 0;
	bool open = true;

	while ((sent < length) && open) {
		const ssize_t result = send (client->fd, bytes + sent, length - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (result > 0) sent += (size_t) result;

		secure_steps ();

		secure_client_receive (client);

		open = secure_is_open ();
	}

	return open;

}

// sends what the session of the client wrote, in one send for all that its socket takes at once
static bool secure_client_flush (SecureClient *client) {

	uint8_t wire[SECURE_WIRE_SIZE];

	bool open = true;

	int taken = 0;
	while (open && ((taken = BIO_read (client->output, wire, sizeof (wire))) > 0)) {
		open = secure_client_send_raw (client, wire, (size_t) taken);
	}

	return open;

}

// the plaintext that the cerver sent is read and dropped: its session does what its records ask for
static void secure_client_drain (SecureClient *client) {

	char plain[SECURE_WIRE_SIZE];

	size_t read = 0;
	while (SSL_read_ex (client->ssl, plain, sizeof (plain), &read) == 1);

	ERR_clear_error ();

}

static SecureClient *secure_client_create (void) {

	SecureClient *client = (SecureClient *) calloc (1, sizeof (SecureClient));
	if (!client) abort ();

	int fds[2] = { -1, -1 };
	if (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds)) abort ();

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	if (event_loop_adopt (secure_events, fds[FUZZ_SERVER], &address, CERVER_LISTENER_MAIN)) abort ();

	client->fd = fds[FUZZ_CLIENT];

	client->ssl = SSL_new (secure_client_context);
	client->input = BIO_new (BIO_s_mem ());
	client->output = BIO_new (BIO_s_mem ());
	if (!client->ssl || !client->input || !client->output) abort ();

	SSL_set_bio (client->ssl, client->input, client->output);
	SSL_set_connect_state (client->ssl);

	client->listens = true;

	return client;

}

// the handshake of the client, a flight each round, from where it is
// returns true when it ended
static bool secure_client_handshake (SecureClient *client) {

	bool failed = false;

	for (
		unsigned int round = 0;
		!client->established && !failed && (round < SECURE_HANDSHAKE_ROUNDS);
		round++
	) {
		const int result = SSL_do_handshake (client->ssl);
		if (result == 1) client->established = true;

		else {
			const int error = SSL_get_error (client->ssl, result);

			failed = (error != SSL_ERROR_WANT_READ) && (error != SSL_ERROR_WANT_WRITE);
		}

		ERR_clear_error ();

		if (!secure_client_flush (client)) failed = true;

		// the flight of the cerver, also when the client had nothing to send
		secure_steps ();

		secure_client_receive (client);
	}

	return client->established;

}

// the client is done: it ends its socket, with its close_notify before when it has a session and it is asked to,
// and the loop ends its connection in a few steps. One that is still there would only end with its timers: a
// state without an exit
static void secure_client_end (SecureClient *client, const bool close_notify, const size_t size) {

	if (client->established && close_notify && secure_is_open ()) {
		(void) SSL_shutdown (client->ssl);

		ERR_clear_error ();

		(void) secure_client_flush (client);
	}

	(void) shutdown (client->fd, SHUT_WR);

	for (
		size_t steps = 0;
		secure_is_open () && (steps < (SECURE_STEPS_MAX + (size * SECURE_STEPS_PER_BYTE)));
		steps++
	) {
		(void) event_loop_step (secure_events, 0);

		client->listens = false;

		secure_client_receive (client);
	}

	if (secure_is_open ()) abort ();

	(void) close (client->fd);

	SSL_free (client->ssl);

	free (client);

}

#pragma endregion

#pragma region modes

// the plaintext of a client whose handshake ended, in records: a handshake between the two that does not end
// is a failure of the transport
static void secure_session (
	SecureClient *client, const uint8_t *data, const size_t size, const size_t piece, const unsigned int records
) {

	if (!secure_client_handshake (client)) abort ();

	unsigned int written_records = 0;
	bool open = true;

	for (size_t start = 0; (start < size) && open; start += piece) {
		const size_t left = size - start;

		size_t written = 0;
		if (SSL_write_ex (client->ssl, data + start, (left < piece) ? left : piece, &written) != 1) break;

		written_records += 1;

		if ((written_records % records) == 0) {
			open = secure_client_flush (client);

			secure_client_drain (client);
		}
	}

	ERR_clear_error ();

	if (open) (void) secure_client_flush (client);

}

// the hello of the client with some of its bytes changed, and its handshake from there
static void secure_hello (SecureClient *client, const uint8_t *data, const size_t size, const size_t piece) {

	(void) SSL_do_handshake (client->ssl);

	ERR_clear_error ();

	uint8_t hello[SECURE_HELLO_SIZE];
	const int taken = BIO_read (client->output, hello, sizeof (hello));
	if (taken <= 0) return;

	const size_t length = (size_t) taken;

	size_t changes = size / SECURE_HELLO_CHANGE_SIZE;
	if (changes > SECURE_HELLO_CHANGES) changes = SECURE_HELLO_CHANGES;

	for (size_t change = 0; change < changes; change++) {
		const uint8_t *bytes = data + (change * SECURE_HELLO_CHANGE_SIZE);

		hello[(((size_t) bytes[0] << SECURE_BYTE_BITS) | bytes[1]) % length] = bytes[2];
	}

	bool open = true;
	for (size_t start = 0; (start < length) && open; start += piece) {
		const size_t left = length - start;

		open = secure_client_send_raw (client, hello + start, (left < piece) ? left : piece);
	}

	// the session of the client saw the hello that it wrote: a cerver that took the changed one does not end
	// the same handshake
	if (open) (void) secure_client_handshake (client);

}

// the bytes of the client as they are, after its handshake
static void secure_raw (SecureClient *client, const uint8_t *data, const size_t size, const size_t piece) {

	if (!secure_client_handshake (client)) abort ();

	client->listens = false;

	bool open = true;
	for (size_t start = 0; (start < size) && open; start += piece) {
		const size_t left = size - start;

		open = secure_client_send_raw (client, data + start, (left < piece) ? left : piece);
	}

}

#pragma endregion

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < SECURE_HEADER_SIZE) return 0;

	secure_create ();

	// each input chooses where its handlers run: the cerver reads its pool with each request
	(void) cerver_http_set_handlers_pool (
		(HttpCerver *) fuzz_cerver->cerver_data,
		(data[0] & SECURE_HANDLERS_BIT) ? HTTP_POOL_LOOP_NAME : NULL
	);

	const unsigned int mode = (unsigned int) (data[0] & ~SECURE_HANDLERS_BIT) % SECURE_MODES;

	const size_t piece = secure_piece_sizes[data[1] & SECURE_PIECE_MASK];
	const unsigned int records = (unsigned int) ((data[1] >> SECURE_RECORDS_SHIFT) & SECURE_RECORDS_MASK) + 1;
	const bool close_notify = (data[1] & SECURE_CLOSE_BIT) != 0;

	const uint8_t *bytes = data + SECURE_HEADER_SIZE;
	const size_t length = size - SECURE_HEADER_SIZE;

	SecureClient *client = secure_client_create ();

	switch (mode) {
		case SECURE_MODE_SESSION: secure_session (client, bytes, length, piece, records); break;
		case SECURE_MODE_HELLO: secure_hello (client, bytes, length, piece); break;
		default: secure_raw (client, bytes, length, piece); break;
	}

	secure_client_end (client, close_notify, length);

	return 0;

}
