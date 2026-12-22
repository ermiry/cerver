#include <stdbool.h>
#include <stddef.h>

#include <cerver/utils/base64.h>

#include "backend.h"

// built once for each kernel: the vectors of the processor, or the scalar code with BASE64_CERVER_SCALAR
#ifdef BASE64_CERVER_SCALAR
#define BASE64_CERVER_NAME					"cerver-scalar"
#define BASE64_CERVER_KERNEL				CERVER_BASE64_KERNEL_SCALAR
#else
#define BASE64_CERVER_NAME					"cerver"
#define BASE64_CERVER_KERNEL				CERVER_BASE64_KERNEL_VECTORS
#endif

const char *base64_backend_name = { BASE64_CERVER_NAME };

bool base64_backend_init (void) {

	return cerver_base64_kernel_set (BASE64_CERVER_KERNEL);

}

size_t base64_backend_encode (const unsigned char *input, const size_t size, char *encoded) {

	return cerver_base64_encode (encoded, input, size);

}

size_t base64_backend_decode (const char *encoded, const size_t length, unsigned char *output) {

	size_t size = 0;

	(void) cerver_base64_decode (output, &size, encoded, length);

	return size;

}
