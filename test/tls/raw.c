#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/ocsp.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include "tls.h"

// a client of OpenSSL that is not the one of cerver, over two memory BIOs: what it writes is taken from it and
// what its peer wrote is given to it, so it does what the client of cerver never does (old versions, ciphers that
// are not allowed, early data, a key update, a renegotiation)

// the line of the key log with the secret of what the client writes after its handshake, and its random bytes
#define RAW_TLS_SECRET_LABEL				"CLIENT_TRAFFIC_SECRET_0 "
#define RAW_TLS_RANDOM_HEX_SIZE				(SSL3_RANDOM_SIZE * 2)

// a record of TLS 1.3 (RFC 8446 section 5.2), and the keys of its cipher
#define RAW_TLS_RECORD_HEADER_SIZE			5
#define RAW_TLS_RECORD_TAG_SIZE				16
#define RAW_TLS_RECORD_IV_SIZE				12
#define RAW_TLS_LABEL_SIZE					(1 << 6)

// the key of the first hello is of the first group; the last one is the one of the certificates, for TLS 1.2
#define RAW_TLS_GROUPS_RETRIED	"P-521:X25519:P-256"

struct RawTls {

	SSL_CTX *ctx;
	SSL *ssl;

	// what the peer wrote, and what this side wrote
	BIO *input;
	BIO *output;

	bool established;
	bool failed;

	// the alert of its peer that failed it, RAW_TLS_ALERT_NONE without one
	int alert;

	unsigned char secret[EVP_MAX_MD_SIZE];
	size_t secret_size;

	const char *second_name;

};

// a line of the key log of the session: the secret of what the client writes is kept
static void raw_tls_keylog (const SSL *ssl, const char *line) {

	RawTls *raw = (RawTls *) SSL_get_app_data (ssl);

	const size_t label = sizeof (RAW_TLS_SECRET_LABEL) - 1;
	if (raw && !strncmp (line, RAW_TLS_SECRET_LABEL, label) && (strlen (line) > (label + RAW_TLS_RANDOM_HEX_SIZE))) {
		(void) OPENSSL_hexstr2buf_ex (
			raw->secret, sizeof (raw->secret), &raw->secret_size, line + label + RAW_TLS_RANDOM_HEX_SIZE + 1, '\0'
		);
	}

}

// the cerver answered the first hello, before the client makes the second one
static void raw_tls_message (
	int written, int version, int type, const void *bytes, size_t size, SSL *ssl, void *raw_ptr
) {

	(void) version;
	(void) bytes;

	RawTls *raw = (RawTls *) raw_ptr;

	if (!written && size && (type == SSL3_RT_HANDSHAKE) && raw->second_name) {
		(void) SSL_set_tlsext_host_name (ssl, raw->second_name);
		raw->second_name = NULL;
	}

}

static bool raw_tls_configure (SSL_CTX *ctx, const RawTlsOptions *options) {

	bool retval = true;

	if (options->min_version) retval = (SSL_CTX_set_min_proto_version (ctx, options->min_version) == 1);
	if (retval && options->max_version) retval = (SSL_CTX_set_max_proto_version (ctx, options->max_version) == 1);

	// the ciphers that a default build does not offer need the lowest security level
	if (retval && options->ciphers12) {
		SSL_CTX_set_security_level (ctx, 0);
		retval = (SSL_CTX_set_cipher_list (ctx, options->ciphers12) == 1);
	}

	if (retval && options->retries) retval = (SSL_CTX_set1_groups_list (ctx, RAW_TLS_GROUPS_RETRIED) == 1);

	if (retval && options->alpn) retval = (SSL_CTX_set_alpn_protos (ctx, options->alpn, options->alpn_size) == 0);

	if (retval && options->authority) {
		SSL_CTX_set_verify (ctx, SSL_VERIFY_PEER, NULL);
		retval = (SSL_CTX_load_verify_locations (ctx, options->authority, NULL) == 1);
	}

	if (retval && options->client_chain) {
		retval = (SSL_CTX_use_certificate_chain_file (ctx, options->client_chain) == 1)
			&& (SSL_CTX_use_PrivateKey_file (ctx, options->client_key, SSL_FILETYPE_PEM) == 1);
	}

	return retval;

}

