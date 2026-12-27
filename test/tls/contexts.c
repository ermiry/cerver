#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

// the key of a key store with its PIN, as the URIs of PKCS #11 carry it (RFC 7512 section 2.4)
#define CONTEXTS_TEST_KEY_PLACE			"pkcs11:token=cerver;object=key"
#define CONTEXTS_TEST_KEY_PIN			"7c1f93aa"
#define CONTEXTS_TEST_KEY_URI			CONTEXTS_TEST_KEY_PLACE "?pin-value=" CONTEXTS_TEST_KEY_PIN

#define CONTEXTS_TEST_PIN_ATTRIBUTE		"pin-value"

// the password of a key, that nobody is asked for
#define CONTEXTS_PASSWORD				"5d2e81"

// a chain that is made of two others, in the folder of the certificates
#define CONTEXTS_TEST_TORN_NAME			"torn.pem"
#define CONTEXTS_TEST_PATH_SIZE			(TEST_CERTIFICATE_PATH_SIZE * 2)
#define CONTEXTS_TEST_LINE_SIZE			256
// the last line of a certificate in a file
#define CONTEXTS_TEST_CERTIFICATE_END	"-----END CERTIFICATE-----"

// the room for a size as text
#define CONTEXTS_TEST_NUMBER_SIZE		32

static const TestCertificates *contexts_certificates = NULL;

// the context of a cerver that is not made: its error is written, with its NUL
static void contexts_fails (TlsSettings *settings, char *error, const size_t error_size) {

	(void) memset (error, 0, error_size);

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (settings, true, true, error, error_size);
	if (context) cerver_crypto_provider_tls_context_release (context);

	test_check_null_ptr (context);
	test_check (error[0] != '\0', "a context that failed has no reason");
	test_check_true (strlen (error) < error_size);

}

static void contexts_works (TlsSettings *settings) {

	char error[TLS_ERROR_SIZE] = { 0 };

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (settings, true, true, error, sizeof (error));
	if (!context) (void) fprintf (stderr, "%s\n", error);
	test_check_ptr (context);

	cerver_crypto_provider_tls_context_release (context);

}

static TlsSettings *contexts_settings (void) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (
		tls_settings_add_certificate (
			settings, contexts_certificates->server_chain, contexts_certificates->server_key
		),
		0, NULL
	);

	return settings;

}

// a key with a password can not be used, and nobody is asked for it: the right one waits in the standard input
static void contexts_password (void) {

	const TestCertificates *files = contexts_certificates;

	char path[TEST_CERTIFICATE_PATH_SIZE * 2];
	(void) snprintf (path, sizeof (path), "%s/password.key", files->directory);

	BIO *in = BIO_new_file (files->server_key, "r");
	EVP_PKEY *key = in ? PEM_read_bio_PrivateKey (in, NULL, NULL, NULL) : NULL;
	BIO_free (in);
	test_check_ptr (key);

	BIO *out = BIO_new_file (path, "w");
	test_check_ptr (out);
	test_check_int_eq (
		PEM_write_bio_PKCS8PrivateKey (
			out, key, EVP_aes_256_cbc (), CONTEXTS_PASSWORD, sizeof (CONTEXTS_PASSWORD) - 1, NULL, NULL
		),
		1, NULL
	);
	BIO_free (out);
	EVP_PKEY_free (key);

	int ends[2];
	test_check_int_eq (pipe (ends), 0, NULL);
	const char answer[] = CONTEXTS_PASSWORD "\n";
	test_check_int_eq ((int) write (ends[1], answer, sizeof (answer) - 1), (int) sizeof (answer) - 1, NULL);
	(void) close (ends[1]);

	const int previous = dup (STDIN_FILENO);
	test_check_int_eq (dup2 (ends[0], STDIN_FILENO), STDIN_FILENO, NULL);
	(void) close (ends[0]);

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, files->server_chain, path), 0, NULL);

	char error[TLS_ERROR_SIZE];
	contexts_fails (settings, error, sizeof (error));
	test_check_ptr (strstr (error, path));
	tls_settings_delete (settings);

	if (previous >= 0) {
		(void) dup2 (previous, STDIN_FILENO);
		(void) close (previous);
	}

	(void) unlink (path);

}

