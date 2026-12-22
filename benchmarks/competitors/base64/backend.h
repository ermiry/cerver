#ifndef _CERVER_BENCHMARKS_COMPETITORS_BASE64_BACKEND_H_
#define _CERVER_BENCHMARKS_COMPETITORS_BASE64_BACKEND_H_

#include <stdbool.h>
#include <stddef.h>

// the room after the output of an implementation: some write a null byte or the rest of a vector after it
#define BASE64_BACKEND_PADDING				64

#ifdef __cplusplus
extern "C" {
#endif

// the implementation, its version is in the header of the results
extern const char *base64_backend_name;

// prepares the implementation, returns false when this processor does not have it
extern bool base64_backend_init (void);

// encodes the bytes as base64 with padding, the string has room for its characters and BASE64_BACKEND_PADDING
// returns the characters of the string, 0 on error
extern size_t base64_backend_encode (const unsigned char *input, const size_t size, char *encoded);

// decodes a base64 string with padding, the output has room for its bytes and BASE64_BACKEND_PADDING
// returns the bytes of the output, 0 when the string is not valid
extern size_t base64_backend_decode (const char *encoded, const size_t length, unsigned char *output);

#ifdef __cplusplus
}
#endif

#endif
