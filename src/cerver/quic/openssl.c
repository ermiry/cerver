#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <limits.h>

#include "cerver/types/types.h"

#include "cerver/crypto/provider.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/opensslv.h>
#include <openssl/ssl.h>

// the handshake of QUIC with the records of another one came with OpenSSL 3.5
#if (OPENSSL_VERSION_NUMBER >= 0x30500000L) && !defined (OPENSSL_NO_QUIC)
#define QUIC_OPENSSL_AVAILABLE
#include <openssl/core_dispatch.h>
#endif

#define QUIC_OPENSSL_SUCCESS				1
#define QUIC_OPENSSL_ENCRYPT				1
#define QUIC_OPENSSL_DECRYPT				0
// the direction that a context already has
#define QUIC_OPENSSL_KEEP					(-1)

#pragma region aead

static const EVP_CIPHER *quic_openssl_aead (const QuicCipher cipher) {

	const EVP_CIPHER *found = NULL;

	switch (cipher) {
		case QUIC_CIPHER_AES_128_GCM: found = EVP_aes_128_gcm (); break;
		case QUIC_CIPHER_AES_256_GCM: found = EVP_aes_256_gcm (); break;
		case QUIC_CIPHER_CHACHA20_POLY1305: found = EVP_chacha20_poly1305 (); break;

		default: break;
	}

	return found;

}

static void *quic_openssl_context (const EVP_CIPHER *cipher, const u8 *key, const int direction) {

	EVP_CIPHER_CTX *context = EVP_CIPHER_CTX_new ();

	if (context && (EVP_CipherInit_ex (context, cipher, NULL, key, NULL, direction) != QUIC_OPENSSL_SUCCESS)) {
		EVP_CIPHER_CTX_free (context);
		context = NULL;
	}

	if (!context) ERR_clear_error ();

	return context;

}

void *quic_provider_aead_create (const QuicCipher cipher, const u8 *key, const bool seal) {

	return quic_openssl_context (quic_openssl_aead (cipher), key, seal ? QUIC_OPENSSL_ENCRYPT : QUIC_OPENSSL_DECRYPT);

}

void quic_provider_aead_delete (void *aead) {

	EVP_CIPHER_CTX_free ((EVP_CIPHER_CTX *) aead);

}

// the bytes that are only authenticated, and the ones that change in their place
static bool quic_openssl_aead_run (
	EVP_CIPHER_CTX *context, const u8 *nonce, const u8 *header, const size_t header_length,
	u8 *data, const size_t length
) {

	int written = 0;

	return (header_length <= (size_t) INT_MAX) && (length <= (size_t) INT_MAX)
		&& (EVP_CipherInit_ex (context, NULL, NULL, NULL, nonce, QUIC_OPENSSL_KEEP) == QUIC_OPENSSL_SUCCESS)
		&& (EVP_CipherUpdate (context, NULL, &written, header, (int) header_length) == QUIC_OPENSSL_SUCCESS)
		&& (!length || (EVP_CipherUpdate (context, data, &written, data, (int) length) == QUIC_OPENSSL_SUCCESS));

}

u8 quic_provider_aead_seal (
	void *aead, const u8 *nonce, const u8 *header, const size_t header_length,
	u8 *data, const size_t length, u8 *tag
) {

	EVP_CIPHER_CTX *context = (EVP_CIPHER_CTX *) aead;

	int written = 0;
	const bool done = quic_openssl_aead_run (context, nonce, header, header_length, data, length)
		&& (EVP_CipherFinal_ex (context, tag, &written) == QUIC_OPENSSL_SUCCESS)
		&& (EVP_CIPHER_CTX_ctrl (context, EVP_CTRL_AEAD_GET_TAG, QUIC_TAG_SIZE, tag) == QUIC_OPENSSL_SUCCESS);

	if (!done) ERR_clear_error ();

	return done ? 0 : 1;

}

u8 quic_provider_aead_open (
	void *aead, const u8 *nonce, const u8 *header, const size_t header_length,
	u8 *data, const size_t length, const u8 *tag
) {

	EVP_CIPHER_CTX *context = (EVP_CIPHER_CTX *) aead;

	// the final step writes nothing, but it needs a buffer
	u8 last[EVP_MAX_BLOCK_LENGTH];
	int written = 0;
	const bool done = quic_openssl_aead_run (context, nonce, header, header_length, data, length)
		&& (EVP_CIPHER_CTX_ctrl (context, EVP_CTRL_AEAD_SET_TAG, QUIC_TAG_SIZE, (void *) tag) == QUIC_OPENSSL_SUCCESS)
		&& (EVP_CipherFinal_ex (context, last, &written) == QUIC_OPENSSL_SUCCESS);

	if (!done) ERR_clear_error ();

	return done ? 0 : 1;

}