// the files of a certificate that can not be used: each one has its reason, with the file
static void test_contexts_files (void) {

	const TestCertificates *files = contexts_certificates;
	char error[TLS_ERROR_SIZE];

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, files->server_chain, files->mismatch_key), 0, NULL);
	contexts_fails (settings, error, sizeof (error));
	test_check_ptr (strstr (error, files->mismatch_key));
	tls_settings_delete (settings);

	settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, "/tmp/cerver-no-such.pem", files->server_key), 0, NULL);
	contexts_fails (settings, error, sizeof (error));
	test_check_ptr (strstr (error, "/tmp/cerver-no-such.pem"));
	tls_settings_delete (settings);

	settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, files->expired_chain, files->expired_key), 0, NULL);
	contexts_fails (settings, error, sizeof (error));
	test_check_ptr (strstr (error, files->expired_chain));
	tls_settings_delete (settings);

	contexts_password ();

	// a cerver without a certificate
	settings = tls_settings_create ();
	contexts_fails (settings, error, sizeof (error));
	tls_settings_delete (settings);

	settings = contexts_settings ();
	contexts_works (settings);
	tls_settings_delete (settings);

}

// the first flight of a cerver has to fit in the output of a connection: a certificate that is too large for it
// is refused when the context is made, with its file and the two sizes, and not in each handshake. Each
// handshake sends one certificate: many large ones that fit by themselves are taken
static void test_contexts_flight (void) {

	const TestCertificates *files = contexts_certificates;
	char error[TLS_ERROR_SIZE];
	char limit[CONTEXTS_TEST_NUMBER_SIZE];

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, files->huge_chain, files->huge_key), 0, NULL);
	contexts_fails (settings, error, sizeof (error));
	test_check_ptr (strstr (error, files->huge_chain));

	(void) snprintf (limit, sizeof (limit), "%zu", (size_t) TLS_FLIGHT_MAX_SIZE);
	test_check_ptr (strstr (error, limit));
	tls_settings_delete (settings);

	// after a certificate that fits
	settings = contexts_settings ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, files->huge_chain, files->huge_key), 0, NULL);
	contexts_fails (settings, error, sizeof (error));
	test_check_ptr (strstr (error, files->huge_chain));
	tls_settings_delete (settings);

	settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, files->large_chain, files->large_key), 0, NULL);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, files->wide_chain, files->wide_key), 0, NULL);
	contexts_works (settings);
	tls_settings_delete (settings);

}

// appends the text of a file to another one, until a mark when it has one (the mark included)
static void contexts_append (FILE *out, const char *path, const char *mark) {

	FILE *in = fopen (path, "r");
	test_check_ptr (in);

	char line[CONTEXTS_TEST_LINE_SIZE];
	bool marked = false;
	while (in && !marked && fgets (line, sizeof (line), in)) {
		test_check_true (fputs (line, out) >= 0);

		marked = mark && (strstr (line, mark) != NULL);
	}

	if (in) (void) fclose (in);

}

// a chain that was read while it was written again, in the same file: the certificate of a renewal that is not
// whole yet and what the file had before after it. Its key matches, and the certificate after it did not issue
// it: the context is not made, so a reload keeps the one that it had
static void test_contexts_chain_torn (void) {

	const TestCertificates *files = contexts_certificates;
	char error[TLS_ERROR_SIZE];

	char torn[CONTEXTS_TEST_PATH_SIZE];
	(void) snprintf (torn, sizeof (torn), "%s/%s", files->directory, CONTEXTS_TEST_TORN_NAME);

	FILE *out = fopen (torn, "w");
	test_check_ptr (out);
	if (out) {
		contexts_append (out, files->server_chain, CONTEXTS_TEST_CERTIFICATE_END);
		contexts_append (out, files->stranger_chain, NULL);

		(void) fclose (out);
	}

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, torn, files->server_key), 0, NULL);
	contexts_fails (settings, error, sizeof (error));
	test_check_ptr (strstr (error, torn));
	tls_settings_delete (settings);

	(void) unlink (torn);

}

