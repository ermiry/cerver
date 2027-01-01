#include <stdbool.h>
#include <stddef.h>
#include <limits.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include <openssl/err.h>
#include <openssl/evp.h>

#define QUIC_OPENSSL_SUCCESS				1
#define QUIC_OPENSSL_ENCRYPT				1
#define QUIC_OPENSSL_DECRYPT				0
// the direction that a context already has
#define QUIC_OPENSSL_KEEP					-1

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
