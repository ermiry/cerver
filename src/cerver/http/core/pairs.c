#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/arena.h"
#include "cerver/collections/pool.h"

#include "cerver/connection/connection.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/handler.h"
#include "cerver/network/network.h"
#include "cerver/packets/packets.h"

#include "cerver/http/core/custom.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pairs.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/headers/header.h"
#include "cerver/http/json/json.h"
#include "cerver/http/jwt/alg.h"
#include "cerver/http/jwt/jwt.h"
#include "cerver/http/jwt/key.h"
#include "cerver/http/parser/http_parser.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/multipart.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/requests/url.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/stream.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/security/auth.h"
#include "cerver/http/security/proxy.h"

#include "cerver/threads/worker.h"

#include "cerver/utils/base64.h"
#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region kvp

KeyValuePair *key_value_pair_new (void) {

	KeyValuePair *kvp = (KeyValuePair *) malloc (sizeof (KeyValuePair));
	if (kvp) kvp->key = kvp->value = NULL;
	return kvp;

}

void key_value_pair_delete (void *kvp_ptr) {

	if (kvp_ptr) {
		KeyValuePair *kvp = (KeyValuePair *) kvp_ptr;

		if (kvp->key) str_delete (kvp->key);
		if (kvp->value) str_delete (kvp->value);

		free (kvp);
	}

}

KeyValuePair *key_value_pair_create (
	const char *key, const char *value
) {

	KeyValuePair *kvp = key_value_pair_new ();
	if (kvp) {
		kvp->key = key ? str_new (key) : NULL;
		kvp->value = value ? str_new (value) : NULL;
	}

	return kvp;

}

// a String with the characters between the two pointers, NULL without memory
static String *key_value_pair_piece (const char *first, const char *after) {

	String *piece = str_new (NULL);
	if (piece) {
		str_n_replace_with (piece, first, (size_t) (after - first));

		if (!piece->str) {
			str_delete (piece);
			piece = NULL;
		}
	}

	return piece;

}

// a pair without memory for its key or its value is not returned (it wrote in NULL)
static KeyValuePair *key_value_pair_create_pieces (
	const char *key_first, const char *key_after,
	const char *value_first, const char *value_after
) {

	KeyValuePair *kvp = NULL;

	if (key_first && key_after && value_first && value_after) {
		kvp = key_value_pair_new ();
		if (kvp) {
			kvp->key = key_value_pair_piece (key_first, key_after);
			kvp->value = key_value_pair_piece (value_first, value_after);

			if (!kvp->key || !kvp->value) {
				key_value_pair_delete (kvp);
				kvp = NULL;
			}
		}
	}

	return kvp;

}

const String *key_value_pairs_get_value (
	const DoubleList *pairs, const char *key
) {

	const String *value = NULL;

	if (pairs && key) {
		KeyValuePair *kvp = NULL;
		for (ListElement *le = dlist_start (pairs); le; le = le->next) {
			kvp = (KeyValuePair *) le->data;
			if (kvp->key && !strcmp (kvp->key->str, key)) {
				value = kvp->value;
				break;
			}
		}
	}

	return value;

}

// what is printed for the key or the value that a pair does not have
static const char *const key_value_pair_missing = { "" };

static inline const char *key_value_pair_string (const String *string) {

	return string ? string->str : key_value_pair_missing;

}

void key_value_pairs_print (const DoubleList *pairs) {

	if (pairs) {
		unsigned int idx = 1;
		KeyValuePair *kv = NULL;
		for (ListElement *le = dlist_start (pairs); le; le = le->next) {
			kv = (KeyValuePair *) le->data;

			(void) printf (
				"[%u] - %s = %s\n",
				idx, key_value_pair_string (kv->key), key_value_pair_string (kv->value)
			);

			idx++;
		}
	}

}

// a piece without a key or a value is not a pair
// without a list the pair is only counted
// returns 0 on success, 1 if the pair could not be allocated
static u8 http_query_pairs_insert (
	DoubleList *pairs, size_t *count,
	const char *key_first, const char *key_after,
	const char *value_first, const char *value_after
) {

	u8 retval = 0;

	if (key_first && key_after && value_first && value_after) {
		*count += 1;

		if (pairs) {
			KeyValuePair *kvp = key_value_pair_create_pieces (key_first, key_after, value_first, value_after);
			if (!kvp || dlist_insert_at_end (pairs, kvp)) {
				key_value_pair_delete (kvp);
				retval = 1;
			}
		}
	}

	return retval;

}

// adds the pairs of the query to the list, or only counts them when there is no list
// returns 0 on success, 1 if one of them could not be allocated
static u8 http_query_pairs_add (
	DoubleList *pairs, size_t *count, const char *first, const char *last
) {

	u8 errors = 0;

	const char *walk = first;
	const char *key_first = first;
	const char *key_after = NULL;
	const char *value_first = NULL;
	const char *value_after = NULL;

	for (; walk < last; walk++) {
		switch (*walk) {
			case '&': {
				if (value_first != NULL) value_after = walk;
				else key_after = walk;

				errors |= http_query_pairs_insert (pairs, count, key_first, key_after, value_first, value_after);

				if (walk + 1 < last) key_first = walk + 1;
				else key_first = NULL;

				key_after = NULL;
				value_first = NULL;
				value_after = NULL;
			} break;

			case '=': {
				if (key_after == NULL) {
					key_after = walk;
					if (walk + 1 <= last) {
						value_first = walk + 1;
						value_after = walk + 1;
					}
				}
			} break;

			default: break;
		}
	}

	if (value_first != NULL) value_after = walk;
	else key_after = walk;

	errors |= http_query_pairs_insert (pairs, count, key_first, key_after, value_first, value_after);

	return errors;

}

static size_t http_pairs_max = HTTP_PAIRS_DEFAULT_MAX;

void http_pairs_set_max (const size_t max) {

	__atomic_store_n (&http_pairs_max, max, __ATOMIC_RELAXED);

}

size_t http_pairs_get_max (void) {

	return __atomic_load_n (&http_pairs_max, __ATOMIC_RELAXED);

}

u8 http_query_pairs_parse (
	const char *first, const char *last, DoubleList **pairs
) {

	*pairs = NULL;

	// the pairs are counted before anything is created for them, with the walk that creates them
	size_t count = 0;
	(void) http_query_pairs_add (NULL, &count, first, last);

	const size_t max = http_pairs_get_max ();
	if (max && (count > max)) return HTTP_QUERY_PAIRS_TOO_MANY;

	*pairs = dlist_init (key_value_pair_delete, NULL);

	count = 0;

	return *pairs ? http_query_pairs_add (*pairs, &count, first, last) : 1;

}

DoubleList *http_parse_query_into_pairs (
	const char *first, const char *last
) {

	DoubleList *pairs = NULL;

	if (first && last) (void) http_query_pairs_parse (first, last, &pairs);

	return pairs;

}

const String *http_query_pairs_get_value (
	const DoubleList *pairs, const char *key
) {

	return key_value_pairs_get_value (pairs, key);

}

void http_query_pairs_print (const DoubleList *pairs) {

	key_value_pairs_print (pairs);

}
#pragma endregion