#pragma endregion

#pragma region mask

void *quic_provider_mask_create (const QuicCipher cipher, const u8 *key) {

	const EVP_CIPHER *found = NULL;

	switch (cipher) {
		case QUIC_CIPHER_AES_128_GCM: found = EVP_aes_128_ecb (); break;
		case QUIC_CIPHER_AES_256_GCM: found = EVP_aes_256_ecb (); break;
		case QUIC_CIPHER_CHACHA20_POLY1305: found = EVP_chacha20 (); break;

		default: break;
	}

	return quic_openssl_context (found, key, QUIC_OPENSSL_ENCRYPT);

}

void quic_provider_mask_delete (void *mask) {

	EVP_CIPHER_CTX_free ((EVP_CIPHER_CTX *) mask);

}

u8 quic_provider_mask (void *mask, const QuicCipher cipher, const u8 *sample, u8 *output) {

	EVP_CIPHER_CTX *context = (EVP_CIPHER_CTX *) mask;

	bool done = false;
	int written = 0;

	// the sample is the counter and the nonce of ChaCha20, or the block of AES
	if (cipher == QUIC_CIPHER_CHACHA20_POLY1305) {
		static const u8 zeros[QUIC_MASK_SIZE] = { 0 };

		done = (EVP_CipherInit_ex (context, NULL, NULL, NULL, sample, QUIC_OPENSSL_KEEP) == QUIC_OPENSSL_SUCCESS)
			&& (EVP_CipherUpdate (context, output, &written, zeros, QUIC_MASK_SIZE) == QUIC_OPENSSL_SUCCESS);
	}

	else {
		u8 block[QUIC_SAMPLE_SIZE + EVP_MAX_BLOCK_LENGTH];

		done = (EVP_CipherUpdate (context, block, &written, sample, QUIC_SAMPLE_SIZE) == QUIC_OPENSSL_SUCCESS)
			&& (written == QUIC_SAMPLE_SIZE);

		for (size_t i = 0; done && (i < QUIC_MASK_SIZE); i++) output[i] = block[i];
	}

	if (!done) ERR_clear_error ();

	return done ? 0 : 1;

}

#pragma endregion

#pragma region session

#if defined (QUIC_OPENSSL_AVAILABLE)

// the numbers of the ciphers of TLS 1.3 (RFC 8446 appendix B.4)
#define QUIC_OPENSSL_AES_128_GCM			0x1301
#define QUIC_OPENSSL_AES_256_GCM			0x1302
#define QUIC_OPENSSL_CHACHA20_POLY1305		0x1303

bool quic_provider_available (void) {

	return true;

}

static int quic_openssl_crypto_send (
	SSL *ssl, const unsigned char *bytes, size_t length, size_t *consumed, void *argument
) {

	(void) ssl;

	QuicConnection *connection = (QuicConnection *) argument;

	const u8 failed = quic_output_append (&connection->spaces[connection->write_level].crypto.output, bytes, length);
	*consumed = failed ? 0 : length;

	return failed ? 0 : QUIC_OPENSSL_SUCCESS;

}

static int quic_openssl_crypto_receive (
	SSL *ssl, const unsigned char **bytes, size_t *length, void *argument
) {

	(void) ssl;

	QuicConnection *connection = (QuicConnection *) argument;

	*length = quic_crypto_lend (&connection->spaces[connection->read_level].crypto, bytes);

	return QUIC_OPENSSL_SUCCESS;

}

// the level of the bytes can have changed since they were lent
static int quic_openssl_crypto_release (SSL *ssl, size_t length, void *argument) {

	(void) ssl;
	(void) length;

	QuicConnection *connection = (QuicConnection *) argument;

	for (size_t level = 0; level < QUIC_LEVEL_COUNT; level++) quic_crypto_release (&connection->spaces[level].crypto);

	return QUIC_OPENSSL_SUCCESS;

}

static bool quic_openssl_level (const uint32_t protection, QuicLevel *level) {

	bool found = true;

	switch (protection) {
		case OSSL_RECORD_PROTECTION_LEVEL_HANDSHAKE: *level = QUIC_LEVEL_HANDSHAKE; break;
		case OSSL_RECORD_PROTECTION_LEVEL_APPLICATION: *level = QUIC_LEVEL_APPLICATION; break;

		// cerver has no 0-RTT
		default: found = false; break;
	}

	return found;

}

