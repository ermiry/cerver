#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cerver/http/jwt/jwt.h>
#include <cerver/http/jwt/key.h>

#include "../test.h"
#include "common.h"
#include "jwt.h"

static void test_jwt_new (void) {

	jwt_t *jwt = NULL;
	int ret = 0;

	ret = jwt_new (NULL);
	test_check_int_eq (ret, EINVAL, NULL);

	ret = jwt_new (&jwt);
	test_check_int_eq (ret, 0, NULL);
	test_check (jwt != NULL, NULL);

	jwt_free (jwt);

}

static void test_jwt_dup (void) {

	jwt_t *jwt = NULL, *new_jwt = NULL;
	int ret = 0;
	const char *val = NULL;
	time_t now;
	long valint;

	new_jwt = jwt_dup (NULL);
	test_check (new_jwt == NULL, NULL);

	ret = jwt_new (&jwt);
	test_check_int_eq (ret, 0, NULL);
	test_check (jwt != NULL, NULL);

	ret = jwt_add_grant (jwt, "iss", "test");
	test_check_int_eq (ret, 0, NULL);

	new_jwt = jwt_dup (jwt);
	test_check (new_jwt != NULL, NULL);

	val = jwt_get_grant (new_jwt, "iss");
	test_check (val != NULL, NULL);
	test_check_str_eq (val, "test", NULL);

	test_check_int_eq (jwt_get_alg (new_jwt), JWT_ALG_NONE, NULL);

	now = time (NULL);
	ret = jwt_add_grant_int (jwt, "iat", (long)now);
	test_check_int_eq (ret, 0, NULL);

	valint = jwt_get_grant_int (jwt, "iat");
	test_check (((long) now) == valint, NULL);

	jwt_free (new_jwt);
	jwt_free (jwt);

}

static void test_jwt_dup_signed (void) {

	unsigned char key256[128] = "012345678901234567890123456789XY";
	jwt_t *jwt = NULL, *new_jwt = NULL;
	int ret = 0;
	const char *val = NULL;

	ret = jwt_new (&jwt);
	test_check_int_eq (ret, 0, NULL);
	test_check (jwt != NULL, NULL);

	ret = jwt_add_grant (jwt, "iss", "test");
	test_check_int_eq (ret, 0, NULL);

	ret = jwt_set_alg (jwt, JWT_ALG_HS256, key256, 32);
	test_check_int_eq (ret, 0, NULL);

	new_jwt = jwt_dup (jwt);
	test_check (new_jwt != NULL, NULL);

	val = jwt_get_grant (new_jwt, "iss");
	test_check (val != NULL, NULL);
	test_check_str_eq (val, "test", NULL);

	test_check_int_eq (jwt_get_alg (new_jwt), JWT_ALG_HS256, NULL);

	jwt_free (new_jwt);
	jwt_free (jwt);

}

static void test_jwt_dup_is_not_encoded (jwt_t *jwt) {

	errno = 0;
	test_check_null_ptr (jwt_encode_str (jwt));
	test_check_int_eq (errno, EINVAL, NULL);

	FILE *out = tmpfile ();
	test_check_ptr (out);
	test_check_int_eq (jwt_encode_fp (jwt, out), EINVAL, NULL);
	test_check_int_eq ((int) ftell (out), 0, NULL);
	(void) fclose (out);

}

// the copy of a token that was decoded with a JwtKey is not an unsigned one:
// without its key none of them can be encoded
static void test_jwt_dup_decoded_with (const JwtKey *private_key, const JwtKey *public_key, const jwt_alg_t alg) {

	jwt_t *jwt = NULL;
	test_check_int_eq (jwt_new (&jwt), 0, NULL);
	test_check_int_eq (jwt_add_grant (jwt, "iss", "test"), 0, NULL);

	char *token = jwt_encode_with_key (jwt, private_key);
	test_check_ptr (token);
	jwt_free (jwt);

	jwt_t *decoded = NULL;
	test_check_int_eq (jwt_decode_with_key (&decoded, token, strlen (token), public_key), 0, NULL);
	test_check_int_eq (jwt_get_alg (decoded), alg, NULL);

	jwt_t *copy = jwt_dup (decoded);
	test_check_ptr (copy);
	test_check_int_eq (jwt_get_alg (copy), alg, NULL);

	test_jwt_dup_is_not_encoded (decoded);
	test_jwt_dup_is_not_encoded (copy);

	// with the key the copy is the same token
	char *encoded = jwt_encode_with_key (copy, private_key);
	test_check_ptr (encoded);
	test_check_str_eq (encoded, token, NULL);

	jwt_free_str (encoded);
	jwt_free_str (token);
	jwt_free (copy);
	jwt_free (decoded);

}

static void test_jwt_dup_decoded_with_key (void) {

	static const unsigned char secret[] = "012345678901234567890123456789XY";

	JwtKey *secret_key = jwt_key_create (JWT_ALG_HS256, JWT_KEY_TYPE_PRIVATE, secret, sizeof (secret) - 1, NULL);
	test_check_ptr (secret_key);
	test_jwt_dup_decoded_with (secret_key, secret_key, JWT_ALG_HS256);
	jwt_key_delete (secret_key);

	read_key ("rsa_key_2048.pem");
	JwtKey *private_key = jwt_key_create (JWT_ALG_RS256, JWT_KEY_TYPE_PRIVATE, key, key_len, NULL);
	test_check_ptr (private_key);

	read_key ("rsa_key_2048-pub.pem");
	JwtKey *public_key = jwt_key_create (JWT_ALG_RS256, JWT_KEY_TYPE_PUBLIC, key, key_len, NULL);
	test_check_ptr (public_key);

	test_jwt_dup_decoded_with (private_key, public_key, JWT_ALG_RS256);

	jwt_key_delete (private_key);
	jwt_key_delete (public_key);

}

void jwt_tests_new (void) {

	(void) printf ("Testing JWT new_jwt...\n");

	test_jwt_new ();
	test_jwt_dup ();
	test_jwt_dup_signed ();
	test_jwt_dup_decoded_with_key ();

	(void) printf ("Done!\n");

}
