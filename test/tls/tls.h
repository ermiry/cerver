#ifndef _CERVER_TESTS_TLS_H_
#define _CERVER_TESTS_TLS_H_

#include <stdbool.h>
#include <stddef.h>

#include <cerver/types/types.h>

#define TEST_CERTIFICATE_PATH_SIZE			256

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

	char mismatch_key[TEST_CERTIFICATE_PATH_SIZE];

	char stranger_chain[TEST_CERTIFICATE_PATH_SIZE];
	char stranger_key[TEST_CERTIFICATE_PATH_SIZE];

	// the one of the server with a large comment: its flight of the handshake is larger than a block
	char large_chain[TEST_CERTIFICATE_PATH_SIZE];
	char large_key[TEST_CERTIFICATE_PATH_SIZE];

	// another one with a large comment and the name of another cerver: the flights of the two do not fit together
	// in the output of a connection, and each one fits
	char wide_chain[TEST_CERTIFICATE_PATH_SIZE];
	char wide_key[TEST_CERTIFICATE_PATH_SIZE];

	// one with a comment so large that its flight does not fit in the output of a connection
	char huge_chain[TEST_CERTIFICATE_PATH_SIZE];
	char huge_key[TEST_CERTIFICATE_PATH_SIZE];

	// its comment can not be compressed
	char noise_chain[TEST_CERTIFICATE_PATH_SIZE];
	char noise_key[TEST_CERTIFICATE_PATH_SIZE];

	// signed by the authority, with the name of the server only in its common name: it has no alternative names
	char unnamed_chain[TEST_CERTIFICATE_PATH_SIZE];
	char unnamed_key[TEST_CERTIFICATE_PATH_SIZE];
	// an authority that is not a root, its name is signed by the one of the tests, and a server that it signed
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

// writes a certificate of a client, signed by the authority of the tests, that expires these seconds from now
extern void test_certificates_client_short (
	const TestCertificates *certificates, const long seconds, char *chain, char *key
);

extern void test_certificates_replace (const char *source, const char *target);

// the types of OpenSSL, without its headers (they use names that test.h defines as macros)
struct ssl_session_st;

// the versions that a raw client can ask for, also the ones that cerver never takes
typedef enum RawTlsVersion {

	RAW_TLS_VERSION_ANY		= 0,
	RAW_TLS_VERSION_1_0		= 1,
	RAW_TLS_VERSION_1_1		= 2,
	RAW_TLS_VERSION_1_2		= 3,
	RAW_TLS_VERSION_1_3		= 4

} RawTlsVersion;

// the number of OpenSSL of a version, for the options of a raw client; 0 for any
extern int raw_tls_versions (const RawTlsVersion version);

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
	// asks for the status of the certificate of the cerver, the answer of OCSP that it staples
	bool status;
	// its first hello has the key of a group that no cerver takes, so the cerver asks for another one (TLS 1.3)
	bool retries;
	// the name of that second hello, NULL for the same one
	const char *second_name;

} RawTlsOptions;

// a raw client that no alert of its peer failed, and the alert of a record that did not decrypt
#define RAW_TLS_ALERT_NONE				(-1)
#define RAW_TLS_ALERT_BAD_RECORD		20

// what a step of a raw client left
typedef enum RawTlsStep {

	RAW_TLS_STEP_DONE		= 0,
	RAW_TLS_STEP_READ		= 1,
	RAW_TLS_STEP_CLOSED		= 2,
	RAW_TLS_STEP_FAILED		= 3

} RawTlsStep;

// a client of OpenSSL over memory: its bytes are taken from it and the ones of its peer are given to it
typedef struct RawTls RawTls;

extern RawTls *raw_tls_create (const RawTlsOptions *options);

extern void raw_tls_delete (RawTls *raw);

// the alert of its peer that failed the client, RAW_TLS_ALERT_NONE when it failed without one
extern int raw_tls_alert (const RawTls *raw);

extern RawTlsStep raw_tls_handshake (RawTls *raw);

// the bytes that the client wrote, at most size; 0 without them
extern size_t raw_tls_take (RawTls *raw, void *buffer, const size_t size);

// the bytes that its peer wrote
extern bool raw_tls_give (RawTls *raw, const void *data, const size_t size);

extern RawTlsStep raw_tls_write (RawTls *raw, const void *data, const size_t size);