static bool quic_openssl_cipher (const SSL_CIPHER *current, QuicCipher *cipher) {

	bool found = (current != NULL);

	switch (current ? SSL_CIPHER_get_protocol_id (current) : 0) {
		case QUIC_OPENSSL_AES_128_GCM: *cipher = QUIC_CIPHER_AES_128_GCM; break;
		case QUIC_OPENSSL_AES_256_GCM: *cipher = QUIC_CIPHER_AES_256_GCM; break;
		case QUIC_OPENSSL_CHACHA20_POLY1305: *cipher = QUIC_CIPHER_CHACHA20_POLY1305; break;

		// AES-CCM is not one of cerver
		default: found = false; break;
	}

	return found;

}

static int quic_openssl_secret (
	SSL *ssl, uint32_t protection, int direction, const unsigned char *secret, size_t length, void *argument
) {

	QuicLevel level = QUIC_LEVEL_INITIAL;
	QuicCipher cipher = QUIC_CIPHER_AES_128_GCM;

	const bool known = quic_openssl_level (protection, &level)
		&& quic_openssl_cipher (SSL_get_current_cipher (ssl), &cipher)
		&& (length == quic_cipher_secret_size (cipher));

	const bool done = known && !quic_connection_secret (
		(QuicConnection *) argument, level, (direction != 0), cipher, secret
	);

	return done ? QUIC_OPENSSL_SUCCESS : 0;

}

static int quic_openssl_parameters (SSL *ssl, const unsigned char *bytes, size_t length, void *argument) {

	(void) ssl;

	return quic_connection_parameters ((QuicConnection *) argument, bytes, length) ? 0 : QUIC_OPENSSL_SUCCESS;

}

static int quic_openssl_alert (SSL *ssl, unsigned char alert, void *argument) {

	(void) ssl;

	quic_connection_fail ((QuicConnection *) argument, QUIC_ERROR_CRYPTO + (u64) alert, QUIC_FRAME_TYPE_CRYPTO);

	return QUIC_OPENSSL_SUCCESS;

}

// the table of OpenSSL has all its functions with one type, and it calls each one with its own
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-strict"
#endif

static const OSSL_DISPATCH quic_openssl_callbacks[] = {
	{ OSSL_FUNC_SSL_QUIC_TLS_CRYPTO_SEND, (void (*) (void)) quic_openssl_crypto_send },
	{ OSSL_FUNC_SSL_QUIC_TLS_CRYPTO_RECV_RCD, (void (*) (void)) quic_openssl_crypto_receive },
	{ OSSL_FUNC_SSL_QUIC_TLS_CRYPTO_RELEASE_RCD, (void (*) (void)) quic_openssl_crypto_release },
	{ OSSL_FUNC_SSL_QUIC_TLS_YIELD_SECRET, (void (*) (void)) quic_openssl_secret },
	{ OSSL_FUNC_SSL_QUIC_TLS_GOT_TRANSPORT_PARAMS, (void (*) (void)) quic_openssl_parameters },
	{ OSSL_FUNC_SSL_QUIC_TLS_ALERT, (void (*) (void)) quic_openssl_alert },
	{ 0, NULL }
};

#ifdef __clang__
#pragma clang diagnostic pop
#endif

u8 quic_provider_session_start (QuicConnection *connection) {

	SSL *ssl = (SSL *) cerver_crypto_provider_tls_session_handle (connection->tls->session);

	// only a session that was completely created
	const bool done = SSL_in_before (ssl)
		&& (SSL_set_quic_tls_cbs (ssl, quic_openssl_callbacks, connection) == QUIC_OPENSSL_SUCCESS)
		&& (SSL_set_quic_tls_transport_params (
			ssl, connection->parameters, connection->parameters_length
		) == QUIC_OPENSSL_SUCCESS);

	if (done) {
		// cerver has no 0-RTT, and a ticket of QUIC can not have the limit of TLS over TCP (RFC 9001 section 4.6.1)
		(void) SSL_set_max_early_data (ssl, 0);

		// a server sends several messages together after its handshake: one read takes them all
		(void) SSL_set_mode (ssl, SSL_MODE_AUTO_RETRY);
	}

	else ERR_clear_error ();

	return done ? 0 : 1;

}

// QUIC has no close_notify: without this OpenSSL takes the end of the connection as a cut, and never resumes its session.
// A session that ended with a fatal alert was already forgotten by it
void quic_provider_session_end (QuicConnection *connection) {

	SSL *ssl = (SSL *) cerver_crypto_provider_tls_session_handle (connection->tls->session);

	if (SSL_is_init_finished (ssl)) SSL_set_shutdown (ssl, SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);

}

#else

bool quic_provider_available (void) {

	return false;

}

u8 quic_provider_session_start (QuicConnection *connection) {

	(void) connection;

	return 1;

}

void quic_provider_session_end (QuicConnection *connection) {

	(void) connection;

}

#endif

#pragma endregion