// the PIN of a key in a key store is never in the reason of an error, that is logged: the place of the key is
static void test_contexts_key_pin (void) {

	char error[TLS_ERROR_SIZE];

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, contexts_certificates->server_chain, CONTEXTS_TEST_KEY_URI), 0, NULL
	);

	// no key store was loaded: the key is not found
	contexts_fails (settings, error, sizeof (error));

	test_check (strstr (error, CONTEXTS_TEST_KEY_PIN) == NULL, "the PIN of the key is in the error");
	test_check (strstr (error, CONTEXTS_TEST_PIN_ATTRIBUTE) == NULL, "the attributes of the PIN are in the error");
	test_check_ptr (strstr (error, CONTEXTS_TEST_KEY_PLACE));

	tls_settings_delete (settings);

}

// a cerver that asks its clients for a certificate must have the authorities that sign them: without them every
// certificate would fail, or the ones of the system would be trusted for it
static void test_contexts_client_verify (void) {

	char error[TLS_ERROR_SIZE];

	const TlsClientVerify modes[] = { TLS_CLIENT_VERIFY_OPTIONAL, TLS_CLIENT_VERIFY_REQUIRED };

	for (size_t index = 0; index < (sizeof (modes) / sizeof (modes[0])); index++) {
		TlsSettings *settings = contexts_settings ();
		tls_settings_set_client_verify (settings, modes[index]);

		contexts_fails (settings, error, sizeof (error));
		test_check_ptr (strstr (error, "authorities"));

		test_check_unsigned_eq (tls_settings_set_ca (settings, contexts_certificates->authority, NULL), 0, NULL);
		contexts_works (settings);

		tls_settings_delete (settings);
	}

	// a file of authorities without a certificate is not one: a key is a valid PEM
	TlsSettings *settings = contexts_settings ();
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_REQUIRED);
	test_check_unsigned_eq (tls_settings_set_ca (settings, contexts_certificates->server_key, NULL), 0, NULL);
	contexts_fails (settings, error, sizeof (error));
	test_check_ptr (strstr (error, contexts_certificates->server_key));
	tls_settings_delete (settings);

	// without the verification the authorities are not needed
	settings = contexts_settings ();
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_NONE);
	contexts_works (settings);
	tls_settings_delete (settings);

}

// the ciphers that do not authenticate the cerver or that do not encrypt are not accepted by their names,
// also next to a good one and in a system that allows all of them
static void test_contexts_ciphers (void) {

	const char *ciphers[] = {
		"TLS_DH_anon_WITH_AES_128_GCM_SHA256", "TLS_ECDH_anon_WITH_AES_128_CBC_SHA",
		"TLS_ECDHE_ECDSA_WITH_NULL_SHA", "TLS_RSA_WITH_NULL_SHA256",
		"TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256:TLS_ECDH_anon_WITH_AES_128_CBC_SHA"
	};

	char error[TLS_ERROR_SIZE];

	for (size_t index = 0; index < (sizeof (ciphers) / sizeof (ciphers[0])); index++) {
		TlsSettings *settings = contexts_settings ();
		test_check_unsigned_eq (tls_settings_set_ciphers (settings, ciphers[index], NULL), 0, NULL);
		contexts_fails (settings, error, sizeof (error));
		test_check_ptr (strstr (error, "no authentication or no encryption"));
		tls_settings_delete (settings);
	}

	// one of TLS 1.3 that only has integrity: a provider without it does not know its name
	TlsSettings *settings = contexts_settings ();
	test_check_unsigned_eq (tls_settings_set_ciphers (settings, NULL, "TLS_SHA256_SHA256"), 0, NULL);
	contexts_fails (settings, error, sizeof (error));
	tls_settings_delete (settings);

	// one that only lowers the security is still accepted
	settings = contexts_settings ();
	test_check_unsigned_eq (tls_settings_set_ciphers (
		settings, "TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA", "TLS_AES_128_GCM_SHA256"
	), 0, NULL);
	contexts_works (settings);
	tls_settings_delete (settings);

}

void tls_tests_contexts (const TestCertificates *certificates) {

	(void) printf ("Testing TLS contexts...\n");

	contexts_certificates = certificates;

	test_run (test_contexts_files);
	test_run (test_contexts_flight);
	test_run (test_contexts_chain_torn);
	test_run (test_contexts_key_pin);
	test_run (test_contexts_client_verify);
	test_run (test_contexts_ciphers);

	(void) printf ("Done!\n");

}
