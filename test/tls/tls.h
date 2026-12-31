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

	// an authority that is not a root, signed by the one of the tests, and a server that it signed
	char issuer_chain[TEST_CERTIFICATE_PATH_SIZE];
	char issuer_key[TEST_CERTIFICATE_PATH_SIZE];
	char issued_chain[TEST_CERTIFICATE_PATH_SIZE];
	char issued_key[TEST_CERTIFICATE_PATH_SIZE];

	// the ones that it signed for its answers of OCSP: the second one does not say that it can sign them
	char delegate_chain[TEST_CERTIFICATE_PATH_SIZE];
	char delegate_key[TEST_CERTIFICATE_PATH_SIZE];
	char undelegated_chain[TEST_CERTIFICATE_PATH_SIZE];
	char undelegated_key[TEST_CERTIFICATE_PATH_SIZE];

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

	// the one of early_data, 0 for the length of its string
	size_t early_size;

	// the receive buffer of the socket, set before its connect (), 0 for the one of the system
	int receive_buffer;

} RawTlsOptions;

// the bytes of the largest secret of a cipher of TLS
#define RAW_TLS_SECRET_SIZE					64

typedef struct RawTls {

	int fd;
	struct ssl_ctx_st *ctx;
	struct ssl_st *ssl;
	bool connected;
	bool early_accepted;

	// the one of the bytes that the client writes after its handshake with TLS 1.3
	unsigned char secret[RAW_TLS_SECRET_SIZE];
	size_t secret_size;

} RawTls;

extern RawTls *raw_tls_connect (const u16 port, const RawTlsOptions *options);

// sends a request and returns the status of its response, 0 on an error
extern unsigned int raw_tls_request (RawTls *raw, const char *request, char *body, size_t body_size);

// the status of the response to the early data that was sent with the handshake
extern unsigned int raw_tls_response (RawTls *raw, char *body, size_t body_size);

// the types of the records that a test writes by itself, and the message of a key update that asks for nothing
#define RAW_TLS_RECORD_HANDSHAKE			22
#define RAW_TLS_RECORD_APPLICATION			23
#define RAW_TLS_KEY_UPDATE					{ 24, 0, 0, 1, 0 }

// writes a record of TLS 1.3 that OpenSSL does not write (one without bytes of the application), with the keys of the
// client after these updates of them, and with its place among the records of those keys. The session of the client
// does not know about it: nothing else of it is read by its peer after
// returns the size of the record, 0 when it could not be written
extern size_t raw_tls_forge (
	const RawTls *raw, const unsigned int updates, const unsigned char place,
	const unsigned char type, const void *data, const size_t size,
	unsigned char *record, const size_t record_size
);

extern void raw_tls_close (RawTls *raw);

// returns true if the kernel encrypts the records of a TCP connection (kTLS)
extern bool test_ktls_available (void);

// returns true if a test with kTLS can run, a kernel without it is written: the test of that name did not check it
extern bool test_ktls_check (const char *name);

// sends bytes that are not a whole handshake, the client can close its side after them
// returns true if the cerver closed the connection before the timeout of a raw client
extern bool raw_tls_is_refused (const u16 port, const void *bytes, const size_t size, const bool closes);

// the common name of the certificate of the cerver
extern void raw_tls_peer_name (const RawTls *raw, char *name, size_t size);

extern void tls_tests_configuration (const TestCertificates *certificates);

extern void tls_tests_settings (void);

extern void tls_tests_server (const TestCertificates *certificates);

extern void tls_tests_websocket (const TestCertificates *certificates);

extern void tls_tests_client (const TestCertificates *certificates);

extern void tls_tests_providers (const TestCertificates *certificates);

extern void tls_tests_cervers (const TestCertificates *certificates);

extern void tls_tests_listeners (const TestCertificates *certificates);

extern void tls_tests_disconnect (const TestCertificates *certificates);

extern void tls_tests_deferred (const TestCertificates *certificates);

extern void tls_tests_events (const TestCertificates *certificates);

extern void tls_tests_cache (const TestCertificates *certificates);

#endif
