#include <stdbool.h>
#include <stddef.h>

#include <openssl/evp.h>

#include "backend.h"

#define BASE64_OPENSSL_PADDING_CHARACTER	'='

// the most characters of padding of a string
#define BASE64_OPENSSL_PADDING_MAX			2

const char *base64_backend_name = { "openssl" };

bool base64_backend_init (void) {

	return true;

}

size_t base64_backend_encode (const unsigned char *input, const size_t size, char *encoded) {

	const int length = EVP_EncodeBlock ((unsigned char *) encoded, input, (int) size);

	return (length > 0) ? (size_t) length : 0;

}

// EVP_DecodeBlock () counts the padding as bytes of zeros
static size_t base64_openssl_padding (const char *encoded, const size_t length) {

	size_t padding = 0;
	while (
		(padding < BASE64_OPENSSL_PADDING_MAX) && (padding < length)
		&& (encoded[length - padding - 1] == BASE64_OPENSSL_PADDING_CHARACTER)
	) {
		padding += 1;
	}

	return padding;

}

size_t base64_backend_decode (const char *encoded, const size_t length, unsigned char *output) {

	const int size = EVP_DecodeBlock (output, (const unsigned char *) encoded, (int) length);

	return (size > 0) ? ((size_t) size - base64_openssl_padding (encoded, length)) : 0;

}
