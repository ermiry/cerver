#ifndef _CERVER_TESTS_TLS_H_
#define _CERVER_TESTS_TLS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

// the types of OpenSSL, without its headers (they use names that test.h defines as macros)
struct ssl_ctx_st;
struct ssl_st;
struct ssl_session_st;

// the ports of the servers of the suite, after the ones of the WebSocket suites
#define TLS_TEST_PORT_BASE					(12288)

#define TEST_CERTIFICATE_PATH_SIZE			256

// the records without data of a client that sends them without a pause, half of them with a sanitizer
#define TLS_TEST_FLOOD_RECORDS				(1 << 16)
#define TLS_TEST_FLOOD_RECORDS_SLOW			(1 << 15)
// valgrind runs one thread at a time: the memory is checked, not which client is answered first
#define TLS_TEST_FLOOD_RECORDS_VALGRIND		(1 << 12)

#define TLS_TEST_VALGRIND_PRELOAD			"vgpreload"

static inline bool tls_test_under_valgrind (void) {

	const char *preload = getenv ("LD_PRELOAD");

	return preload && strstr (preload, TLS_TEST_VALGRIND_PRELOAD);

}

static inline unsigned int tls_test_flood_records (const unsigned int scale) {

	unsigned int records = (scale > 1) ? TLS_TEST_FLOOD_RECORDS_SLOW : TLS_TEST_FLOOD_RECORDS;
	if (tls_test_under_valgrind ()) records = TLS_TEST_FLOOD_RECORDS_VALGRIND;

	return records;

}

// the certificates of a run, made in a folder of /tmp
typedef struct TestCertificates {

	char directory[TEST_CERTIFICATE_PATH_SIZE];

	char authority[TEST_CERTIFICATE_PATH_SIZE];
	char authority_key[TEST_CERTIFICATE_PATH_SIZE];

	char server_chain[TEST_CERTIFICATE_PATH_SIZE];
	char server_key[TEST_CERTIFICATE_PATH_SIZE];

	char other_chain[TEST_CERTIFICATE_PATH_SIZE];
	char other_key[TEST_CERTIFICATE_PATH_SIZE];

	char wildcard_chain[TEST_CERTIFICATE_PATH_SIZE];
	char wildcard_key[TEST_CERTIFICATE_PATH_SIZE];

	char client_chain[TEST_CERTIFICATE_PATH_SIZE];
	char client_key[TEST_CERTIFICATE_PATH_SIZE];

	char expired_chain[TEST_CERTIFICATE_PATH_SIZE];
	char expired_key[TEST_CERTIFICATE_PATH_SIZE];

	// valid, it expires before the warning of cerver (TLS_CERTIFICATE_EXPIRY_WARNING_DAYS)
	char expiring_chain[TEST_CERTIFICATE_PATH_SIZE];
	char expiring_key[TEST_CERTIFICATE_PATH_SIZE];

	// without alternative names, only the common name unnamed.test
	char unnamed_chain[TEST_CERTIFICATE_PATH_SIZE];
	char unnamed_key[TEST_CERTIFICATE_PATH_SIZE];

	char mismatch_key[TEST_CERTIFICATE_PATH_SIZE];

	char stranger_chain[TEST_CERTIFICATE_PATH_SIZE];
	char stranger_key[TEST_CERTIFICATE_PATH_SIZE];

	// the one of the server with a large comment: its flight of the handshake does not fit in a small socket
	char large_chain[TEST_CERTIFICATE_PATH_SIZE];
	char large_key[TEST_CERTIFICATE_PATH_SIZE];

} TestCertificates;

extern void test_certificates_create (TestCertificates *certificates);

extern void test_certificates_delete (TestCertificates *certificates);

extern void test_certificates_replace (const char *source, const char *target);

// what a raw client of OpenSSL offers
typedef struct RawTlsOptions {

	int min_version;
	int max_version;
	const char *ciphers12;
	const char *server_name;
	const unsigned char *alpn;
	unsigned int alpn_size;
	const char *authority;
	const char *client_chain;
	const char *client_key;
	struct ssl_session_st *session;
	const char *early_data;

	// sent in the same write as the last flight of the handshake, before anything else is read
	const void *first;
	size_t first_size;

	// the bytes of each write of the handshake and of first, 0 for whole flights
	size_t piece_size;

} RawTlsOptions;

typedef struct RawTls {

	int fd;
	struct ssl_ctx_st *ctx;
	struct ssl_st *ssl;
	bool connected;
	bool early_accepted;

} RawTls;

extern RawTls *raw_tls_connect (const u16 port, const RawTlsOptions *options);

// sends a request and returns the status of its response, 0 on an error
extern unsigned int raw_tls_request (RawTls *raw, const char *request, char *body, size_t body_size);

// the status of the response to the early data that was sent with the handshake
extern unsigned int raw_tls_response (RawTls *raw, char *body, size_t body_size);

extern void raw_tls_close (RawTls *raw);

// sends bytes that are not a whole handshake, the client can close its side after them
// returns true if the cerver closed the connection before the timeout of a raw client
extern bool raw_tls_is_refused (const u16 port, const void *bytes, const size_t size, const bool closes);

// the common name of the certificate of the cerver
extern void raw_tls_peer_name (const RawTls *raw, char *name, size_t size);

extern void tls_tests_settings (void);

extern void tls_tests_server (const TestCertificates *certificates);

extern void tls_tests_websocket (const TestCertificates *certificates);

extern void tls_tests_client (const TestCertificates *certificates);

extern void tls_tests_providers (const TestCertificates *certificates);

extern void tls_tests_cervers (const TestCertificates *certificates);

extern void tls_tests_listeners (const TestCertificates *certificates);

extern void tls_tests_disconnect (const TestCertificates *certificates);

#endif