static bool raw_tls_session (RawTls *raw, const RawTlsOptions *options) {

	bool retval = true;

	if (options->server_name) retval = (SSL_set_tlsext_host_name (raw->ssl, options->server_name) == 1);

	if (retval && options->session) retval = (SSL_set_session (raw->ssl, options->session) == 1);

	if (retval && options->status) retval = (SSL_set_tlsext_status_type (raw->ssl, TLSEXT_STATUSTYPE_ocsp) == 1);

	if (options->second_name) {
		raw->second_name = options->second_name;
		SSL_set_msg_callback (raw->ssl, raw_tls_message);
		(void) SSL_set_msg_callback_arg (raw->ssl, raw);
	}

	return retval;

}

RawTls *raw_tls_create (const RawTlsOptions *options) {

	RawTls *raw = (RawTls *) calloc (1, sizeof (RawTls));
	if (raw) {
		raw->alert = RAW_TLS_ALERT_NONE;

		raw->ctx = SSL_CTX_new (TLS_client_method ());

		bool created = raw->ctx && raw_tls_configure (raw->ctx, options);

		if (created) {
			// the sessions are kept by the client to resume them
			(void) SSL_CTX_set_session_cache_mode (raw->ctx, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL);

			SSL_CTX_set_keylog_callback (raw->ctx, raw_tls_keylog);

			raw->ssl = SSL_new (raw->ctx);
			if (raw->ssl) (void) SSL_set_app_data (raw->ssl, raw);

			raw->input = BIO_new (BIO_s_mem ());
			raw->output = BIO_new (BIO_s_mem ());

			created = raw->ssl && raw->input && raw->output;
		}

		if (created) {
			// an empty memory BIO is a retry, never the end of the peer
			BIO_set_mem_eof_return (raw->input, -1);
			BIO_set_mem_eof_return (raw->output, -1);

			SSL_set_bio (raw->ssl, raw->input, raw->output);
			SSL_set_connect_state (raw->ssl);

			created = raw_tls_session (raw, options);
		}

		else {
			BIO_free (raw->input);
			BIO_free (raw->output);
		}

		if (!created) {
			SSL_free (raw->ssl);
			SSL_CTX_free (raw->ctx);
			free (raw);
			raw = NULL;
		}
	}

	ERR_clear_error ();

	return raw;

}

void raw_tls_delete (RawTls *raw) {

	if (raw) {
		SSL_free (raw->ssl);
		SSL_CTX_free (raw->ctx);
		free (raw);
	}

	ERR_clear_error ();

}

// what a call of OpenSSL left: done, more bytes of the peer, or a failure
static RawTlsStep raw_tls_step (RawTls *raw, const int value) {

	RawTlsStep step = RAW_TLS_STEP_DONE;

	if (value <= 0) {
		const int error = SSL_get_error (raw->ssl, value);

		if ((error == SSL_ERROR_WANT_READ) || (error == SSL_ERROR_WANT_WRITE)) step = RAW_TLS_STEP_READ;

		else if (error == SSL_ERROR_ZERO_RETURN) step = RAW_TLS_STEP_CLOSED;

		else {
			// the reason of an alert of the peer is its number after an offset of OpenSSL
			const unsigned long reason = ERR_peek_error ();
			if ((ERR_GET_LIB (reason) == ERR_LIB_SSL) && (ERR_GET_REASON (reason) > SSL_AD_REASON_OFFSET)) {
				raw->alert = ERR_GET_REASON (reason) - SSL_AD_REASON_OFFSET;
			}

			raw->failed = true;
			step = RAW_TLS_STEP_FAILED;
		}
	}

	ERR_clear_error ();

	return step;

}

int raw_tls_alert (const RawTls *raw) {

	return raw->alert;

}

RawTlsStep raw_tls_handshake (RawTls *raw) {

	RawTlsStep step = raw->failed ? RAW_TLS_STEP_FAILED : raw_tls_step (raw, SSL_do_handshake (raw->ssl));

	if (step == RAW_TLS_STEP_DONE) raw->established = true;

	return step;

}

