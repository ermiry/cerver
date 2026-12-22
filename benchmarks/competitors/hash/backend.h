#ifndef _CERVER_BENCHMARKS_COMPETITORS_HASH_BACKEND_H_
#define _CERVER_BENCHMARKS_COMPETITORS_HASH_BACKEND_H_

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// the hashes of the driver
typedef enum HashAlgorithm {

	HASH_ALGORITHM_SHA1						= 0,
	HASH_ALGORITHM_SHA256					= 1

} HashAlgorithm;

// the implementation, its version is in the header of the results
extern const char *hash_backend_name;

// prepares a hash, returns false when the implementation or this processor does not have it
extern bool hash_backend_init (const HashAlgorithm algorithm);

// the digest of the bytes with the hash that was prepared, the digest has room for the one of the hash
extern bool hash_backend_digest (const void *data, const size_t size, unsigned char *digest);

// releases the hash
extern void hash_backend_end (void);

#ifdef __cplusplus
}
#endif

#endif
