#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include "../test.h"
#include "quic.h"

#define TOKEN_TEST_HOUR					((u64) 3600000000)
#define TOKEN_TEST_SECOND				((u64) 1000000)

typedef struct TokenTest {

	QuicSecrets secrets;
	struct sockaddr_storage peer;
	QuicConnectionId original;
	QuicConnectionId retry;
	u8 token[QUIC_TOKEN_SIZE_MAX];
	size_t length;

} TokenTest;

static void token_create (TokenTest *test, const u64 now) {

	(void) memset (test, 0, sizeof (TokenTest));
	test_check_unsigned_eq (quic_secrets_init (&test->secrets), 0, NULL);

	struct sockaddr_in *four = (struct sockaddr_in *) &test->peer;
	four->sin_family = AF_INET;
	four->sin_port = htons (4000);
	four->sin_addr.s_addr = htonl (0x0a000001);

	test->original.length = QUIC_CONNECTION_ID_SIZE;
	(void) memset (test->original.bytes, 7, QUIC_CONNECTION_ID_SIZE);
	test->retry.length = 9;
	(void) memset (test->retry.bytes, 8, 9);

	test_check_unsigned_eq (quic_token_write (
		&test->secrets, &test->peer, &test->original, &test->retry, now, test->token, &test->length
	), 0, NULL);
	test_check_true (test->length <= QUIC_TOKEN_SIZE_MAX);

}

static QuicTokenResult token_read (const TokenTest *test, const u64 now) {

	QuicConnectionId original;
	const QuicTokenResult result = quic_token_read (
		&test->secrets, test->token, test->length, &test->peer, &test->retry, now, &original
	);

	if (result == QUIC_TOKEN_RESULT_VALID) test_check_true (quic_connection_id_equal (&original, &test->original));

	return result;

}

static void test_token_time (void) {

	TokenTest test;
	const u64 now = 5 * TOKEN_TEST_SECOND;
	token_create (&test, now);

	test_check_int_eq (token_read (&test, now), QUIC_TOKEN_RESULT_VALID, NULL);
	test_check_int_eq (token_read (&test, now + (10 * TOKEN_TEST_SECOND)), QUIC_TOKEN_RESULT_VALID, NULL);
	test_check_int_eq (token_read (&test, now + (10 * TOKEN_TEST_SECOND) + 1), QUIC_TOKEN_RESULT_INVALID, NULL);
	test_check_int_eq (token_read (&test, now - 1), QUIC_TOKEN_RESULT_INVALID, NULL);

	// the key of the last hour is good for some time more
	const u64 end = TOKEN_TEST_HOUR - TOKEN_TEST_SECOND;
	token_create (&test, end);
	test_check_int_eq (token_read (&test, end + (2 * TOKEN_TEST_SECOND)), QUIC_TOKEN_RESULT_VALID, NULL);
	test_check_int_eq (token_read (&test, end + (30 * TOKEN_TEST_SECOND)), QUIC_TOKEN_RESULT_INVALID, NULL);
	test_check_int_eq (token_read (&test, end + (90 * TOKEN_TEST_SECOND)), QUIC_TOKEN_RESULT_NONE, NULL);

}

static void test_token_changed (void) {

	TokenTest test;
	token_create (&test, 1);

	// any byte that changes makes it one of nobody
	for (size_t i = 0; i < test.length; i++) {
		test.token[i] ^= 0x10;
		test_check_int_eq (token_read (&test, 2), QUIC_TOKEN_RESULT_NONE, NULL);
		test.token[i] ^= 0x10;
	}

	for (size_t i = 0; i < test.length; i++) {
		QuicConnectionId original;
		test_check_int_eq (
			quic_token_read (&test.secrets, test.token, i, &test.peer, &test.retry, 2, &original), QUIC_TOKEN_RESULT_NONE, NULL
		);
	}

	struct sockaddr_in *four = (struct sockaddr_in *) &test.peer;
	four->sin_port = htons (4001);
	test_check_int_eq (token_read (&test, 2), QUIC_TOKEN_RESULT_INVALID, NULL);
	four->sin_port = htons (4000);
	four->sin_addr.s_addr = htonl (0x0a000002);
	test_check_int_eq (token_read (&test, 2), QUIC_TOKEN_RESULT_INVALID, NULL);
	four->sin_addr.s_addr = htonl (0x0a000001);

	test.retry.bytes[3] ^= 1;
	test_check_int_eq (token_read (&test, 2), QUIC_TOKEN_RESULT_INVALID, NULL);
	test.retry.bytes[3] ^= 1;
	test_check_int_eq (token_read (&test, 2), QUIC_TOKEN_RESULT_VALID, NULL);

	// another start of the server has other secrets
	test_check_unsigned_eq (quic_secrets_init (&test.secrets), 0, NULL);
	test_check_int_eq (token_read (&test, 2), QUIC_TOKEN_RESULT_NONE, NULL);

}

static void test_token_reset (void) {

	TokenTest test;
	token_create (&test, 1);

	u8 first[QUIC_RESET_TOKEN_SIZE];
	u8 second[QUIC_RESET_TOKEN_SIZE];
	test_check_unsigned_eq (quic_secrets_reset (&test.secrets, &test.retry, first), 0, NULL);
	test_check_unsigned_eq (quic_secrets_reset (&test.secrets, &test.retry, second), 0, NULL);
	test_check_int_eq (memcmp (first, second, sizeof (first)), 0, NULL);

	test.retry.bytes[8] ^= 1;
	test_check_unsigned_eq (quic_secrets_reset (&test.secrets, &test.retry, second), 0, NULL);
	test_check_true (memcmp (first, second, sizeof (first)) != 0);

	u64 hash = 0;
	u64 other = 0;
	test_check_unsigned_eq (quic_secrets_hash (&test.secrets, &test.original, &test.peer, &hash), 0, NULL);
	((struct sockaddr_in *) &test.peer)->sin_port = htons (4001);
	test_check_unsigned_eq (quic_secrets_hash (&test.secrets, &test.original, &test.peer, &other), 0, NULL);
	test_check_true (hash != other);

}

void quic_tests_token (void) {

	(void) printf ("Testing QUIC tokens...\n");

	if (quic_provider_available ()) {
		test_run (test_token_time);
		test_run (test_token_changed);
		test_run (test_token_reset);
	}

}
