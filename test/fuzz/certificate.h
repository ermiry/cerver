#ifndef _CERVER_FUZZ_CERTIFICATE_H_
#define _CERVER_FUZZ_CERTIFICATE_H_

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#define FUZZ_QUIC_VALID_SECONDS			(60L * 60L * 24L * 365L)

static inline void fuzz_quic_check (const bool right) {

	if (!right) abort ();

}

static inline void fuzz_quic_certificate (const char *chain, const char *private_key) {

	EVP_PKEY *key = EVP_EC_gen ("P-256");
	X509 *certificate = X509_new ();
	fuzz_quic_check (key && certificate);

	(void) X509_set_version (certificate, 2);
	(void) ASN1_INTEGER_set (X509_get_serialNumber (certificate), 1);
	(void) X509_gmtime_adj (X509_getm_notBefore (certificate), 0);
	(void) X509_gmtime_adj (X509_getm_notAfter (certificate), FUZZ_QUIC_VALID_SECONDS);
	(void) X509_set_pubkey (certificate, key);

	X509_NAME *name = X509_get_subject_name (certificate);
	(void) X509_NAME_add_entry_by_txt (name, "CN", MBSTRING_ASC, (const unsigned char *) "localhost", -1, -1, 0);
	(void) X509_set_issuer_name (certificate, name);

	// the name that a client looks for
	X509_EXTENSION *names = X509V3_EXT_conf_nid (NULL, NULL, NID_subject_alt_name, "DNS:localhost");
	fuzz_quic_check (names && X509_add_ext (certificate, names, -1));
	X509_EXTENSION_free (names);

	(void) X509_sign (certificate, key, EVP_sha256 ());

	FILE *file = fopen (chain, "w");
	fuzz_quic_check (file && PEM_write_X509 (file, certificate) && !fclose (file));

	file = fopen (private_key, "w");
	fuzz_quic_check (file && PEM_write_PrivateKey (file, key, NULL, NULL, 0, NULL, NULL) && !fclose (file));

	X509_free (certificate);
	EVP_PKEY_free (key);

}

#endif