size_t raw_tls_take (RawTls *raw, void *buffer, const size_t size) {

	const int taken = BIO_read (raw->output, buffer, (int) size);

	return (taken > 0) ? (size_t) taken : 0;

}

bool raw_tls_give (RawTls *raw, const void *data, const size_t size) {

	return BIO_write (raw->input, data, (int) size) == (int) size;

}

RawTlsStep raw_tls_write (RawTls *raw, const void *data, const size_t size) {

	size_t written = 0;

	return raw_tls_step (raw, SSL_write_ex (raw->ssl, data, size, &written));

}

RawTlsStep raw_tls_write_early (RawTls *raw, const void *data, const size_t size) {

	size_t written = 0;

	return raw_tls_step (raw, SSL_write_early_data (raw->ssl, data, size, &written));

}

RawTlsStep raw_tls_read (RawTls *raw, void *buffer, const size_t size, size_t *read) {

	*read = 0;

	return raw_tls_step (raw, SSL_read_ex (raw->ssl, buffer, size, read));

}

bool raw_tls_key_update (RawTls *raw, const bool requested) {

	const int type = requested ? SSL_KEY_UPDATE_REQUESTED : SSL_KEY_UPDATE_NOT_REQUESTED;

	const bool retval = (SSL_key_update (raw->ssl, type) == 1);

	ERR_clear_error ();

	return retval;

}

// HKDF-Expand-Label without a context (RFC 8446 section 7.1), of a block of the digest at most
static bool raw_tls_expand (
	const EVP_MD *digest, const unsigned char *secret, const char *label, unsigned char *output, const size_t size
) {

	unsigned char info[RAW_TLS_LABEL_SIZE] = { 0 };
	const size_t label_size = strlen (label);

	size_t length = 0;
	info[length++] = 0;
	info[length++] = (unsigned char) size;
	info[length++] = (unsigned char) label_size;
	(void) memcpy (info + length, label, label_size);
	length += label_size;
	info[length++] = 0;
	info[length++] = 1;

	unsigned char block[EVP_MAX_MD_SIZE];
	unsigned int block_size = 0;
	const bool retval = HMAC (digest, secret, EVP_MD_get_size (digest), info, length, block, &block_size)
		&& (size <= block_size);

	if (retval) (void) memcpy (output, block, size);

	return retval;

}

size_t raw_tls_forge (
	const RawTls *raw, const unsigned int updates, const unsigned char place,
	const unsigned char type, const void *data, const size_t size,
	unsigned char *record, const size_t record_size
) {

	const SSL_CIPHER *suite = SSL_get_current_cipher (raw->ssl);
	const EVP_MD *digest = suite ? SSL_CIPHER_get_handshake_digest (suite) : NULL;
	const EVP_CIPHER *cipher = suite ? EVP_get_cipherbynid (SSL_CIPHER_get_cipher_nid (suite)) : NULL;

	const size_t body = size + 1 + RAW_TLS_RECORD_TAG_SIZE;
	const size_t total = RAW_TLS_RECORD_HEADER_SIZE + body;
	if (!digest || !cipher || !raw->secret_size || (total > record_size)) return 0;

	unsigned char secret[EVP_MAX_MD_SIZE];
	(void) memcpy (secret, raw->secret, sizeof (secret));

	bool done = true;
	for (unsigned int index = 0; done && (index < updates); index++) {
		done = raw_tls_expand (digest, secret, "tls13 traffic upd", secret, raw->secret_size);
	}

	unsigned char key[EVP_MAX_KEY_LENGTH];
	unsigned char iv[RAW_TLS_RECORD_IV_SIZE];
	done = done
		&& raw_tls_expand (digest, secret, "tls13 key", key, (size_t) EVP_CIPHER_get_key_length (cipher))
		&& raw_tls_expand (digest, secret, "tls13 iv", iv, sizeof (iv));

	iv[RAW_TLS_RECORD_IV_SIZE - 1] ^= place;

	record[0] = SSL3_RT_APPLICATION_DATA;
	record[1] = TLS1_2_VERSION_MAJOR;
	record[2] = TLS1_2_VERSION_MINOR;
	record[3] = (unsigned char) (body >> 8);
	record[4] = (unsigned char) (body & 0xFF);

	unsigned char *text = record + RAW_TLS_RECORD_HEADER_SIZE;
	int length = 0;

	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new ();
	done = done && ctx
		&& (EVP_EncryptInit_ex (ctx, cipher, NULL, key, iv) == 1)
		&& (EVP_EncryptUpdate (ctx, NULL, &length, record, RAW_TLS_RECORD_HEADER_SIZE) == 1)
		&& (!size || (EVP_EncryptUpdate (ctx, text, &length, (const unsigned char *) data, (int) size) == 1))
		&& (EVP_EncryptUpdate (ctx, text + size, &length, &type, 1) == 1)
		&& (EVP_EncryptFinal_ex (ctx, text + size + 1, &length) == 1)
		&& (EVP_CIPHER_CTX_ctrl (ctx, EVP_CTRL_AEAD_GET_TAG, RAW_TLS_RECORD_TAG_SIZE, text + size + 1) == 1);
	EVP_CIPHER_CTX_free (ctx);

	ERR_clear_error ();

	return done ? total : 0;

}

