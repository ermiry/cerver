#include <stdbool.h>
#include <stddef.h>

#include <cerver/utils/base64.h>

#include "backend.h"

// what its decode returns for a string that is not valid
#define BASE64_LEGACY_ERROR					((size_t) -1)

// fastbase64, the base64 of cerver until the 3.0b-16: scalar code, and AVX2 when the build has it
const char *base64_backend_name = { "legacy" };

bool base64_backend_init (void) {

	return true;

}

size_t base64_backend_encode (const unsigned char *input, const size_t size, char *encoded) {

	return base64_encode (encoded, (const char *) input, size);

}

size_t base64_backend_decode (const char *encoded, const size_t length, unsigned char *output) {

	const size_t size = base64_decode ((char *) output, encoded, length);

	return (size == BASE64_LEGACY_ERROR) ? 0 : size;

}
