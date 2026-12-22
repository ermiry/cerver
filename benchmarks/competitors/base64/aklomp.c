#include <stdbool.h>
#include <stddef.h>

#include <libbase64.h>

#include "backend.h"

// the library chooses its codec in the first call, by the processor
#define BASE64_AKLOMP_FLAGS					0

// what its decode returns for a string that is valid
#define BASE64_AKLOMP_VALID					1

const char *base64_backend_name = { "aklomp-base64" };

bool base64_backend_init (void) {

	return true;

}

size_t base64_backend_encode (const unsigned char *input, const size_t size, char *encoded) {

	size_t length = 0;

	base64_encode ((const char *) input, size, encoded, &length, BASE64_AKLOMP_FLAGS);

	return length;

}

size_t base64_backend_decode (const char *encoded, const size_t length, unsigned char *output) {

	size_t size = 0;

	return (base64_decode (encoded, length, (char *) output, &size, BASE64_AKLOMP_FLAGS) == BASE64_AKLOMP_VALID) ? size : 0;

}
