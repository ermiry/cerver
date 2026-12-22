#include <cstddef>

#include "simdutf.h"

#include "backend.h"

const char *base64_backend_name = { "simdutf" };

bool base64_backend_init (void) {

	return true;

}

size_t base64_backend_encode (const unsigned char *input, const size_t size, char *encoded) {

	return simdutf::binary_to_base64 (reinterpret_cast <const char *> (input), size, encoded);

}

// strict: the padding and its unused bits are checked, as cerver does; it always takes white spaces
size_t base64_backend_decode (const char *encoded, const size_t length, unsigned char *output) {

	const simdutf::result result = simdutf::base64_to_binary (
		encoded, length, reinterpret_cast <char *> (output), simdutf::base64_default, simdutf::strict
	);

	return (result.error == simdutf::SUCCESS) ? result.count : 0;

}
