#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/evp.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/quic/internal.h"

#include "cerver/tls/internal.h"

#include "../test.h"
#include "side.h"

// RFC 9001 section 5.8
static const u8 side_retry_key[] = {
	0xbe, 0x0c, 0x69, 0x0b, 0x9f, 0x66, 0x57, 0x5a, 0x1d, 0x76, 0x6b, 0x54, 0xe3, 0x68, 0xc8, 0x4e
};
static const u8 side_retry_nonce[] = { 0x46, 0x15, 0x99, 0xd3, 0x5d, 0x63, 0x2b, 0xf2, 0x23, 0x98, 0x25, 0xbb };

TlsSettings *quic_test_server_settings (const TestCertificates *certificates) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL
	);
	test_check_unsigned_eq (tls_settings_set_alpn (settings, QUIC_TEST_ALPN), 0, NULL);

	return settings;

}

TlsSettings *quic_test_client_settings (const TestCertificates *certificates) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_alpn (settings, QUIC_TEST_ALPN), 0, NULL);

	return settings;

}

CryptoTlsContext *quic_test_context (TlsSettings *settings, const bool server) {

	char error[TLS_ERROR_SIZE] = { 0 };

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (settings, server, false, error, sizeof (error));
	if (!context) (void) fprintf (stderr, "%s\n", error);
	test_check_ptr (context);

	return context;

}

static void side_id (QuicConnectionId *id, const u8 first) {

	u8 bytes[QUIC_TEST_ID_LENGTH];
	(void) memset (bytes, first, sizeof (bytes));
	test_check_unsigned_eq (quic_connection_id_set (id, bytes, sizeof (bytes)), 0, NULL);

}

QuicConnection *quic_test_side (
	CryptoTlsContext *context, const QuicConnection *client, const QuicConnectionId *original
) {

	return quic_test_side_of (
		context, client ? &client->own_id : NULL, (client && !original) ? &client->original_id : original
	);

}

QuicConnection *quic_test_side_of (
	CryptoTlsContext *context, const QuicConnectionId *peer, const QuicConnectionId *original
) {

	QuicParameters parameters;
	quic_parameters_init (&parameters);
	parameters.data = QUIC_TEST_DATA;
	parameters.stream_data_bidi_local = QUIC_TEST_DATA;
	parameters.stream_data_bidi_remote = QUIC_TEST_DATA;
	parameters.streams_bidi = QUIC_TEST_STREAMS;
	quic_parameters_mark (&parameters, QUIC_PARAMETER_DATA);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_REMOTE);
	quic_parameters_mark (&parameters, QUIC_PARAMETER_STREAMS_BIDI);

	QuicConnectionOptions options;
	(void) memset (&options, 0, sizeof (QuicConnectionOptions));
	options.context = context;
	options.parameters = &parameters;

	if (peer) {
		options.server = true;
		side_id (&options.own_id, 0x55);
		options.original_id = *original;
		options.peer_id = *peer;
	}

	else {
		options.server_name = QUIC_TEST_SERVER_NAME;
		options.destination = QUIC_TEST_DESTINATION;
		side_id (&options.own_id, 0x33);
		side_id (&options.original_id, 0x11);
	}

	return quic_connection_create (&options);

}

void quic_test_retry_tag (
	const QuicConnectionId *original, const u8 *retry, const size_t length, u8 tag[QUIC_TAG_SIZE]
) {

	EVP_CIPHER_CTX *cipher = EVP_CIPHER_CTX_new ();
	test_check_ptr (cipher);

	int size = 0;
	u8 none[QUIC_TAG_SIZE];
	test_check_int_eq (EVP_EncryptInit_ex (cipher, EVP_aes_128_gcm (), NULL, side_retry_key, side_retry_nonce), 1, NULL);
	test_check_int_eq (EVP_EncryptUpdate (cipher, NULL, &size, &original->length, 1), 1, NULL);
	test_check_int_eq (EVP_EncryptUpdate (cipher, NULL, &size, original->bytes, original->length), 1, NULL);
	test_check_int_eq (EVP_EncryptUpdate (cipher, NULL, &size, retry, (int) length), 1, NULL);
	test_check_int_eq (EVP_EncryptFinal_ex (cipher, none, &size), 1, NULL);
	test_check_int_eq (EVP_CIPHER_CTX_ctrl (cipher, EVP_CTRL_AEAD_GET_TAG, QUIC_TAG_SIZE, tag), 1, NULL);

	EVP_CIPHER_CTX_free (cipher);

}