bool raw_tls_renegotiate (RawTls *raw) {

	const bool retval = (SSL_renegotiate (raw->ssl) == 1);

	ERR_clear_error ();

	return retval;

}

void raw_tls_close (RawTls *raw) {

	(void) SSL_shutdown (raw->ssl);

	ERR_clear_error ();

}

struct ssl_session_st *raw_tls_session_get (RawTls *raw) {

	return SSL_get1_session (raw->ssl);

}

bool raw_tls_session_is_resumable (const struct ssl_session_st *session) {

	return SSL_SESSION_is_resumable (session) == 1;

}

void raw_tls_session_free (struct ssl_session_st *session) {

	SSL_SESSION_free (session);

}

bool raw_tls_covers (const RawTls *raw, const char *name) {

	X509 *certificate = SSL_get1_peer_certificate (raw->ssl);
	const bool retval = certificate && (X509_check_host (certificate, name, 0, 0, NULL) == 1);
	X509_free (certificate);

	return retval;

}

bool raw_tls_resumed (const RawTls *raw) {

	return SSL_session_reused (raw->ssl) == 1;

}

bool raw_tls_early_accepted (const RawTls *raw) {

	return SSL_get_early_data_status (raw->ssl) == SSL_EARLY_DATA_ACCEPTED;

}

int raw_tls_version (const RawTls *raw) {

	return SSL_version (raw->ssl);

}

bool raw_tls_alpn_is (const RawTls *raw, const char *protocol) {

	const unsigned char *selected = NULL;
	unsigned int size = 0;
	SSL_get0_alpn_selected (raw->ssl, &selected, &size);

	return selected && (size == strlen (protocol)) && !memcmp (selected, protocol, size);

}

bool raw_tls_stapled (const RawTls *raw) {

	const unsigned char *answer = NULL;
	const long size = SSL_get_tlsext_status_ocsp_resp (raw->ssl, &answer);

	bool stapled = false;
	if ((size > 0) && answer) {
		OCSP_RESPONSE *response = d2i_OCSP_RESPONSE (NULL, &answer, size);
		stapled = response && (OCSP_response_status (response) == OCSP_RESPONSE_STATUS_SUCCESSFUL);
		OCSP_RESPONSE_free (response);
	}

	return stapled;

}

int raw_tls_authorities (const RawTls *raw) {

	const STACK_OF (X509_NAME) *names = SSL_get0_peer_CA_list (raw->ssl);

	return names ? sk_X509_NAME_num (names) : 0;

}

int raw_tls_versions (const RawTlsVersion version) {

	int retval = 0;

	switch (version) {
		case RAW_TLS_VERSION_1_0: retval = TLS1_VERSION; break;
		case RAW_TLS_VERSION_1_1: retval = TLS1_1_VERSION; break;
		case RAW_TLS_VERSION_1_2: retval = TLS1_2_VERSION; break;
		case RAW_TLS_VERSION_1_3: retval = TLS1_3_VERSION; break;
		default: break;
	}

	return retval;

}
