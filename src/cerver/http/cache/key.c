#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/utils/sha256.h"

#include "cerver/http/cache/cache.h"
#include "cerver/http/cache/internal.h"
#include "cerver/http/headers/types.h"
#include "cerver/http/requests/request.h"

// the 64 bits FNV-1a
#define HTTP_CACHE_KEY_HASH_OFFSET				14695981039346656037ULL
#define HTTP_CACHE_KEY_HASH_PRIME				1099511628211ULL

// the bytes of a SHA-256
#define HTTP_CACHE_KEY_DIGEST_SIZE				32

static const char http_cache_key_empty[] = { "" };

#pragma region parts

// a part after its length; one that does not fit leaves the key as it was, and invalid
static u8 http_cache_key_append (HttpCacheKey *key, const void *data, const size_t length) {

	u8 retval = 1;

	const size_t left = HTTP_CACHE_KEY_SIZE - key->length;

	if ((left >= HTTP_CACHE_KEY_LENGTH_SIZE) && (length <= (left - HTTP_CACHE_KEY_LENGTH_SIZE))) {
		const u32 part_length = (u32) length;

		(void) memcpy (key->bytes + key->length, &part_length, HTTP_CACHE_KEY_LENGTH_SIZE);
		key->length += HTTP_CACHE_KEY_LENGTH_SIZE;

		if (length) (void) memcpy (key->bytes + key->length, data, length);
		key->length += length;

		retval = 0;
	}

	else key->invalid = true;

	return retval;

}

static u8 http_cache_key_append_string (HttpCacheKey *key, const String *string) {

	return (string && string->str)
		? http_cache_key_append (key, string->str, string->len)
		: http_cache_key_append (key, http_cache_key_empty, 0);

}

void http_cache_key_init (HttpCacheKey *key, const void *owner) {

	(void) memset (key->bytes, 0, HTTP_CACHE_KEY_HEAD_SIZE);
	(void) memcpy (key->bytes, &owner, sizeof (void *));

	key->length = HTTP_CACHE_KEY_HEAD_SIZE;

	key->n_parts = 0;

	key->invalid = false;
	key->sealed = false;

}

u8 http_cache_key_add (HttpCacheKey *key, const void *data, const size_t length) {

	u8 retval = 1;

	if (key) {
		if (data && length && !key->sealed && !key->invalid) {
			retval = http_cache_key_append (key, data, length);
			if (!retval) key->n_parts += 1;
		}

		else key->invalid = true;
	}

	return retval;

}

u8 http_cache_key_add_string (HttpCacheKey *key, const char *string) {

	return http_cache_key_add (key, string, string ? strlen (string) : 0);

}

u8 http_cache_key_seal (HttpCacheKey *key, const HttpRequest *request) {

	u8 retval = 1;

	if (!key->sealed && !key->invalid) {
		const char *scheme = http_request_get_scheme (request);

		key->sealed = true;

		(void) memcpy (key->bytes + sizeof (void *), &key->n_parts, sizeof (u32));

		retval = http_cache_key_append (key, scheme, strlen (scheme))
			|| http_cache_key_append_string (key, request->headers[HTTP_HEADER_HOST])
			|| http_cache_key_append_string (key, request->url)
			|| http_cache_key_append_string (key, request->query);
	}

	else key->invalid = true;

	return retval;

}

bool http_cache_key_is_usable (const HttpCacheKey *key) {

	return key->sealed && !key->invalid;

}

u64 http_cache_key_hash (const u8 *bytes, const size_t length) {

	u64 hash = HTTP_CACHE_KEY_HASH_OFFSET;

	for (size_t idx = 0; idx < length; idx++) {
		hash ^= bytes[idx];
		hash *= HTTP_CACHE_KEY_HASH_PRIME;
	}

	return hash;

}

bool http_cache_key_equals (const HttpCacheKey *key, const u8 *bytes, const size_t length) {

	return (key->length == length) && !memcmp (key->bytes, bytes, length);

}

#pragma endregion

#pragma region scopes

bool http_cache_scope_public (
	const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key
) {

	(void) http_receive;
	(void) request;
	(void) key;

	return true;

}

// the digest of a header, the one of no bytes without it
static u8 http_cache_key_add_digest (HttpCacheKey *key, const String *value) {

	uint8_t digest[HTTP_CACHE_KEY_DIGEST_SIZE];

	if (value && value->str) sha256_calc (digest, value->str, value->len);
	else sha256_calc (digest, http_cache_key_empty, 0);

	return http_cache_key_add (key, digest, HTTP_CACHE_KEY_DIGEST_SIZE);

}

bool http_cache_scope_credentials (
	const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key
) {

	(void) http_receive;

	// who presents a certificate is not known by its headers
	return request && key
		&& !request->tls.client_certificate
		&& !http_cache_key_add_digest (key, request->headers[HTTP_HEADER_AUTHORIZATION])
		&& !http_cache_key_add_digest (key, request->headers[HTTP_HEADER_COOKIE]);

}

#pragma endregion