// early data, before the handshake: with the session of a ticket that allows it
extern RawTlsStep raw_tls_write_early (RawTls *raw, const void *data, const size_t size);

extern RawTlsStep raw_tls_read (RawTls *raw, void *buffer, const size_t size, size_t *read);

// a key update goes with the next write of the client; requested asks its peer for one too
extern bool raw_tls_key_update (RawTls *raw, const bool requested);

// a renegotiation of TLS 1.2 starts with the next handshake of the client
extern bool raw_tls_renegotiate (RawTls *raw);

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

// the session of the client, to resume it in another one; the caller frees it
extern struct ssl_session_st *raw_tls_session_get (RawTls *raw);

// whether the session has what a resumption needs: in TLS 1.3, the ticket that the cerver sent after its handshake
extern bool raw_tls_session_is_resumable (const struct ssl_session_st *session);

extern void raw_tls_session_free (struct ssl_session_st *session);

extern bool raw_tls_resumed (const RawTls *raw);

// whether the certificate that the cerver showed has the name
extern bool raw_tls_covers (const RawTls *raw, const char *name);

extern bool raw_tls_early_accepted (const RawTls *raw);

extern int raw_tls_version (const RawTls *raw);

extern bool raw_tls_alpn_is (const RawTls *raw, const char *protocol);

// whether the cerver stapled a successful answer of OCSP, for a client that asked for the status
extern bool raw_tls_stapled (const RawTls *raw);

// how many authorities the cerver named when it asked the client for its certificate
extern int raw_tls_authorities (const RawTls *raw);

// a responder of OCSP of the test, in a port of the loopback: it answers when the test wants, whatever it is asked
typedef struct TestResponder TestResponder;

// its answers are good ones for the certificate of the server, and end these seconds from now; NULL when it failed
extern TestResponder *test_responder_create (const TestCertificates *certificates, const long seconds);

// the same, with the certificate of its authority these times in each answer: an answer of more bytes
extern TestResponder *test_responder_create_padded (
	const TestCertificates *certificates, const long seconds, const unsigned int padding
);

// its answers are good ones for a certificate, of the issuer that signed it and signed by another certificate
extern TestResponder *test_responder_create_signed (
	const char *chain, const char *issuer, const char *signer, const char *signer_key, const long seconds
);

// the next answers are good ones for the certificate of the server that end these seconds from now
extern void test_responder_answer (
	TestResponder *responder, const TestCertificates *certificates, const long seconds
);

extern void test_responder_delete (TestResponder *responder);

extern const char *test_responder_url (const TestResponder *responder);

// the next one that asks: its fd, -1 when nobody asked
extern int test_responder_accept (const TestResponder *responder);

// reads the request of the one that asked, answers it and closes it
extern void test_responder_send (const TestResponder *responder, const int fd);

// loads a configuration file of the provider in its global library context, as an application does
extern bool test_library_configuration_load (const char *path);

// whether a new context of the provider, of the application, has TLS 1.3 as its minimum version
extern bool test_library_minimum_is_1_3 (void);

// adds a key store of the application to the global library context of the provider
extern bool test_library_builtin_add (const char *name);

extern void tls_tests_settings (void);

extern void tls_tests_blocks (void);

extern void tls_tests_contexts (const TestCertificates *certificates);

extern void tls_tests_pair (const TestCertificates *certificates);

extern void tls_tests_peers (const TestCertificates *certificates);

extern void tls_tests_blocking (const TestCertificates *certificates);

// after tls_tests_peers (), with its certificates: a whole handshake of a client that is not the one of cerver with a
// context of the provider (a CryptoTlsContext); returns the session of the client, to resume it
extern struct ssl_session_st *tls_test_session (void *context);

// returns whether a context resumes the session, that is freed
extern bool tls_test_resumes (struct ssl_session_st *session, void *context);

// returns whether a context staples an answer of OCSP in a handshake
extern bool tls_test_staples (void *context);

// what the transport of TLS of the event loops does with the output of a connection, in memory
extern void tls_tests_secure (const TestCertificates *certificates);

// whether the key of a cerver can be in the token of the tests; it prints why when it can not
extern bool tls_test_token_available (void);

// the certificate of the server with its key in the token, made the first time
extern void tls_test_token_settings (void *settings);

extern void tls_tests_cervers (const TestCertificates *certificates);

extern void tls_tests_served (const TestCertificates *certificates);

extern void tls_tests_client (const TestCertificates *certificates);

#endif
