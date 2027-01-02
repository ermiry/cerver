#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <limits.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cerver/types/types.h"

#include "cerver/crypto/provider.h"

#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

#include "cerver/utils/log.h"

#ifdef CERVER_CRYPTO_OPENSSL

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/conf.h>
#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/http.h>
#include <openssl/ocsp.h>
#include <openssl/params.h>
#include <openssl/pem.h>
#include <openssl/provider.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/store.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>


// the defaults of RFC 9325: ECDHE with AEAD in TLS 1.2, the ciphers of RFC 8446 in TLS 1.3
#define CRYPTO_TLS_CIPHERS12_DEFAULT	"ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"	\
										"ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"	\
										"ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305"
#define CRYPTO_TLS_CIPHERS13_DEFAULT	"TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256"
#define CRYPTO_TLS_GROUPS_DEFAULT		"X25519MLKEM768:X25519:P-256:P-384"
#define CRYPTO_TLS_GROUPS_CLASSIC		"X25519:P-256:P-384"

// the cipher list that has every cipher, to find a cipher by its IANA name
#define CRYPTO_TLS_CIPHERS_ALL			"ALL:COMPLEMENTOFALL"
// the separator of a list of ciphers
#define CRYPTO_TLS_LIST_SEPARATOR		":"

// a file is read in pieces of these bytes: 2^12
#define CRYPTO_TLS_FILE_CHUNK_SIZE		4096
// the name in the configuration file of the provider of the section with its modules, and the one that cerver adds
// for its keys
#define CRYPTO_TLS_CONFIGURATION_MODULES	"openssl_conf"
#define CRYPTO_TLS_KEYS_CONFIGURATION		"cerver_keys"
// a file that is read whole to memory grows by this factor, up to 2^24 bytes
#define CRYPTO_TLS_FILE_GROWTH			2
#define CRYPTO_TLS_FILE_MAX_SIZE		16777216

// the size of a file goes into a digest as these bytes, the most significant first
#define CRYPTO_TLS_FILE_SIZE_BYTES		8
#define CRYPTO_TLS_BYTE_BITS			8
#define CRYPTO_TLS_BYTE_MASK			0xff

// where the query of an URI starts: the PIN of a key in a key store is one of its attributes
#define CRYPTO_TLS_URI_QUERY			'?'

// a name with a wildcard of one level: "*." and the rest of the name, that starts with its dot
#define CRYPTO_TLS_WILDCARD_PREFIX			"*."
#define CRYPTO_TLS_WILDCARD_PREFIX_LENGTH	(sizeof (CRYPTO_TLS_WILDCARD_PREFIX) - 1)
#define CRYPTO_TLS_WILDCARD_LENGTH			1
#define CRYPTO_TLS_LABEL_SEPARATOR			'.'

// the mode of the file of the keys of the tickets, and the provider that loading another one stops
#define CRYPTO_TLS_KEYS_FILE_MODE			"rb"
#define CRYPTO_TLS_DEFAULT_PROVIDER			"default"

// the ALPN of a web cerver without one in its settings
#define CRYPTO_TLS_WEB_ALPN				"http/1.1"
// the most bytes of the protocols of ALPN in the wire format
#define CRYPTO_TLS_ALPN_WIRE_SIZE		1024

// what the first flight of a cerver takes besides its certificate, its signature and its staple: 2^12
#define CRYPTO_TLS_FLIGHT_MARGIN		4096
// the bytes of the size of each name of an authority in the request of a certificate
#define CRYPTO_TLS_FLIGHT_NAME_HEADER	2

// the context of the session ids of the cache of a cerver
#define CRYPTO_TLS_SESSION_ID_CONTEXT	"cerver"

// what the context of each session starts with, with its end
#define CRYPTO_TLS_SESSION_LABEL		"cerver tls session v1"

// the name of the sessions of a listener is copied where the digest of a cerver with mTLS goes
TLS_STATIC_ASSERT (TLS_SESSION_CONTEXT_SIZE <= EVP_MAX_MD_SIZE, "the name of the sessions does not fit in their context");

// the sessions that a client keeps for their destinations: 2^6
#define CRYPTO_TLS_CLIENT_CACHE_SIZE	64

// the keys of the tickets: the current one and the previous ones that still decrypt
#define CRYPTO_TLS_TICKET_KEYS_MAX		TLS_TICKET_KEYS_MAX
// the keys of cerver that are kept: the current one and the previous one
#define CRYPTO_TLS_TICKET_KEYS_KEPT		2
// the seconds until a rotation that failed is tried again
#define CRYPTO_TLS_TICKET_KEYS_RETRY_SECONDS	64
#define CRYPTO_TLS_TICKET_NAME_SIZE		16
#define CRYPTO_TLS_TICKET_HMAC_SIZE		32
#define CRYPTO_TLS_TICKET_AES_SIZE		32
#define CRYPTO_TLS_TICKET_KEY_SIZE		80
#define CRYPTO_TLS_TICKET_IV_SIZE		16
// the digest of the HMAC of the tickets
#define CRYPTO_TLS_TICKET_DIGEST		"SHA256"

// what the callback of the tickets returns
#define CRYPTO_TLS_TICKET_FAILED		(-1)
#define CRYPTO_TLS_TICKET_NONE			0
#define CRYPTO_TLS_TICKET_CURRENT		1
#define CRYPTO_TLS_TICKET_RENEW			2

// the seconds of a day
#define CRYPTO_TLS_SECONDS_PER_DAY		86400

// the seconds of the slack of an OCSP answer, and the times between its refreshes
#define CRYPTO_TLS_OCSP_SLACK_SECONDS	300
#define CRYPTO_TLS_OCSP_RETRY_SECONDS	64
#define CRYPTO_TLS_OCSP_DEFAULT_SECONDS	4096
// an OCSP answer is renewed at half of its validity
#define CRYPTO_TLS_OCSP_RENEW_DIVISOR	2
// what a refresh returns for a context that does not staple
#define CRYPTO_TLS_OCSP_NOT_STAPLED		2

// what the PEM of a certificates revocation list starts with
#define CRYPTO_TLS_CRL_MARK				"-----BEGIN X509 CRL-----"

// what the library takes as a password that could not be read
#define CRYPTO_TLS_KEY_NO_PASSWORD		(-1)

// the request to a responder: its content types and the most bytes of its answer (2^16)
#define CRYPTO_TLS_OCSP_REQUEST_TYPE	"application/ocsp-request"
#define CRYPTO_TLS_OCSP_RESPONSE_TYPE	"application/ocsp-response"
#define CRYPTO_TLS_OCSP_MAX_RESPONSE	65536

// the result of the verification of a certificate that verified
#define CRYPTO_TLS_VERIFY_OK			X509_V_OK

// the alerts that are counted as a failure of a certificate or of ALPN (RFC 8446 section 6)
#define CRYPTO_TLS_ALERT_BAD_CERTIFICATE			42
#define CRYPTO_TLS_ALERT_ILLEGAL_PARAMETER			47
#define CRYPTO_TLS_ALERT_UNKNOWN_CA					48
#define CRYPTO_TLS_ALERT_CERTIFICATE_REQUIRED		116
#define CRYPTO_TLS_ALERT_NO_APPLICATION_PROTOCOL	120

// the size of the hex of a byte, with its NUL
#define CRYPTO_TLS_HEX_BYTE_SIZE		3
// the size of an IP address as text
#define CRYPTO_TLS_ADDRESS_SIZE			64
// the size of the bytes of an IPv6 address
#define CRYPTO_TLS_IPV6_SIZE			16
// the size of the bytes of an IPv4 address
#define CRYPTO_TLS_IPV4_SIZE			4

#pragma region types

// a key of the tickets
typedef struct CryptoTlsTicketKey {

	u8 name[CRYPTO_TLS_TICKET_NAME_SIZE];
	u8 hmac[CRYPTO_TLS_TICKET_HMAC_SIZE];
	u8 aes[CRYPTO_TLS_TICKET_AES_SIZE];

} CryptoTlsTicketKey;

// a session that a client keeps for a destination
typedef struct CryptoTlsCachedSession {

	char destination[TLS_DESTINATION_SIZE];
	SSL_SESSION *session;
	u64 used;

} CryptoTlsCachedSession;

// a certificate of a cerver with its own SSL_CTX, the names it answers to and its OCSP answer
typedef struct CryptoTlsCertificate {

	struct CryptoTlsContext *context;

	SSL_CTX *ctx;
	X509 *leaf;
	X509 *issuer;

	char **names;
	size_t n_names;

	u8 *ocsp;
	size_t ocsp_size;
	time_t ocsp_next_update;
	// when its answer is asked for again, 0 the first time; guarded by the mutex of its context
	time_t ocsp_at;

} CryptoTlsCertificate;

struct CryptoTlsContext {

	unsigned int references;
	bool server;

	pthread_mutex_t mutex;

	// a cerver: one per certificate, the first is the default
	CryptoTlsCertificate *certificates;
	size_t n_certificates;

	// a client
	SSL_CTX *client_ctx;
	CryptoTlsCachedSession cache[CRYPTO_TLS_CLIENT_CACHE_SIZE];
	u64 cache_clock;

	u8 alpn[CRYPTO_TLS_ALPN_WIRE_SIZE];
	unsigned int alpn_size;

	TlsClientVerify verify;
	u32 early_data;

	// a cerver: the context of the ids of its sessions, before the name that each client asks for
	unsigned char session_context[EVP_MAX_MD_SIZE];
	unsigned int session_context_size;

	bool tickets;
	bool shared_ticket_keys;
	CryptoTlsTicketKey ticket_keys[CRYPTO_TLS_TICKET_KEYS_MAX];
	size_t n_ticket_keys;
	time_t ticket_keys_rotated;

	bool ocsp_stapling;
	char *ocsp_responder;
	// the certificate that a refresh asks for first, and if a refresh already left one out; guarded by the mutex
	size_t ocsp_first;
	bool ocsp_left_out;

	// the bytes of the file of the authorities, only while the context is made: read once
	unsigned char *authorities;
	size_t authorities_size;

	// the library context of the key stores, NULL when the key store was taken from the global one
	OSSL_LIB_CTX *key_library;
	OSSL_PROVIDER *default_provider;
	OSSL_PROVIDER *key_store;
	char *key_store_properties;

};

struct CryptoTlsSession {

	CryptoTlsContext *context;
	TlsConnection *connection;

	SSL *ssl;
	BIO *bio;

	char destination[TLS_DESTINATION_SIZE];

	// the only protocol of ALPN that it takes, NULL for the ones of its context
	const char *protocol;

};

#pragma endregion

#pragma region bio

static BIO_METHOD *crypto_tls_bio_method = NULL;
static pthread_once_t crypto_tls_bio_once = PTHREAD_ONCE_INIT;

static int crypto_tls_bio_write (BIO *bio, const char *data, int size) {

	CryptoTlsSession *session = (CryptoTlsSession *) BIO_get_data (bio);
	BIO_clear_retry_flags (bio);

	// never a retry: the room of the output is checked before the session writes, so a write that does not fit
	// is an error of the session
	return tls_connection_output_append (session->connection, data, (size_t) size) ? size : -1;

}

static int crypto_tls_bio_read (BIO *bio, char *data, int size) {

	CryptoTlsSession *session = (CryptoTlsSession *) BIO_get_data (bio);
	BIO_clear_retry_flags (bio);

	// without records it is always a retry: the connection knows whether its socket ended
	const size_t taken = tls_connection_input_take (session->connection, data, (size_t) size);
	if (!taken) BIO_set_retry_read (bio);

	return taken ? (int) taken : -1;

}

static long crypto_tls_bio_ctrl (BIO *bio, int command, long number, void *pointer) {

	(void) number;
	(void) pointer;

	CryptoTlsSession *session = (CryptoTlsSession *) BIO_get_data (bio);

	long retval = 0;

	switch (command) {
		// the connection sends the output, never the BIO
		case BIO_CTRL_FLUSH: retval = 1; break;
		case BIO_CTRL_PENDING: retval = (long) tls_input_waiting (&session->connection->input); break;
		case BIO_CTRL_WPENDING: retval = (long) session->connection->output.waiting; break;
		default: break;
	}

	return retval;

}

static int crypto_tls_bio_create (BIO *bio) {

	BIO_set_init (bio, 1);

	return 1;

}

static void crypto_tls_bio_method_create (void) {

	BIO_METHOD *method = BIO_meth_new (BIO_get_new_index () | BIO_TYPE_SOURCE_SINK, "cerver");
	if (method) {
		(void) BIO_meth_set_write (method, crypto_tls_bio_write);
		(void) BIO_meth_set_read (method, crypto_tls_bio_read);
		(void) BIO_meth_set_ctrl (method, crypto_tls_bio_ctrl);
		(void) BIO_meth_set_create (method, crypto_tls_bio_create);
	}

	crypto_tls_bio_method = method;

}

static BIO_METHOD *crypto_tls_bio_get_method (void) {

	(void) pthread_once (&crypto_tls_bio_once, crypto_tls_bio_method_create);

	return crypto_tls_bio_method;

}

#pragma endregion

#pragma region errors

static void crypto_tls_error (char *error, const size_t error_size, const char *what, const char *where) {

	char reason[TLS_ERROR_SIZE] = { 0 };
	const unsigned long code = ERR_peek_last_error ();
	if (code) ERR_error_string_n (code, reason, sizeof (reason));

	(void) snprintf (error, error_size, "%s %s%s%s", what, where ? where : "", code ? " - " : "", reason);

	ERR_clear_error ();

}

// the reason of an alert, of the peer or of this side
TlsFailure cerver_crypto_provider_tls_alert_failure (const int alert) {

	TlsFailure failure = TLS_FAILURE_PROTOCOL;

	// illegal_parameter is between the alerts of a certificate and is not one of them
	if (alert == CRYPTO_TLS_ALERT_NO_APPLICATION_PROTOCOL) failure = TLS_FAILURE_ALPN;
	else if (alert == CRYPTO_TLS_ALERT_ILLEGAL_PARAMETER) failure = TLS_FAILURE_PROTOCOL;
	else if (
		((alert >= CRYPTO_TLS_ALERT_BAD_CERTIFICATE) && (alert <= CRYPTO_TLS_ALERT_UNKNOWN_CA))
		|| (alert == CRYPTO_TLS_ALERT_CERTIFICATE_REQUIRED)
	) failure = TLS_FAILURE_CERTIFICATE;

	return failure;

}

static TlsFailure crypto_tls_failure_of_reason (const int reason) {

	TlsFailure failure = TLS_FAILURE_PROTOCOL;

	switch (reason) {
		case SSL_R_CERTIFICATE_VERIFY_FAILED:
		case SSL_R_PEER_DID_NOT_RETURN_A_CERTIFICATE:
		case SSL_R_NO_CERTIFICATES_RETURNED:
			failure = TLS_FAILURE_CERTIFICATE;
			break;

		case SSL_R_NO_APPLICATION_PROTOCOL: failure = TLS_FAILURE_ALPN; break;

		default:
			if (reason > SSL_AD_REASON_OFFSET) failure = cerver_crypto_provider_tls_alert_failure (reason - SSL_AD_REASON_OFFSET);
			break;
	}

	return failure;

}

// the reason of a failed handshake from the error queue
static TlsFailure crypto_tls_failure (const int ssl_error) {

	TlsFailure failure = TLS_FAILURE_PROTOCOL;

	if (ssl_error == SSL_ERROR_ZERO_RETURN) failure = TLS_FAILURE_CLOSED;
	else if (ssl_error == SSL_ERROR_SSL) {
		const unsigned long code = ERR_peek_last_error ();
		if (ERR_GET_LIB (code) == ERR_LIB_SSL) failure = crypto_tls_failure_of_reason (ERR_GET_REASON (code));
	}

	ERR_clear_error ();

	return failure;

}

static CryptoTlsResult crypto_tls_result (const int ssl_error) {

	CryptoTlsResult result = CRYPTO_TLS_RESULT_FAILED;

	if ((ssl_error == SSL_ERROR_WANT_READ) || (ssl_error == SSL_ERROR_WANT_WRITE)) result = CRYPTO_TLS_RESULT_WANT_READ;
	else if (ssl_error == SSL_ERROR_ZERO_RETURN) result = CRYPTO_TLS_RESULT_CLOSED;

	return result;

}

#pragma endregion

#pragma region names

// the DNS names of the subject alternative name of a certificate
static bool crypto_tls_certificate_names (CryptoTlsCertificate *certificate) {

	bool retval = true;

	GENERAL_NAMES *names = (GENERAL_NAMES *) X509_get_ext_d2i (certificate->leaf, NID_subject_alt_name, NULL, NULL);
	const int count = names ? sk_GENERAL_NAME_num (names) : 0;

	if (count > 0) {
		certificate->names = (char **) calloc ((size_t) count, sizeof (char *));
		retval = (certificate->names != NULL);
	}

	for (int index = 0; retval && (index < count); index++) {
		const GENERAL_NAME *name = sk_GENERAL_NAME_value (names, index);
		if (name->type == GEN_DNS) {
			const ASN1_IA5STRING *dns = name->d.dNSName;
			char *copy = strndup ((const char *) ASN1_STRING_get0_data (dns), (size_t) ASN1_STRING_length (dns));
			if (copy) certificate->names[certificate->n_names++] = copy;
			else retval = false;
		}
	}

	GENERAL_NAMES_free (names);

	return retval;

}

// a name matches exactly or by a wildcard of one level (*.example.com, RFC 9525 section 6.3)
static bool crypto_tls_name_matches (const char *pattern, const char *name, const bool wildcard) {

	bool retval = false;

	if (!wildcard) {
		retval = !strcasecmp (pattern, name);
	}

	// the label that the wildcard takes ends at the first dot of the name
	else if (!strncmp (pattern, CRYPTO_TLS_WILDCARD_PREFIX, CRYPTO_TLS_WILDCARD_PREFIX_LENGTH)) {
		const char *rest = strchr (name, CRYPTO_TLS_LABEL_SEPARATOR);
		retval = rest && (rest != name) && !strcasecmp (pattern + CRYPTO_TLS_WILDCARD_LENGTH, rest);
	}

	return retval;

}

static CryptoTlsCertificate *crypto_tls_certificate_with_name (
	CryptoTlsContext *context, const char *name, const bool wildcard
) {

	CryptoTlsCertificate *found = NULL;

	for (size_t index = 0; !found && (index < context->n_certificates); index++) {
		CryptoTlsCertificate *certificate = &context->certificates[index];

		for (size_t name_index = 0; !found && (name_index < certificate->n_names); name_index++) {
			if (crypto_tls_name_matches (certificate->names[name_index], name, wildcard)) found = certificate;
		}
	}

	return found;

}

// SNI: the certificate whose name matches, exactly first and by a wildcard after; the default without one
static int crypto_tls_server_name_callback (SSL *ssl, int *alert, void *argument) {

	(void) alert;

	CryptoTlsContext *context = (CryptoTlsContext *) argument;

	const CryptoTlsCertificate *certificate = NULL;

	const char *name = SSL_get_servername (ssl, TLSEXT_NAMETYPE_host_name);
	if (name) {
		certificate = crypto_tls_certificate_with_name (context, name, false);
		if (!certificate) certificate = crypto_tls_certificate_with_name (context, name, true);
	}

	// also the default one: the first hello of a client that was asked for another could have chosen a certificate
	if (!certificate) certificate = &context->certificates[0];

	if (certificate->ctx != SSL_get_SSL_CTX (ssl)) (void) SSL_set_SSL_CTX (ssl, certificate->ctx);

	return SSL_TLSEXT_ERR_OK;

}

#pragma endregion

#pragma region alpn

// a cipher with forward secrecy and an AEAD: every one of TLS 1.3, and the ones of TLS 1.2 that RFC 9325 keeps
static bool crypto_tls_cipher_is_modern (const SSL_CIPHER *cipher) {

	const int key_exchange = SSL_CIPHER_get_kx_nid (cipher);

	const bool forward = (key_exchange == NID_kx_ecdhe) || (key_exchange == NID_kx_dhe) || (key_exchange == NID_kx_any);

	return forward && SSL_CIPHER_is_aead (cipher);

}

// HTTP/2 is never spoken over a cipher that it forbids (RFC 9113 section 9.2.2): the one that the handshake
// chose is known when the protocol is selected
static bool crypto_tls_alpn_takes (SSL *ssl, const u8 *protocol, const size_t length) {

	bool takes = true;

	if ((length == (sizeof (TLS_ALPN_HTTP2) - 1)) && !memcmp (protocol, TLS_ALPN_HTTP2, length)) {
		const SSL_CIPHER *cipher = SSL_get_pending_cipher (ssl);

		takes = cipher && crypto_tls_cipher_is_modern (cipher);
	}

	return takes;

}

// whether a client offers a protocol, between the ones that it sent in the format of the wire
static bool crypto_tls_alpn_offers (
	const unsigned char *offered, const unsigned int offered_size, const u8 *protocol, const size_t length
) {

	bool offers = false;

	unsigned int at = 0;
	while (!offers && (at < offered_size)) {
		const unsigned int size = offered[at];

		offers = (size == length) && ((at + 1 + size) <= offered_size) && !memcmp (offered + at + 1, protocol, length);

		at += 1 + size;
	}

	return offers;

}

// the first protocol of the cerver that the client offers and that its cipher can carry; without one the
// handshake fails with its alert (RFC 7301 section 3.2). What is selected are bytes of the context, that outlive
// the callback
static int crypto_tls_alpn_select_callback (
	SSL *ssl, const unsigned char **out, unsigned char *out_size,
	const unsigned char *in, unsigned int in_size, void *argument
) {

	const CryptoTlsContext *context = (const CryptoTlsContext *) argument;

	int result = SSL_TLSEXT_ERR_ALERT_FATAL;

	const CryptoTlsSession *session = (const CryptoTlsSession *) SSL_get_app_data (ssl);
	const char *only = session ? session->protocol : NULL;
	if (only && crypto_tls_alpn_offers (in, in_size, (const u8 *) only, strlen (only))) {
		*out = (const unsigned char *) only;
		*out_size = (unsigned char) strlen (only);

		result = SSL_TLSEXT_ERR_OK;
	}

	unsigned int at = only ? context->alpn_size : 0;
	while ((result != SSL_TLSEXT_ERR_OK) && (at < context->alpn_size)) {
		const u8 *protocol = context->alpn + at + 1;
		const size_t length = context->alpn[at];

		if (crypto_tls_alpn_takes (ssl, protocol, length) && crypto_tls_alpn_offers (in, in_size, protocol, length)) {
			*out = protocol;
			*out_size = (unsigned char) length;

			result = SSL_TLSEXT_ERR_OK;
		}

		at += 1 + (unsigned int) length;
	}

	return result;

}

#pragma endregion

#pragma region tickets

// a new key takes the place of the current one, that still decrypts; without random bytes the keys stay as they are
static void crypto_tls_ticket_keys_rotate_locked (CryptoTlsContext *context, const time_t now) {

	CryptoTlsTicketKey key;

	if (RAND_bytes ((unsigned char *) &key, (int) sizeof (CryptoTlsTicketKey)) == 1) {
		(void) memmove (
			&context->ticket_keys[1], &context->ticket_keys[0],
			(CRYPTO_TLS_TICKET_KEYS_MAX - 1) * sizeof (CryptoTlsTicketKey)
		);

		context->ticket_keys[0] = key;
		context->ticket_keys_rotated = now;

		// only the current key and the previous one are kept
		if (context->n_ticket_keys < CRYPTO_TLS_TICKET_KEYS_KEPT) context->n_ticket_keys += 1;

		// a key that was retired does not stay in memory
		OPENSSL_cleanse (
			&context->ticket_keys[context->n_ticket_keys],
			(CRYPTO_TLS_TICKET_KEYS_MAX - context->n_ticket_keys) * sizeof (CryptoTlsTicketKey)
		);
	}

	OPENSSL_cleanse (&key, sizeof (CryptoTlsTicketKey));

}

void cerver_crypto_provider_tls_context_rotate_ticket_keys (CryptoTlsContext *context) {

	(void) pthread_mutex_lock (&context->mutex);

	if (!context->shared_ticket_keys) crypto_tls_ticket_keys_rotate_locked (context, time (NULL));

	(void) pthread_mutex_unlock (&context->mutex);

}

time_t cerver_crypto_provider_tls_context_ticket_keys_refresh (CryptoTlsContext *context, const time_t now) {

	time_t seconds = 0;

	(void) pthread_mutex_lock (&context->mutex);

	if (!context->shared_ticket_keys) {
		if ((now - context->ticket_keys_rotated) >= TLS_TICKET_KEYS_ROTATION_SECONDS) {
			crypto_tls_ticket_keys_rotate_locked (context, now);
		}

		// a rotation that failed is tried again soon
		seconds = TLS_TICKET_KEYS_ROTATION_SECONDS - (now - context->ticket_keys_rotated);
		if (seconds <= 0) seconds = CRYPTO_TLS_TICKET_KEYS_RETRY_SECONDS;
	}

	(void) pthread_mutex_unlock (&context->mutex);

	return seconds;

}

// the keys of a context with their clock, taken with its mutex
static void crypto_tls_ticket_keys_copy (
	CryptoTlsContext *context, CryptoTlsTicketKey *keys, size_t *n_keys, time_t *rotated
) {

	(void) pthread_mutex_lock (&context->mutex);

	(void) memcpy (keys, context->ticket_keys, sizeof (context->ticket_keys));
	*n_keys = context->n_ticket_keys;
	*rotated = context->ticket_keys_rotated;

	(void) pthread_mutex_unlock (&context->mutex);

}

void cerver_crypto_provider_tls_context_ticket_keys_inherit (CryptoTlsContext *context, CryptoTlsContext *previous) {

	if (
		context && previous && (context != previous)
		&& !context->shared_ticket_keys && !previous->shared_ticket_keys
	) {
		CryptoTlsTicketKey keys[CRYPTO_TLS_TICKET_KEYS_MAX];
		size_t n_keys = 0;
		time_t rotated = 0;
		crypto_tls_ticket_keys_copy (previous, keys, &n_keys, &rotated);

		(void) pthread_mutex_lock (&context->mutex);

		(void) memcpy (context->ticket_keys, keys, sizeof (context->ticket_keys));
		context->n_ticket_keys = n_keys;
		context->ticket_keys_rotated = rotated;

		(void) pthread_mutex_unlock (&context->mutex);

		OPENSSL_cleanse (keys, sizeof (keys));
	}

}

bool cerver_crypto_provider_tls_context_ticket_keys_are_clean (CryptoTlsContext *context) {

	static const CryptoTlsTicketKey none = { { 0 }, { 0 }, { 0 } };

	bool clean = true;

	(void) pthread_mutex_lock (&context->mutex);

	for (size_t index = context->n_ticket_keys; clean && (index < CRYPTO_TLS_TICKET_KEYS_MAX); index++) {
		clean = !memcmp (&context->ticket_keys[index], &none, sizeof (CryptoTlsTicketKey));
	}

	(void) pthread_mutex_unlock (&context->mutex);

	return clean;

}

static bool crypto_tls_ticket_hmac (EVP_MAC_CTX *hmac, const CryptoTlsTicketKey *key) {

	OSSL_PARAM parameters[] = {
		OSSL_PARAM_construct_octet_string (OSSL_MAC_PARAM_KEY, (void *) key->hmac, CRYPTO_TLS_TICKET_HMAC_SIZE),
		OSSL_PARAM_construct_utf8_string (OSSL_MAC_PARAM_DIGEST, (char *) CRYPTO_TLS_TICKET_DIGEST, 0),
		OSSL_PARAM_construct_end ()
	};

	return EVP_MAC_CTX_set_params (hmac, parameters) == 1;

}

static int crypto_tls_ticket_encrypt (
	CryptoTlsContext *context, unsigned char *name, unsigned char *iv, EVP_CIPHER_CTX *cipher, EVP_MAC_CTX *hmac
) {

	int retval = -1;

	// the keys rotate with the clock of the one that owns the context, never while a ticket is made
	if (context->n_ticket_keys && (RAND_bytes (iv, CRYPTO_TLS_TICKET_IV_SIZE) == 1)) {
		const CryptoTlsTicketKey *key = &context->ticket_keys[0];
		(void) memcpy (name, key->name, CRYPTO_TLS_TICKET_NAME_SIZE);

		if (
			(EVP_EncryptInit_ex (cipher, EVP_aes_256_cbc (), NULL, key->aes, iv) == 1)
			&& crypto_tls_ticket_hmac (hmac, key)
		) {
			retval = CRYPTO_TLS_TICKET_CURRENT;
		}
	}

	return retval;

}

static int crypto_tls_ticket_decrypt (
	CryptoTlsContext *context, const unsigned char *name, const unsigned char *iv,
	EVP_CIPHER_CTX *cipher, EVP_MAC_CTX *hmac
) {

	int retval = CRYPTO_TLS_TICKET_NONE;

	for (size_t index = 0; !retval && (index < context->n_ticket_keys); index++) {
		const CryptoTlsTicketKey *key = &context->ticket_keys[index];

		if (!memcmp (name, key->name, CRYPTO_TLS_TICKET_NAME_SIZE)) {
			const bool ready = (EVP_DecryptInit_ex (cipher, EVP_aes_256_cbc (), NULL, key->aes, iv) == 1)
				&& crypto_tls_ticket_hmac (hmac, key);

			// a ticket of an older key is renewed with the current one
			retval = !ready ? -1 : (index ? CRYPTO_TLS_TICKET_RENEW : CRYPTO_TLS_TICKET_CURRENT);
		}
	}

	return retval;

}

static int crypto_tls_ticket_callback (
	SSL *ssl, unsigned char *name, unsigned char *iv,
	EVP_CIPHER_CTX *cipher, EVP_MAC_CTX *hmac, int encrypt
) {

	// a session is never created without it: without it no ticket is made or taken
	CryptoTlsSession *session = (CryptoTlsSession *) SSL_get_app_data (ssl);
	if (!session) return CRYPTO_TLS_TICKET_FAILED;

	CryptoTlsContext *context = session->context;

	(void) pthread_mutex_lock (&context->mutex);

	const int retval = encrypt ?
		crypto_tls_ticket_encrypt (context, name, iv, cipher, hmac) :
		crypto_tls_ticket_decrypt (context, name, iv, cipher, hmac);

	(void) pthread_mutex_unlock (&context->mutex);

	return retval;

}

// the shared keys of the tickets: 80 bytes each, the first encrypts
static bool crypto_tls_ticket_keys_read (
	CryptoTlsContext *context, const char *path, char *error, const size_t error_size
) {

	bool retval = false;

	FILE *file = fopen (path, CRYPTO_TLS_KEYS_FILE_MODE);
	if (file) {
		u8 bytes[CRYPTO_TLS_TICKET_KEY_SIZE];
		while (
			(context->n_ticket_keys < CRYPTO_TLS_TICKET_KEYS_MAX)
			&& (fread (bytes, 1, sizeof (bytes), file) == sizeof (bytes))
		) {
			CryptoTlsTicketKey *key = &context->ticket_keys[context->n_ticket_keys++];
			(void) memcpy (key->name, bytes, CRYPTO_TLS_TICKET_NAME_SIZE);
			(void) memcpy (key->hmac, bytes + CRYPTO_TLS_TICKET_NAME_SIZE, CRYPTO_TLS_TICKET_HMAC_SIZE);
			(void) memcpy (
				key->aes, bytes + CRYPTO_TLS_TICKET_NAME_SIZE + CRYPTO_TLS_TICKET_HMAC_SIZE, CRYPTO_TLS_TICKET_AES_SIZE
			);
		}

		if (
			(context->n_ticket_keys == CRYPTO_TLS_TICKET_KEYS_MAX)
			&& (fread (bytes, 1, sizeof (bytes), file) == sizeof (bytes))
		) {
			cerver_log_warning (
				"The file of the keys of the tickets has more than %d keys, the ones after them are not used: %s",
				CRYPTO_TLS_TICKET_KEYS_MAX, path
			);
		}

		(void) fclose (file);

		retval = (context->n_ticket_keys > 0);
		OPENSSL_cleanse (bytes, sizeof (bytes));
	}

	if (!retval) (void) snprintf (error, error_size, "the keys of the tickets %s could not be read", path);

	return retval;

}

#pragma endregion

#pragma region ocsp

// an answer without a next update has no end; one that passed it is not stapled: a client that verifies it would end
// the connection, and without a staple it asks the responder by itself
static bool crypto_tls_ocsp_is_current (const CryptoTlsCertificate *certificate) {

	return certificate->ocsp && certificate->ocsp_size
		&& (!certificate->ocsp_next_update || (certificate->ocsp_next_update > time (NULL)));

}

// the status callback: the answer that was fetched, without a staple when there is none that is current
static int crypto_tls_ocsp_status_callback (SSL *ssl, void *argument) {

	CryptoTlsCertificate *certificate = (CryptoTlsCertificate *) argument;
	CryptoTlsContext *context = certificate->context;

	int retval = SSL_TLSEXT_ERR_NOACK;

	// SNI can change the certificate after the callback was chosen
	SSL_CTX *ctx = SSL_get_SSL_CTX (ssl);
	for (size_t index = 0; index < context->n_certificates; index++) {
		if (context->certificates[index].ctx == ctx) certificate = &context->certificates[index];
	}

	(void) pthread_mutex_lock (&context->mutex);

	if (crypto_tls_ocsp_is_current (certificate)) {
		unsigned char *copy = (unsigned char *) OPENSSL_memdup (certificate->ocsp, certificate->ocsp_size);
		if (copy && (SSL_set_tlsext_status_ocsp_resp (ssl, copy, (long) certificate->ocsp_size) == 1)) {
			retval = SSL_TLSEXT_ERR_OK;
		}

		else {
			OPENSSL_free (copy);
		}
	}

	(void) pthread_mutex_unlock (&context->mutex);

	return retval;

}

// the URL of the responder: the one of the settings or the first of the AIA of the certificate
static char *crypto_tls_ocsp_url (const CryptoTlsContext *context, X509 *leaf) {

	char *url = NULL;

	if (context->ocsp_responder) {
		url = strdup (context->ocsp_responder);
	}

	else {
		STACK_OF (OPENSSL_STRING) *urls = X509_get1_ocsp (leaf);
		if (urls && (sk_OPENSSL_STRING_num (urls) > 0)) url = strdup (sk_OPENSSL_STRING_value (urls, 0));
		X509_email_free (urls);
	}

	return url;

}

// a POST of the request to the responder, with its deadline: a responder that does not answer never holds the
// start of the cerver nor its maintenance
static OCSP_RESPONSE *crypto_tls_ocsp_request (const char *url, OCSP_REQUEST *request, const time_t timeout) {

	OCSP_RESPONSE *response = NULL;

	char *host = NULL;
	char *port = NULL;
	char *path = NULL;
	int secure = 0;

	if (OCSP_parse_url (url, &host, &port, &path, &secure) && !secure) {
		BIO *request_bio = ASN1_item_i2d_mem_bio (ASN1_ITEM_rptr (OCSP_REQUEST), (const ASN1_VALUE *) request);

		BIO *response_bio = request_bio ? OSSL_HTTP_transfer (
			NULL, host, port, path, 0, NULL, NULL, NULL, NULL, NULL, NULL, 0, NULL,
			CRYPTO_TLS_OCSP_REQUEST_TYPE, request_bio, CRYPTO_TLS_OCSP_RESPONSE_TYPE, 1,
			CRYPTO_TLS_OCSP_MAX_RESPONSE, (int) timeout, 0
		) : NULL;

		// the item form, the macro of d2i_OCSP_RESPONSE_bio () casts its functions
		if (response_bio) {
			response = (OCSP_RESPONSE *) ASN1_item_d2i_bio (ASN1_ITEM_rptr (OCSP_RESPONSE), response_bio, NULL);
		}

		BIO_free (response_bio);
		BIO_free (request_bio);
	}

	OPENSSL_free (host);
	OPENSSL_free (port);
	OPENSSL_free (path);

	return response;

}

// verifies an answer: its signature with the issuer, the status of the certificate and its validity
static bool crypto_tls_ocsp_verify (
	const CryptoTlsCertificate *certificate, OCSP_RESPONSE *response, OCSP_CERTID *id, time_t *next_update
) {

	bool retval = false;

	OCSP_BASICRESP *basic = (OCSP_response_status (response) == OCSP_RESPONSE_STATUS_SUCCESSFUL) ?
		OCSP_response_get1_basic (response) : NULL;

	X509_STORE *store = basic ? X509_STORE_new () : NULL;
	STACK_OF (X509) *chain = store ? sk_X509_new_null () : NULL;

	if (chain && (X509_STORE_add_cert (store, certificate->issuer) == 1) && sk_X509_push (chain, certificate->issuer)) {
		int status = 0;
		int reason = 0;
		ASN1_GENERALIZEDTIME *revoked = NULL;
		ASN1_GENERALIZEDTIME *this_update = NULL;
		ASN1_GENERALIZEDTIME *next = NULL;

		// the issuer is trusted by itself, also when it is not a root: it can sign with a certificate of its own
		// for its answers (RFC 6960 section 4.2.2.2)
		retval = (OCSP_basic_verify (basic, chain, store, OCSP_TRUSTOTHER | OCSP_PARTIAL_CHAIN) > 0)
			&& OCSP_resp_find_status (basic, id, &status, &reason, &revoked, &this_update, &next)
			&& (status == V_OCSP_CERTSTATUS_GOOD)
			&& OCSP_check_validity (this_update, next, CRYPTO_TLS_OCSP_SLACK_SECONDS, -1);

		int days = 0;
		int seconds = 0;
		*next_update = 0;
		if (retval && next && ASN1_TIME_diff (&days, &seconds, NULL, next)) {
			*next_update = time (NULL) + ((time_t) days * CRYPTO_TLS_SECONDS_PER_DAY) + seconds;
		}
	}

	sk_X509_free (chain);
	X509_STORE_free (store);
	OCSP_BASICRESP_free (basic);

	return retval;

}

// keeps the DER of an answer that verified
static bool crypto_tls_ocsp_keep (
	CryptoTlsContext *context, CryptoTlsCertificate *certificate, OCSP_RESPONSE *response, const time_t next_update
) {

	unsigned char *der = NULL;
	int size = i2d_OCSP_RESPONSE (response, &der);

	// the first flight of a cerver has room for an answer of this size, a larger one is not stapled
	if (size > TLS_OCSP_STAPLE_MAX_SIZE) {
		OPENSSL_free (der);

		size = 0;
	}

	if (size > 0) {
		(void) pthread_mutex_lock (&context->mutex);

		OPENSSL_free (certificate->ocsp);
		certificate->ocsp = der;
		certificate->ocsp_size = (size_t) size;
		certificate->ocsp_next_update = next_update;

		(void) pthread_mutex_unlock (&context->mutex);
	}

	return (size > 0);

}

// the deadline is the one of all the certificates of the context: one whose turn comes after it is not asked
static bool crypto_tls_ocsp_refresh_certificate (
	CryptoTlsContext *context, CryptoTlsCertificate *certificate, const time_t deadline
) {

	bool retval = false;

	const time_t timeout = deadline - time (NULL);

	char *url = (certificate->issuer && (timeout > 0)) ? crypto_tls_ocsp_url (context, certificate->leaf) : NULL;
	OCSP_REQUEST *request = url ? OCSP_REQUEST_new () : NULL;
	OCSP_CERTID *id = request ? OCSP_cert_to_id (NULL, certificate->leaf, certificate->issuer) : NULL;
	OCSP_CERTID *request_id = id ? OCSP_CERTID_dup (id) : NULL;

	if (request_id && OCSP_request_add0_id (request, request_id)) {
		OCSP_RESPONSE *response = crypto_tls_ocsp_request (url, request, timeout);

		time_t next_update = 0;
		if (response && crypto_tls_ocsp_verify (certificate, response, id, &next_update)) {
			retval = crypto_tls_ocsp_keep (context, certificate, response, next_update);
		}

		OCSP_RESPONSE_free (response);
	}

	else {
		OCSP_CERTID_free (request_id);
	}

	OCSP_CERTID_free (id);
	OCSP_REQUEST_free (request);
	free (url);

	ERR_clear_error ();

	return retval;

}

// the seconds until an answer is renewed: half of what is left of it. Called with the mutex of its context
static time_t crypto_tls_ocsp_renew_seconds (const CryptoTlsCertificate *certificate, const time_t now) {

	time_t seconds = CRYPTO_TLS_OCSP_DEFAULT_SECONDS;

	if (certificate->ocsp_next_update > now) {
		seconds = (certificate->ocsp_next_update - now) / CRYPTO_TLS_OCSP_RENEW_DIVISOR;
	}

	return (seconds < CRYPTO_TLS_OCSP_RETRY_SECONDS) ? CRYPTO_TLS_OCSP_RETRY_SECONDS : seconds;

}

// a certificate without its issuer or without a responder is never asked for: it has no answer to wait for
static bool crypto_tls_ocsp_has_responder (const CryptoTlsContext *context, const CryptoTlsCertificate *certificate) {

	char *url = certificate->issuer ? crypto_tls_ocsp_url (context, certificate->leaf) : NULL;
	const bool has_responder = (url != NULL);
	free (url);

	return has_responder;

}

// asks for the answer of a certificate whose time came. The first one that the deadline leaves out is the first one
// of the next refresh, so a responder that does not answer never takes the turn of the others
// returns the seconds until its answer is asked for again
static time_t crypto_tls_ocsp_refresh_due (
	CryptoTlsContext *context, const size_t index, const time_t now, const time_t deadline, u8 *result
) {

	CryptoTlsCertificate *certificate = &context->certificates[index];

	(void) pthread_mutex_lock (&context->mutex);
	time_t seconds = certificate->ocsp_at - now;
	(void) pthread_mutex_unlock (&context->mutex);

	if (seconds <= 0) {
		const bool in_time = time (NULL) < deadline;
		const bool refreshed = in_time && crypto_tls_ocsp_refresh_certificate (context, certificate, deadline);

		(void) pthread_mutex_lock (&context->mutex);
		seconds = refreshed ? crypto_tls_ocsp_renew_seconds (certificate, now) : CRYPTO_TLS_OCSP_RETRY_SECONDS;
		if (in_time) certificate->ocsp_at = now + seconds;
		else if (!context->ocsp_left_out) {
			context->ocsp_left_out = true;
			context->ocsp_first = index;
		}
		(void) pthread_mutex_unlock (&context->mutex);

		if (!refreshed) *result = 1;
		else if (*result == CRYPTO_TLS_OCSP_NOT_STAPLED) *result = 0;
	}

	return seconds;

}

u8 cerver_crypto_provider_tls_context_refresh_ocsp (
	CryptoTlsContext *context, time_t *next_seconds
) {

	u8 retval = CRYPTO_TLS_OCSP_NOT_STAPLED;
	*next_seconds = 0;

	if (context && context->server && context->ocsp_stapling) {
		time_t next = 0;
		const time_t now = time (NULL);

		// one deadline for all of them: a responder that does not answer holds a reload these seconds, not these
		// for each certificate
		const time_t deadline = now + TLS_OCSP_REFRESH_SECONDS;

		(void) pthread_mutex_lock (&context->mutex);
		const size_t first = context->ocsp_first;
		context->ocsp_left_out = false;
		(void) pthread_mutex_unlock (&context->mutex);

		for (size_t count = 0; count < context->n_certificates; count++) {
			const size_t index = (first + count) % context->n_certificates;

			if (crypto_tls_ocsp_has_responder (context, &context->certificates[index])) {
				const time_t seconds = crypto_tls_ocsp_refresh_due (context, index, now, deadline, &retval);

				if (!next || (seconds < next)) next = seconds;
			}
		}

		*next_seconds = next;
	}

	return retval;

}

#pragma endregion

#pragma region keys

// one at a time: contexts that load their key stores at once in a new library context can leave it unable to load a
// key, and the module of a token can miss a key that loads while its last use ends
static pthread_mutex_t crypto_tls_keys_mutex = PTHREAD_MUTEX_INITIALIZER;
static OSSL_LIB_CTX *crypto_tls_keys_library = NULL;

// the modules of the configuration file that belong to a library context. The others are of the whole process, like
// the one of SSL: to run them again changes what the threads that create an SSL_CTX are reading, also the ones of the
// application
static const char *crypto_tls_keys_modules[] = { "providers", "alg_section", "random" };

// returns the text of the configuration file of the provider, NULL without one
static BIO *crypto_tls_keys_configuration_read (void) {

	char *path = CONF_get1_default_config_file ();
	BIO *file = path ? BIO_new_file (path, CRYPTO_TLS_KEYS_FILE_MODE) : NULL;
	BIO *text = file ? BIO_new (BIO_s_mem ()) : NULL;

	char buffer[CRYPTO_TLS_FILE_CHUNK_SIZE];
	int length = 0;
	while (text && ((length = BIO_read (file, buffer, sizeof (buffer))) > 0)) (void) BIO_write (text, buffer, length);

	// the file can have the PIN of a token
	OPENSSL_cleanse (buffer, sizeof (buffer));

	BIO_free (file);
	OPENSSL_free (path);

	return text;

}

// takes the text, returns NULL when it is not valid
static CONF *crypto_tls_keys_configuration_parse (BIO *text) {

	CONF *configuration = text ? NCONF_new_ex (crypto_tls_keys_library, NULL) : NULL;

	long line = 0;
	if (configuration && (NCONF_load_bio (configuration, text, &line) <= 0)) {
		NCONF_free (configuration);
		configuration = NULL;
	}

	BIO_free (text);

	return configuration;

}

// the section of a module, only from the list of the modules: NCONF_get_string () also looks for it in the default
// section
static const char *crypto_tls_keys_module_section (const STACK_OF (CONF_VALUE) *modules, const char *name) {

	const char *section = NULL;
	for (int index = 0; !section && (index < sk_CONF_VALUE_num (modules)); index++) {
		const CONF_VALUE *module = sk_CONF_VALUE_value (modules, index);
		if (!strcmp (module->name, name)) section = module->value;
	}

	return section;

}

// adds to the text a section with only the modules of a library context
static void crypto_tls_keys_configuration_select (BIO *text) {

	char *content = NULL;
	const long size = BIO_get_mem_data (text, &content);

	CONF *configuration = crypto_tls_keys_configuration_parse (BIO_new_mem_buf (content, (int) size));
	const char *list = configuration ? NCONF_get_string (configuration, NULL, CRYPTO_TLS_CONFIGURATION_MODULES) : NULL;
	const STACK_OF (CONF_VALUE) *modules = list ? NCONF_get_section (configuration, list) : NULL;

	// the last line of the file can end with the character that joins it with the next one
	(void) BIO_printf (
		text, "\n\n[default]\n%s = %s\n[%s]\n",
		CRYPTO_TLS_KEYS_CONFIGURATION, CRYPTO_TLS_KEYS_CONFIGURATION, CRYPTO_TLS_KEYS_CONFIGURATION
	);

	const size_t n_modules = sizeof (crypto_tls_keys_modules) / sizeof (crypto_tls_keys_modules[0]);
	for (size_t index = 0; modules && (index < n_modules); index++) {
		const char *section = crypto_tls_keys_module_section (modules, crypto_tls_keys_modules[index]);
		if (section) (void) BIO_printf (text, "%s = %s\n", crypto_tls_keys_modules[index], section);
	}

	NCONF_free (configuration);

}

static void crypto_tls_keys_library_configure (void) {

	BIO *text = crypto_tls_keys_configuration_read ();
	if (text) {
		crypto_tls_keys_configuration_select (text);

		CONF *configuration = crypto_tls_keys_configuration_parse (text);
		if (configuration) {
			(void) CONF_modules_load (configuration, CRYPTO_TLS_KEYS_CONFIGURATION, CONF_MFLAGS_IGNORE_RETURN_CODES);
			NCONF_free (configuration);
		}
	}

}

// the providers of the key stores have their own library context, with the configuration file of the provider.
// The global one ends when the process exits, after the module of a token has ended, and the provider of the token
// still uses it there. This one is kept until the process ends, and it is not a leak: there is only one for all the
// contexts of TLS, and to free it, or to have one for each of them, ends the module of the token for everyone that
// uses it in the process
static void crypto_tls_keys_library_create (void) {

	// the configuration of the process is loaded only once, it has to be there before this one
	(void) OPENSSL_init_crypto (OPENSSL_INIT_LOAD_CONFIG, NULL);

	crypto_tls_keys_library = OSSL_LIB_CTX_new ();
	if (crypto_tls_keys_library) crypto_tls_keys_library_configure ();

	ERR_clear_error ();

}

// the key in a key store, by its URI (pkcs11:...)
static EVP_PKEY *crypto_tls_key_from_store (const CryptoTlsContext *context, const char *uri) {

	EVP_PKEY *key = NULL;

	(void) pthread_mutex_lock (&crypto_tls_keys_mutex);

	OSSL_STORE_CTX *store = OSSL_STORE_open_ex (
		uri, context->key_library, context->key_store_properties, NULL, NULL, NULL, NULL, NULL
	);

	while (store && !key && !OSSL_STORE_eof (store)) {
		OSSL_STORE_INFO *info = OSSL_STORE_load (store);
		if (info && (OSSL_STORE_INFO_get_type (info) == OSSL_STORE_INFO_PKEY)) key = OSSL_STORE_INFO_get1_PKEY (info);
		OSSL_STORE_INFO_free (info);

		if (!info) break;
	}

	if (store) (void) OSSL_STORE_close (store);

	(void) pthread_mutex_unlock (&crypto_tls_keys_mutex);

	return key;

}

// a key that its certificate did not take ends here
static void crypto_tls_key_release (EVP_PKEY *key) {

	(void) pthread_mutex_lock (&crypto_tls_keys_mutex);
	EVP_PKEY_free (key);
	(void) pthread_mutex_unlock (&crypto_tls_keys_mutex);

}

// the name of a key for an error, that is logged: an URI of a key store without its query, where its PIN goes
// (`pin-value`, `pin-source`: RFC 7512 section 2.4); a path is its name
static void crypto_tls_key_name (const char *key_path, char *name, const size_t name_size) {

	(void) snprintf (name, name_size, "%s", key_path);

	if (tls_settings_key_is_uri (key_path)) {
		char *query = strchr (name, CRYPTO_TLS_URI_QUERY);
		if (query) *query = '\0';
	}

}

// a key with a password can not be used: without this method the library asks for it in the terminal of the process,
// and the start or the reload of a cerver would wait for who answers
static int crypto_tls_key_password (char *buffer, int size, int writes, void *data) {

	(void) buffer;
	(void) size;
	(void) writes;
	(void) data;

	return CRYPTO_TLS_KEY_NO_PASSWORD;

}

static bool crypto_tls_use_key (
	const CryptoTlsContext *context, SSL_CTX *ctx, const char *key_path, char *error, const size_t error_size
) {

	bool retval = false;

	if (tls_settings_key_is_uri (key_path)) {
		EVP_PKEY *key = crypto_tls_key_from_store (context, key_path);
		retval = key && (SSL_CTX_use_PrivateKey (ctx, key) == 1);
		crypto_tls_key_release (key);
	}

	else {
		SSL_CTX_set_default_passwd_cb (ctx, crypto_tls_key_password);
		retval = (SSL_CTX_use_PrivateKey_file (ctx, key_path, SSL_FILETYPE_PEM) == 1);
	}

	char name[TLS_ERROR_SIZE] = { 0 };
	crypto_tls_key_name (key_path, name, sizeof (name));

	if (!retval) crypto_tls_error (error, error_size, "the key could not be loaded:", name);
	else if (SSL_CTX_check_private_key (ctx) != 1) {
		crypto_tls_error (error, error_size, "the key does not match its certificate:", name);
		retval = false;
	}

	return retval;

}

static bool crypto_tls_load_key_store (
	CryptoTlsContext *context, const TlsSettings *settings, char *error, const size_t error_size
) {

	bool retval = true;

	if (settings->key_store_name) {
		(void) pthread_mutex_lock (&crypto_tls_keys_mutex);

		if (!crypto_tls_keys_library) crypto_tls_keys_library_create ();
		context->key_library = crypto_tls_keys_library;
		if (context->key_library) {
			context->key_store = OSSL_PROVIDER_load (context->key_library, settings->key_store_name);
		}

		// one that only the application knows, in the global library context
		if (!context->key_store) {
			context->key_library = NULL;
			context->key_store = OSSL_PROVIDER_load (NULL, settings->key_store_name);
			if (context->key_store) {
				cerver_log_warning (
					"The key store %s was loaded from the global context of the provider of TLS", settings->key_store_name
				);
			}
		}

		// loading another provider stops the default from loading by itself
		context->default_provider = OSSL_PROVIDER_load (context->key_library, CRYPTO_TLS_DEFAULT_PROVIDER);

		(void) pthread_mutex_unlock (&crypto_tls_keys_mutex);

		if (settings->key_store_properties) context->key_store_properties = strdup (settings->key_store_properties);

		retval = (context->default_provider != NULL) && (context->key_store != NULL);
		if (!retval) crypto_tls_error (error, error_size, "the key store could not be loaded:", settings->key_store_name);
	}

	return retval;

}

#pragma endregion

#pragma region validation

// the dates of a certificate: an expired one or one that is not valid yet stops the start
static bool crypto_tls_validate_dates (X509 *leaf, const char *path, char *error, const size_t error_size) {

	bool retval = true;

	if (X509_cmp_current_time (X509_get0_notAfter (leaf)) <= 0) {
		(void) snprintf (error, error_size, "the certificate %s expired", path);
		retval = false;
	}

	else if (X509_cmp_current_time (X509_get0_notBefore (leaf)) > 0) {
		(void) snprintf (error, error_size, "the certificate %s is not valid yet", path);
		retval = false;
	}

	else {
		int days = 0;
		int seconds = 0;
		if (ASN1_TIME_diff (&days, &seconds, NULL, X509_get0_notAfter (leaf)) && (days < TLS_CERTIFICATE_EXPIRY_WARNING_DAYS)) {
			cerver_log_warning ("The certificate %s expires in %d days", path, days);
		}
	}

	return retval;

}

// each certificate of the chain is issued by the next one
static bool crypto_tls_validate_chain (
	SSL_CTX *ctx, X509 *leaf, X509 **issuer, const char *path, char *error, const size_t error_size
) {

	bool retval = true;

	STACK_OF (X509) *chain = NULL;
	(void) SSL_CTX_get0_chain_certs (ctx, &chain);

	X509 *subject = leaf;
	const int count = chain ? sk_X509_num (chain) : 0;
	for (int index = 0; retval && (index < count); index++) {
		X509 *next = sk_X509_value (chain, index);
		if (X509_check_issued (next, subject) != X509_V_OK) {
			(void) snprintf (error, error_size, "the chain of %s is not in order", path);
			retval = false;
		}

		if (!index) *issuer = next;
		subject = next;
	}

	return retval;

}

// a certificate that must staple (RFC 7633) without stapling leaves a warning
static void crypto_tls_check_must_staple (X509 *leaf, const bool stapling, const char *path) {

	if (!stapling && (X509_get_ext_by_NID (leaf, NID_tlsfeature, -1) >= 0)) {
		cerver_log_warning ("The certificate %s must staple but the OCSP stapling is off", path);
	}

}

static bool crypto_tls_validate_names (const CryptoTlsContext *context, char *error, const size_t error_size) {

	bool retval = true;

	for (size_t index = 0; retval && (index < context->n_certificates); index++) {
		const CryptoTlsCertificate *certificate = &context->certificates[index];

		for (size_t name = 0; retval && (name < certificate->n_names); name++) {
			for (size_t other = index + 1; retval && (other < context->n_certificates); other++) {
				const CryptoTlsCertificate *another = &context->certificates[other];

				for (size_t other_name = 0; retval && (other_name < another->n_names); other_name++) {
					if (!strcasecmp (certificate->names[name], another->names[other_name])) {
						(void) snprintf (error, error_size, "the name %s is in two certificates", certificate->names[name]);
						retval = false;
					}
				}
			}
		}
	}

	return retval;

}

#pragma endregion

#pragma region ciphers

// a cipher that does not authenticate the peer, or that sends the data in the clear, is never taken
static bool crypto_tls_cipher_is_secure (const SSL_CIPHER *cipher) {

	return (SSL_CIPHER_get_auth_nid (cipher) != NID_auth_null) && (SSL_CIPHER_get_bits (cipher, NULL) > 0);

}

// a cipher of TLS 1.2 without forward secrecy or without AEAD lowers the security
static bool crypto_tls_check_ciphers (SSL_CTX *ctx, char *error, const size_t error_size) {

	bool retval = true;

	STACK_OF (SSL_CIPHER) *ciphers = SSL_CTX_get_ciphers (ctx);
	const int count = ciphers ? sk_SSL_CIPHER_num (ciphers) : 0;

	for (int index = 0; retval && (index < count); index++) {
		const SSL_CIPHER *cipher = sk_SSL_CIPHER_value (ciphers, index);

		retval = crypto_tls_cipher_is_secure (cipher);
		if (!retval) {
			(void) snprintf (
				error, error_size, "the cipher %s has no authentication or no encryption",
				SSL_CIPHER_standard_name (cipher)
			);
		}

		else if (!crypto_tls_cipher_is_modern (cipher)) {
			cerver_log_warning ("The cipher %s lowers the security of TLS", SSL_CIPHER_standard_name (cipher));
		}
	}

	return retval;

}

// appends the OpenSSL name of a cipher of TLS 1.2 by its IANA name
static bool crypto_tls_cipher_name (
	STACK_OF (SSL_CIPHER) *all, const char *iana, char *names, const size_t names_size
) {

	bool found = false;

	const int count = sk_SSL_CIPHER_num (all);
	for (int index = 0; !found && (index < count); index++) {
		const SSL_CIPHER *cipher = sk_SSL_CIPHER_value (all, index);
		const char *standard = SSL_CIPHER_standard_name (cipher);

		if (standard && !strcmp (standard, iana)) {
			if (*names) (void) strncat (names, CRYPTO_TLS_LIST_SEPARATOR, names_size - strlen (names) - 1);
			(void) strncat (names, SSL_CIPHER_get_name (cipher), names_size - strlen (names) - 1);
			found = true;
		}
	}

	return found;

}

// the ciphers of TLS 1.2 by their IANA names, as a list of OpenSSL
static bool crypto_tls_ciphers12 (SSL_CTX *ctx, const char *iana, char *error, const size_t error_size) {

	bool retval = false;

	SSL_CTX *every = SSL_CTX_new (TLS_method ());
	char *copy = strdup (iana);
	const size_t names_size = strlen (iana) + 1;
	char *names = (char *) calloc (1, names_size);

	if (every && copy && names && (SSL_CTX_set_cipher_list (every, CRYPTO_TLS_CIPHERS_ALL) == 1)) {
		retval = true;

		char *saveptr = NULL;
		for (char *token = strtok_r (copy, CRYPTO_TLS_LIST_SEPARATOR, &saveptr); retval && token; token = strtok_r (NULL, CRYPTO_TLS_LIST_SEPARATOR, &saveptr)) {
			retval = crypto_tls_cipher_name (SSL_CTX_get_ciphers (every), token, names, names_size);
			if (!retval) (void) snprintf (error, error_size, "the cipher %s is not known", token);
		}

		if (retval && (SSL_CTX_set_cipher_list (ctx, names) != 1)) {
			crypto_tls_error (error, error_size, "the ciphers of TLS 1.2 were not accepted:", iana);
			retval = false;
		}
	}

	free (names);
	free (copy);
	SSL_CTX_free (every);

	return retval;

}

static bool crypto_tls_set_ciphers (
	SSL_CTX *ctx, const TlsSettings *settings, char *error, const size_t error_size
) {

	bool retval = settings->ciphers12 ?
		crypto_tls_ciphers12 (ctx, settings->ciphers12, error, error_size) :
		(SSL_CTX_set_cipher_list (ctx, CRYPTO_TLS_CIPHERS12_DEFAULT) == 1);

	if (retval) {
		retval = (SSL_CTX_set_ciphersuites (ctx, settings->ciphers13 ? settings->ciphers13 : CRYPTO_TLS_CIPHERS13_DEFAULT) == 1);
		if (!retval) crypto_tls_error (error, error_size, "the ciphers of TLS 1.3 were not accepted:", settings->ciphers13);
	}

	if (retval && (settings->ciphers12 || settings->ciphers13)) retval = crypto_tls_check_ciphers (ctx, error, error_size);

	if (retval) {
		if (settings->groups) {
			retval = (SSL_CTX_set1_groups_list (ctx, settings->groups) == 1);
			if (!retval) crypto_tls_error (error, error_size, "the groups were not accepted:", settings->groups);
		}

		// a provider without ML-KEM keeps the classic groups
		else if (SSL_CTX_set1_groups_list (ctx, CRYPTO_TLS_GROUPS_DEFAULT) != 1) {
			ERR_clear_error ();
			retval = (SSL_CTX_set1_groups_list (ctx, CRYPTO_TLS_GROUPS_CLASSIC) == 1);
		}
	}

	return retval;

}

#pragma endregion

#pragma region context

static int crypto_tls_min_version (const TlsVersion version) {

	return (version == TLS_VERSION_1_3) ? TLS1_3_VERSION : TLS1_2_VERSION;

}

// what every SSL_CTX of cerver has: RFC 9325 and RFC 8996
static bool crypto_tls_ctx_common (
	SSL_CTX *ctx, const TlsSettings *settings, char *error, const size_t error_size
) {

	(void) SSL_CTX_set_min_proto_version (ctx, crypto_tls_min_version (settings->min_version));

	uint64_t options = SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION;
	(void) SSL_CTX_set_options (ctx, options);

	(void) SSL_CTX_set_mode (ctx, SSL_MODE_RELEASE_BUFFERS);

	// a read ends after a message of the handshake instead of going on by itself (the default of the library, that
	// is only turned off by clearing it): who reads decides how many of them it takes in a row
	(void) SSL_CTX_clear_mode (ctx, SSL_MODE_AUTO_RETRY);

	return crypto_tls_set_ciphers (ctx, settings, error, error_size);

}

// reads a whole file to memory, once: what is made from it is made from the same bytes, also when the file changes
// while it is used. Returns false when it can not be read or is larger than what a file of TLS can be
static bool crypto_tls_file_read (const char *path, unsigned char **bytes, size_t *size) {

	bool retval = false;

	*bytes = NULL;
	*size = 0;

	size_t room = CRYPTO_TLS_FILE_CHUNK_SIZE;
	unsigned char *content = (unsigned char *) malloc (room);

	FILE *file = content ? fopen (path, CRYPTO_TLS_KEYS_FILE_MODE) : NULL;
	if (file) {
		size_t length = 0;
		size_t read = 0;

		retval = true;
		while (
			retval && !feof (file) && !ferror (file)
			&& ((read = fread (content + length, 1, room - length, file)) > 0)
		) {
			length += read;

			if (length == room) {
				room *= CRYPTO_TLS_FILE_GROWTH;
				unsigned char *larger = (room <= CRYPTO_TLS_FILE_MAX_SIZE) ? (unsigned char *) realloc (content, room) : NULL;
				if (larger) content = larger;
				else retval = false;
			}
		}

		if (ferror (file)) retval = false;

		(void) fclose (file);

		*size = length;
	}

	if (retval) *bytes = content;
	else free (content);

	return retval;

}

// the file of the authorities of a context, read once for all that is made from it
static bool crypto_tls_authorities_read (CryptoTlsContext *context, const TlsSettings *settings) {

	if (!settings->ca_file) return true;

	const bool retval = crypto_tls_file_read (settings->ca_file, &context->authorities, &context->authorities_size);

	// who has one there expects that it revokes
	if (retval && memmem (
		context->authorities, context->authorities_size, CRYPTO_TLS_CRL_MARK, sizeof (CRYPTO_TLS_CRL_MARK) - 1
	)) {
		cerver_log_warning (
			"The certificates revocation lists (CRL) of a file of authorities are not used, no certificate is rejected because of them: %s",
			settings->ca_file
		);
	}

	return retval;

}

static void crypto_tls_authorities_end (CryptoTlsContext *context) {

	free (context->authorities);
	context->authorities = NULL;
	context->authorities_size = 0;

}

// one of the authorities of the file: trusted, and for a cerver one of the names that it asks its clients for
static bool crypto_tls_ctx_trust_authority (SSL_CTX *ctx, const X509_INFO *authority, const bool server) {

	bool retval = true;

	X509_STORE *store = SSL_CTX_get_cert_store (ctx);

	if (authority->x509) {
		retval = (X509_STORE_add_cert (store, authority->x509) == 1)
			&& (!server || (SSL_CTX_add_client_CA (ctx, authority->x509) == 1));
	}

	if (retval && authority->crl) retval = (X509_STORE_add_crl (store, authority->crl) == 1);

	return retval;

}

// the authorities of the file of a context, from the bytes that were read: at least one certificate
static bool crypto_tls_ctx_trust_file (const CryptoTlsContext *context, SSL_CTX *ctx, const bool server) {

	bool retval = false;

	BIO *bytes = BIO_new_mem_buf (context->authorities, (int) context->authorities_size);
	STACK_OF (X509_INFO) *authorities = bytes ? PEM_X509_INFO_read_bio (bytes, NULL, NULL, NULL) : NULL;

	if (authorities) {
		size_t certificates = 0;

		retval = true;
		for (int index = 0; retval && (index < sk_X509_INFO_num (authorities)); index++) {
			const X509_INFO *authority = sk_X509_INFO_value (authorities, index);
			if (authority->x509) certificates += 1;

			retval = crypto_tls_ctx_trust_authority (ctx, authority, server);
		}

		if (!certificates) retval = false;

		sk_X509_INFO_pop_free (authorities, X509_INFO_free);
	}

	BIO_free (bytes);

	return retval;

}

static bool crypto_tls_ctx_trust (
	const CryptoTlsContext *context, SSL_CTX *ctx, const TlsSettings *settings, const bool server
) {

	bool retval = true;

	if (settings->ca_file || settings->ca_path) {
		if (settings->ca_file) retval = crypto_tls_ctx_trust_file (context, ctx, server);

		if (retval && settings->ca_path) {
			retval = (SSL_CTX_load_verify_locations (ctx, NULL, settings->ca_path) == 1);
		}
	}

	// a client without its own authorities trusts the store of the system
	else if (!server) {
		retval = (SSL_CTX_set_default_verify_paths (ctx) == 1);
	}

	return retval;

}

static int crypto_tls_verify_mode (const TlsClientVerify verify) {

	int mode = SSL_VERIFY_NONE;

	if (verify == TLS_CLIENT_VERIFY_OPTIONAL) mode = SSL_VERIFY_PEER;
	else if (verify == TLS_CLIENT_VERIFY_REQUIRED) mode = SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT;

	return mode;

}

// the macros of OpenSSL for these two callbacks cast them to void (*) (void), that the callback ctrl takes
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-strict"

static void crypto_tls_ctx_set_server_name_callback (SSL_CTX *ctx, CryptoTlsContext *context) {

	(void) SSL_CTX_set_tlsext_servername_callback (ctx, crypto_tls_server_name_callback);
	(void) SSL_CTX_set_tlsext_servername_arg (ctx, context);

}

static void crypto_tls_ctx_set_status_callback (SSL_CTX *ctx, CryptoTlsCertificate *certificate) {

	(void) SSL_CTX_set_tlsext_status_cb (ctx, crypto_tls_ocsp_status_callback);
	(void) SSL_CTX_set_tlsext_status_arg (ctx, certificate);

}

#pragma clang diagnostic pop

// adds the content of a file to a digest
static bool crypto_tls_digest_file (EVP_MD_CTX *digest, const char *path) {

	bool retval = false;

	FILE *file = fopen (path, CRYPTO_TLS_KEYS_FILE_MODE);
	if (file) {
		unsigned char chunk[CRYPTO_TLS_FILE_CHUNK_SIZE];
		size_t read = 0;

		retval = true;
		while (
			retval && !feof (file) && !ferror (file)
			&& ((read = fread (chunk, 1, sizeof (chunk), file)) > 0)
		) {
			retval = (EVP_DigestUpdate (digest, chunk, read) == 1);
		}

		if (ferror (file)) retval = false;

		(void) fclose (file);
	}

	return retval;

}

// adds the content of a file of a folder to a digest, and its size after it: without the size, the name and the
// content of the next file could be taken as more content of this one
static bool crypto_tls_digest_folder_content (EVP_MD_CTX *digest, const char *path, const struct stat *information) {

	// in the order of the network: the same in every machine
	unsigned char size[CRYPTO_TLS_FILE_SIZE_BYTES];
	u64 left = (u64) information->st_size;
	for (size_t index = sizeof (size); index > 0; index--) {
		size[index - 1] = (unsigned char) (left & CRYPTO_TLS_BYTE_MASK);
		left >>= CRYPTO_TLS_BYTE_BITS;
	}

	return crypto_tls_digest_file (digest, path) && (EVP_DigestUpdate (digest, size, sizeof (size)) == 1);

}

// adds a file of a folder to a digest: its name and, when it is a regular file that can be read, its content.
// A file that can not be read counts by its name: the provider would not take an authority from it either
static bool crypto_tls_digest_folder_file (EVP_MD_CTX *digest, const char *folder, const char *name) {

	char path[PATH_MAX];
	struct stat information;

	bool retval = (snprintf (path, sizeof (path), "%s/%s", folder, name) < (int) sizeof (path))
		&& (EVP_DigestUpdate (digest, name, strlen (name) + 1) == 1);

	if (retval && !stat (path, &information) && S_ISREG (information.st_mode) && !access (path, R_OK)) {
		retval = crypto_tls_digest_folder_content (digest, path, &information);
	}

	return retval;

}

static int crypto_tls_folder_takes (const struct dirent *entry) {

	return strcmp (entry->d_name, ".") && strcmp (entry->d_name, "..");

}

// the order of the files of a folder is the one of the bytes of their names: the same in every process, whatever
// its locale is
static int crypto_tls_folder_compare (const struct dirent **first, const struct dirent **second) {

	return strcmp ((*first)->d_name, (*second)->d_name);

}

// adds the files of a folder to a digest, in the order of their names: an authority that is added to the folder,
// removed from it or changed gives another digest
static bool crypto_tls_digest_folder (EVP_MD_CTX *digest, const char *folder) {

	struct dirent **entries = NULL;
	const int count = scandir (folder, &entries, crypto_tls_folder_takes, crypto_tls_folder_compare);

	bool retval = (count >= 0);

	for (int index = 0; index < count; index++) {
		if (retval) retval = crypto_tls_digest_folder_file (digest, folder, entries[index]->d_name);

		free (entries[index]);
	}

	free (entries);

	return retval;

}

// a listener with its own TLS has its own name: its sessions are never resumed in another listener, also when they
// share the keys of their tickets
static const char *crypto_tls_session_context_name (const TlsSettings *settings) {

	return settings->session_context[0] ? settings->session_context : CRYPTO_TLS_SESSION_ID_CONTEXT;

}

// the digest of what a cerver asks of the certificates of its clients: its name of the sessions, how it verifies
// them, and its authorities: the content of their file and of the files of their folder, as they are when the
// context is made. The bytes of the file are the ones that the context read for its store of authorities: the
// sessions are never the ones of a file that the store does not have
static bool crypto_tls_verify_digest (
	const CryptoTlsContext *context, const TlsSettings *settings, unsigned char *digest, unsigned int *size
) {

	const unsigned char mode = (unsigned char) settings->client_verify;

	const char *name = crypto_tls_session_context_name (settings);

	EVP_MD_CTX *hash = EVP_MD_CTX_new ();

	const bool retval = hash
		&& (EVP_DigestInit_ex (hash, EVP_sha256 (), NULL) == 1)
		&& (EVP_DigestUpdate (hash, name, strlen (name) + 1) == 1)
		&& (EVP_DigestUpdate (hash, &mode, sizeof (mode)) == 1)
		&& (!settings->ca_path || crypto_tls_digest_folder (hash, settings->ca_path))
		&& (!settings->ca_file || (EVP_DigestUpdate (hash, context->authorities, context->authorities_size) == 1))
		&& (EVP_DigestFinal_ex (hash, digest, size) == 1);

	EVP_MD_CTX_free (hash);

	return retval;

}

// the context of the session ids of an SSL_CTX of a cerver: a session is only resumed where it has the same one.
// A cerver that verifies the certificates of its clients has its own, so the session of a ticket of a cerver that
// asks for less, or that trusts other authorities, is never resumed in it, also when they share the keys of their
// tickets; and it changes with its authorities
static bool crypto_tls_ctx_session_context (CryptoTlsContext *context, SSL_CTX *ctx, const TlsSettings *settings) {

	bool retval = true;

	if (settings->client_verify == TLS_CLIENT_VERIFY_NONE) {
		const char *name = crypto_tls_session_context_name (settings);

		context->session_context_size = (unsigned int) strlen (name);
		(void) memcpy (context->session_context, name, context->session_context_size);
	}

	else {
		retval = crypto_tls_verify_digest (
			context, settings, context->session_context, &context->session_context_size
		);
	}

	return retval
		&& (SSL_CTX_set_session_id_context (ctx, context->session_context, context->session_context_size) == 1);

}

// the digest of the context of the sessions of a cerver and of the name that a client asks for, as it came: the
// bytes are not read here, the provider validates them later. The label, the size of the context and whether there
// is a name keep a client from choosing bytes that are the digest of another context
static bool crypto_tls_server_name_digest (
	const CryptoTlsContext *context, const unsigned char *extension, const size_t extension_size,
	unsigned char *digest, unsigned int *size
) {

	const unsigned char context_size = (unsigned char) context->session_context_size;
	const unsigned char named = extension ? 1 : 0;

	EVP_MD_CTX *hash = EVP_MD_CTX_new ();

	const bool retval = hash
		&& (EVP_DigestInit_ex (hash, EVP_sha256 (), NULL) == 1)
		&& (EVP_DigestUpdate (hash, CRYPTO_TLS_SESSION_LABEL, sizeof (CRYPTO_TLS_SESSION_LABEL)) == 1)
		&& (EVP_DigestUpdate (hash, &context_size, sizeof (context_size)) == 1)
		&& (EVP_DigestUpdate (hash, context->session_context, context->session_context_size) == 1)
		&& (EVP_DigestUpdate (hash, &named, sizeof (named)) == 1)
		&& (!extension || (EVP_DigestUpdate (hash, extension, extension_size) == 1))
		&& (EVP_DigestFinal_ex (hash, digest, size) == 1);

	EVP_MD_CTX_free (hash);

	return retval;

}

// a session is only resumed by a client that asks for the same name (RFC 6066 section 3): the provider does not
// check it in TLS 1.2, and the resumed session would have the name and the certificate of the first one.
// It runs before the session is looked for, and again with the second hello of a client that is asked for one
static int crypto_tls_client_hello_callback (SSL *ssl, int *alert, void *argument) {

	const CryptoTlsContext *context = (const CryptoTlsContext *) argument;

	const unsigned char *extension = NULL;
	size_t extension_size = 0;

	// a client without a name has its own context too
	if (SSL_client_hello_get0_ext (ssl, TLSEXT_TYPE_server_name, &extension, &extension_size) != 1) extension = NULL;

	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int size = 0;

	const bool done = crypto_tls_server_name_digest (context, extension, extension_size, digest, &size)
		&& (SSL_set_session_id_context (ssl, digest, size) == 1);

	if (!done) *alert = SSL_AD_INTERNAL_ERROR;

	return done ? SSL_CLIENT_HELLO_SUCCESS : SSL_CLIENT_HELLO_ERROR;

}

// the sessions, the tickets, the early data and the callbacks of an SSL_CTX of a cerver
// returns false when the context of its sessions could not be made
static bool crypto_tls_ctx_server_sessions (CryptoTlsContext *context, SSL_CTX *ctx, const TlsSettings *settings) {

	const bool retval = crypto_tls_ctx_session_context (context, ctx, settings);

	(void) SSL_CTX_set_session_cache_mode (ctx, SSL_SESS_CACHE_SERVER);
	(void) SSL_CTX_sess_set_cache_size (ctx, TLS_SESSION_CACHE_SIZE);

	if (settings->tickets) (void) SSL_CTX_set_tlsext_ticket_key_evp_cb (ctx, crypto_tls_ticket_callback);
	else (void) SSL_CTX_set_options (ctx, SSL_OP_NO_TICKET);

	(void) SSL_CTX_set_max_early_data (ctx, settings->early_data);

	// a cerver that takes no early data still gets it from a client with a ticket that allowed it (of another
	// cerver with the same keys, or of before a reload): it is skipped up to the default of the provider, and the
	// handshake goes on (RFC 8446 section 4.2.10). A limit of zero would fail that handshake
	if (settings->early_data) (void) SSL_CTX_set_recv_max_early_data (ctx, settings->early_data);

	SSL_CTX_set_client_hello_cb (ctx, crypto_tls_client_hello_callback, context);
	crypto_tls_ctx_set_server_name_callback (ctx, context);

	if (context->alpn_size) SSL_CTX_set_alpn_select_cb (ctx, crypto_tls_alpn_select_callback, context);

	SSL_CTX_set_verify (ctx, crypto_tls_verify_mode (settings->client_verify), NULL);

	return retval;

}

static bool crypto_tls_verifies_without_authorities (const TlsSettings *settings) {

	return (settings->client_verify != TLS_CLIENT_VERIFY_NONE) && !settings->ca_file && !settings->ca_path;

}

// the bytes of a certificate in the wire, 0 for one that can not be encoded
static size_t crypto_tls_flight_certificate_size (const X509 *certificate) {

	const int size = i2d_X509 (certificate, NULL);

	return (size > 0) ? (size_t) size : 0;

}

// the names of the authorities that a cerver that verifies its clients sends to them, each one with its size
static size_t crypto_tls_flight_authorities_size (SSL_CTX *ctx) {

	size_t size = 0;

	const STACK_OF (X509_NAME) *names = SSL_CTX_get_client_CA_list (ctx);
	const int count = names ? sk_X509_NAME_num (names) : 0;

	for (int index = 0; index < count; index++) {
		const int name = i2d_X509_NAME (sk_X509_NAME_value (names, index), NULL);

		if (name > 0) size += (size_t) name + CRYPTO_TLS_FLIGHT_NAME_HEADER;
	}

	return size;

}

// what the first flight of a cerver with a certificate can take, at most: a handshake sends one certificate,
// with its chain, the signature of its key, the answer of OCSP that it staples and the names of the authorities
// of its clients; the rest of the flight is the margin
static size_t crypto_tls_certificate_flight_size (
	const CryptoTlsContext *context, const CryptoTlsCertificate *certificate
) {

	size_t size = CRYPTO_TLS_FLIGHT_MARGIN + crypto_tls_flight_certificate_size (certificate->leaf);

	STACK_OF (X509) *chain = NULL;
	(void) SSL_CTX_get0_chain_certs (certificate->ctx, &chain);

	const int count = chain ? sk_X509_num (chain) : 0;
	for (int index = 0; index < count; index++) {
		size += crypto_tls_flight_certificate_size (sk_X509_value (chain, index));
	}

	EVP_PKEY *key = SSL_CTX_get0_privatekey (certificate->ctx);
	const int signature = key ? EVP_PKEY_get_size (key) : 0;
	if (signature > 0) size += (size_t) signature;

	if (context->ocsp_stapling) size += TLS_OCSP_STAPLE_MAX_SIZE;

	return size + crypto_tls_flight_authorities_size (certificate->ctx);

}

static bool crypto_tls_certificate_create (
	CryptoTlsContext *context, CryptoTlsCertificate *certificate,
	const TlsSettings *settings, const TlsCertificatePaths *paths,
	char *error, const size_t error_size
) {

	certificate->context = context;
	certificate->ctx = SSL_CTX_new (TLS_server_method ());

	bool retval = (certificate->ctx != NULL) && crypto_tls_ctx_common (certificate->ctx, settings, error, error_size);

	if (retval && (SSL_CTX_use_certificate_chain_file (certificate->ctx, paths->chain) != 1)) {
		crypto_tls_error (error, error_size, "the certificate could not be loaded:", paths->chain);
		retval = false;
	}

	if (retval) {
		certificate->leaf = SSL_CTX_get0_certificate (certificate->ctx);
		retval = crypto_tls_use_key (context, certificate->ctx, paths->key, error, error_size)
			&& crypto_tls_validate_dates (certificate->leaf, paths->chain, error, error_size)
			&& crypto_tls_validate_chain (certificate->ctx, certificate->leaf, &certificate->issuer, paths->chain, error, error_size)
			&& crypto_tls_certificate_names (certificate);
	}

	// a cerver that asks for the certificates of its clients verifies them with its own authorities: without
	// them none would verify, and the ones of the system are never trusted for the clients
	if (retval && crypto_tls_verifies_without_authorities (settings)) {
		crypto_tls_error (error, error_size, "the authorities of the certificates of the clients are missing", NULL);
		retval = false;
	}

	if (retval && !crypto_tls_ctx_trust (context, certificate->ctx, settings, true)) {
		crypto_tls_error (error, error_size, "the authorities could not be loaded:", settings->ca_file);
		retval = false;
	}

	if (retval && !crypto_tls_ctx_server_sessions (context, certificate->ctx, settings)) {
		crypto_tls_error (error, error_size, "the context of the sessions could not be made:", settings->ca_file);
		retval = false;
	}

	if (retval) {
		const size_t flight = crypto_tls_certificate_flight_size (context, certificate);
		if (flight > TLS_FLIGHT_MAX_SIZE) {
			(void) snprintf (
				error, error_size,
				"the certificate %s needs %zu bytes in a handshake, a connection sends %zu at most",
				paths->chain, flight, (size_t) TLS_FLIGHT_MAX_SIZE
			);

			retval = false;
		}
	}

	if (retval) {
		crypto_tls_check_must_staple (certificate->leaf, settings->ocsp_stapling, paths->chain);

		if (settings->ocsp_stapling) crypto_tls_ctx_set_status_callback (certificate->ctx, certificate);
	}

	return retval;

}

// the sessions of a client: kept by their destination when a ticket arrives
static int crypto_tls_client_new_session (SSL *ssl, SSL_SESSION *ssl_session) {

	int retval = 0;

	CryptoTlsSession *session = (CryptoTlsSession *) SSL_get_app_data (ssl);
	if (session && session->destination[0]) {
		CryptoTlsContext *context = session->context;

		(void) pthread_mutex_lock (&context->mutex);

		// the entry of the destination, or the one used the longest time ago
		CryptoTlsCachedSession *entry = &context->cache[0];
		for (size_t index = 0; index < CRYPTO_TLS_CLIENT_CACHE_SIZE; index++) {
			CryptoTlsCachedSession *candidate = &context->cache[index];
			if (!strcmp (candidate->destination, session->destination)) { entry = candidate; break; }
			if (candidate->used < entry->used) entry = candidate;
		}

		SSL_SESSION_free (entry->session);
		entry->session = ssl_session;
		entry->used = ++context->cache_clock;
		(void) snprintf (entry->destination, sizeof (entry->destination), "%s", session->destination);

		(void) pthread_mutex_unlock (&context->mutex);

		// the cache keeps the reference
		retval = 1;
	}

	return retval;

}

static bool crypto_tls_client_create (
	CryptoTlsContext *context, const TlsSettings *settings, char *error, const size_t error_size
) {

	context->client_ctx = SSL_CTX_new (TLS_client_method ());
	SSL_CTX *ctx = context->client_ctx;

	bool retval = (ctx != NULL) && crypto_tls_ctx_common (ctx, settings, error, error_size);

	if (retval && !crypto_tls_ctx_trust (context, ctx, settings, false)) {
		crypto_tls_error (error, error_size, "the authorities could not be loaded:", settings->ca_file);
		retval = false;
	}

	if (retval && settings->client_certificate.chain) {
		retval = (SSL_CTX_use_certificate_chain_file (ctx, settings->client_certificate.chain) == 1);
		if (!retval) crypto_tls_error (error, error_size, "the certificate could not be loaded:", settings->client_certificate.chain);
		else retval = crypto_tls_use_key (context, ctx, settings->client_certificate.key, error, error_size);
	}

	if (retval) {
		SSL_CTX_set_verify (ctx, SSL_VERIFY_PEER, NULL);

		(void) SSL_CTX_set_session_cache_mode (ctx, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
		SSL_CTX_sess_set_new_cb (ctx, crypto_tls_client_new_session);

		if (context->alpn_size && SSL_CTX_set_alpn_protos (ctx, context->alpn, context->alpn_size)) {
			(void) snprintf (error, error_size, "the protocols of ALPN were not accepted");
			retval = false;
		}
	}

	return retval;

}

static bool crypto_tls_context_alpn (
	CryptoTlsContext *context, const TlsSettings *settings, const bool web, char *error, const size_t error_size
) {

	bool retval = true;

	const char *protocols = settings->alpn ? settings->alpn : (web ? CRYPTO_TLS_WEB_ALPN : NULL);
	if (protocols) {
		const size_t size = tls_settings_alpn_wire (protocols, context->alpn, sizeof (context->alpn));
		context->alpn_size = (unsigned int) size;

		if (!size) {
			(void) snprintf (error, error_size, "the protocols of ALPN %s are not valid", protocols);
			retval = false;
		}
	}

	return retval;

}

static bool crypto_tls_server_create (
	CryptoTlsContext *context, const TlsSettings *settings, char *error, const size_t error_size
) {

	bool retval = (settings->n_certificates > 0);
	if (!retval) (void) snprintf (error, error_size, "a cerver with TLS needs a certificate");

	if (retval) {
		context->certificates = (CryptoTlsCertificate *) calloc (settings->n_certificates, sizeof (CryptoTlsCertificate));
		retval = (context->certificates != NULL);
	}

	for (size_t index = 0; retval && (index < settings->n_certificates); index++) {
		retval = crypto_tls_certificate_create (
			context, &context->certificates[index], settings, &settings->certificates[index], error, error_size
		);

		context->n_certificates = index + 1;
	}

	if (retval) retval = crypto_tls_validate_names (context, error, error_size);

	if (retval && settings->ticket_keys_file) {
		context->shared_ticket_keys = true;
		retval = crypto_tls_ticket_keys_read (context, settings->ticket_keys_file, error, error_size);
	}

	else if (retval && settings->tickets) {
		crypto_tls_ticket_keys_rotate_locked (context, time (NULL));
	}

	return retval;

}

CryptoTlsContext *cerver_crypto_provider_tls_context_create (
	const TlsSettings *settings, const bool server, const bool web,
	char *error, const size_t error_size
) {

	CryptoTlsContext *context = (CryptoTlsContext *) calloc (1, sizeof (CryptoTlsContext));
	if (context) {
		context->references = 1;
		context->server = server;
		context->verify = settings->client_verify;
		context->early_data = settings->early_data;
		context->tickets = settings->tickets;
		context->ocsp_stapling = settings->ocsp_stapling;
		if (settings->ocsp_responder) context->ocsp_responder = strdup (settings->ocsp_responder);

		(void) pthread_mutex_init (&context->mutex, NULL);

		ERR_clear_error ();

		bool created = (crypto_tls_bio_get_method () != NULL)
			&& crypto_tls_load_key_store (context, settings, error, error_size)
			&& crypto_tls_context_alpn (context, settings, web, error, error_size);

		if (created && !crypto_tls_authorities_read (context, settings)) {
			crypto_tls_error (error, error_size, "the authorities could not be loaded:", settings->ca_file);
			created = false;
		}

		if (created) {
			created = server ?
				crypto_tls_server_create (context, settings, error, error_size) :
				crypto_tls_client_create (context, settings, error, error_size);
		}

		crypto_tls_authorities_end (context);

		if (!created) {
			cerver_crypto_provider_tls_context_release (context);
			context = NULL;
		}
	}

	else {
		(void) snprintf (error, error_size, "no memory for the context of TLS");
	}

	return context;

}

CryptoTlsContext *cerver_crypto_provider_tls_context_reference (CryptoTlsContext *context) {

	if (context) (void) __atomic_add_fetch (&context->references, 1, __ATOMIC_ACQ_REL);

	return context;

}

static void crypto_tls_certificate_end (CryptoTlsCertificate *certificate) {

	for (size_t index = 0; index < certificate->n_names; index++) free (certificate->names[index]);
	free (certificate->names);

	OPENSSL_free (certificate->ocsp);

	SSL_CTX_free (certificate->ctx);

}

// what has the keys of a context ends: its certificates and its key store
static void crypto_tls_context_keys_end (CryptoTlsContext *context) {

	for (size_t index = 0; index < context->n_certificates; index++) {
		crypto_tls_certificate_end (&context->certificates[index]);
	}

	SSL_CTX_free (context->client_ctx);

	if (context->key_store) (void) OSSL_PROVIDER_unload (context->key_store);
	if (context->default_provider) (void) OSSL_PROVIDER_unload (context->default_provider);

}

void cerver_crypto_provider_tls_context_release (CryptoTlsContext *context) {

	if (context && !__atomic_sub_fetch (&context->references, 1, __ATOMIC_ACQ_REL)) {
		// the keys of a key store end one at a time, as they are loaded
		const bool stored = (context->key_store || context->default_provider);
		if (stored) (void) pthread_mutex_lock (&crypto_tls_keys_mutex);

		crypto_tls_context_keys_end (context);

		if (stored) (void) pthread_mutex_unlock (&crypto_tls_keys_mutex);

		free (context->certificates);

		for (size_t index = 0; index < CRYPTO_TLS_CLIENT_CACHE_SIZE; index++) {
			SSL_SESSION_free (context->cache[index].session);
		}

		OPENSSL_cleanse (context->ticket_keys, sizeof (context->ticket_keys));

		free (context->key_store_properties);
		free (context->ocsp_responder);

		(void) pthread_mutex_destroy (&context->mutex);

		free (context);
	}

}

i64 cerver_crypto_provider_tls_context_expiry_seconds (const CryptoTlsContext *context) {

	i64 expiry = 0;

	for (size_t index = 0; context && (index < context->n_certificates); index++) {
		int days = 0;
		int seconds = 0;

		if (ASN1_TIME_diff (&days, &seconds, NULL, X509_get0_notAfter (context->certificates[index].leaf))) {
			const i64 left = ((i64) days * CRYPTO_TLS_SECONDS_PER_DAY) + seconds;
			if (!index || (left < expiry)) expiry = left;
		}
	}

	return expiry;

}

#pragma endregion

#pragma region session

static bool crypto_tls_is_address (const char *name) {

	u8 address[CRYPTO_TLS_IPV6_SIZE];

	return (inet_pton (AF_INET, name, address) == 1) || (inet_pton (AF_INET6, name, address) == 1);

}

// a session is resumed without the certificate of its server: not after the one that it was verified with ended
static bool crypto_tls_session_is_valid (SSL_SESSION *ssl_session) {

	const X509 *leaf = SSL_SESSION_get0_peer (ssl_session);

	return leaf && (X509_cmp_current_time (X509_get0_notAfter (leaf)) > 0);

}

// a client asks for the name with SNI and verifies it in the certificate (RFC 9525), an address by its IP
static bool crypto_tls_session_client (CryptoTlsSession *session, const char *server_name, const char *destination) {

	bool retval = true;

	if (server_name && crypto_tls_is_address (server_name)) {
		retval = (X509_VERIFY_PARAM_set1_ip_asc (SSL_get0_param (session->ssl), server_name) == 1);
	}

	// the name is only looked for in the alternative names: a certificate without them is never matched by the
	// common name of its subject (RFC 9525 section 6.3)
	else if (server_name) {
		SSL_set_hostflags (session->ssl, X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);

		retval = (SSL_set_tlsext_host_name (session->ssl, server_name) == 1) && (SSL_set1_host (session->ssl, server_name) == 1);
	}

	if (retval && destination) {
		(void) snprintf (session->destination, sizeof (session->destination), "%s", destination);

		CryptoTlsContext *context = session->context;
		(void) pthread_mutex_lock (&context->mutex);

		for (size_t index = 0; index < CRYPTO_TLS_CLIENT_CACHE_SIZE; index++) {
			CryptoTlsCachedSession *entry = &context->cache[index];
			if (
				entry->session && !strcmp (entry->destination, destination)
				&& crypto_tls_session_is_valid (entry->session)
			) {
				(void) SSL_set_session (session->ssl, entry->session);
				entry->used = ++context->cache_clock;
			}
		}

		(void) pthread_mutex_unlock (&context->mutex);
	}

	SSL_set_connect_state (session->ssl);

	return retval;

}

// a message of the session of a cerver: the ones of the handshake that its client sends after it ended are counted,
// also when one read takes more than one
static void crypto_tls_message_callback (
	int written, int version, int type, const void *bytes, size_t length, SSL *ssl, void *argument
) {

	(void) version;
	(void) bytes;
	(void) length;
	(void) ssl;

	TlsConnection *connection = ((CryptoTlsSession *) argument)->connection;

	if (!written && (type == SSL3_RT_HANDSHAKE) && connection->established) connection->control_messages += 1;

}

CryptoTlsSession *cerver_crypto_provider_tls_session_create (
	CryptoTlsContext *context, TlsConnection *connection,
	const char *server_name, const char *destination
) {

	CryptoTlsSession *session = (CryptoTlsSession *) calloc (1, sizeof (CryptoTlsSession));
	if (session) {
		session->context = cerver_crypto_provider_tls_context_reference (context);
		session->connection = connection;

		SSL_CTX *ctx = context->server ? context->certificates[0].ctx : context->client_ctx;
		session->ssl = SSL_new (ctx);
		session->bio = session->ssl ? BIO_new (crypto_tls_bio_get_method ()) : NULL;

		bool created = (session->bio != NULL);
		if (created) {
			BIO_set_data (session->bio, session);
			SSL_set_bio (session->ssl, session->bio, session->bio);

			// the callbacks of the session take it from here: without it there is no session
			created = (SSL_set_app_data (session->ssl, session) == 1);

			if (created && context->server) {
				SSL_set_accept_state (session->ssl);

				SSL_set_msg_callback (session->ssl, crypto_tls_message_callback);
				(void) SSL_set_msg_callback_arg (session->ssl, session);
			}

			else if (created) created = crypto_tls_session_client (session, server_name, destination);
		}

		if (!created) {
			if (!session->ssl) BIO_free (session->bio);
			cerver_crypto_provider_tls_session_delete (session);
			session = NULL;
		}
	}

	return session;

}

void cerver_crypto_provider_tls_session_protocol_set (CryptoTlsSession *session, const char *protocol) {

	session->protocol = protocol;

}

void cerver_crypto_provider_tls_session_delete (CryptoTlsSession *session) {

	if (session) {
		// the SSL owns its BIO
		SSL_free (session->ssl);

		cerver_crypto_provider_tls_context_release (session->context);

		free (session);
	}

}

// the SSL of a session, for the part of the provider that speaks QUIC (quic/openssl.c)
void *cerver_crypto_provider_tls_session_handle (const CryptoTlsSession *session) {

	return session->ssl;

}

CryptoTlsResult cerver_crypto_provider_tls_session_handshake (
	CryptoTlsSession *session, TlsFailure *failure
) {

	ERR_clear_error ();

	CryptoTlsResult result = CRYPTO_TLS_RESULT_DONE;

	const int value = SSL_do_handshake (session->ssl);
	if (value != 1) {
		const int ssl_error = SSL_get_error (session->ssl, value);
		result = crypto_tls_result (ssl_error);

		if (result != CRYPTO_TLS_RESULT_WANT_READ) *failure = crypto_tls_failure (ssl_error);
	}

	return result;

}

CryptoTlsResult cerver_crypto_provider_tls_session_read_early (
	CryptoTlsSession *session, void *buffer, const size_t size, size_t *read
) {

	CryptoTlsResult result = CRYPTO_TLS_RESULT_DONE;
	*read = 0;

	if (session->context->early_data) {
		ERR_clear_error ();

		const int value = SSL_read_early_data (session->ssl, buffer, size, read);
		if (value == SSL_READ_EARLY_DATA_SUCCESS) {
			result = CRYPTO_TLS_RESULT_WANT_READ;
		}

		else if (value == SSL_READ_EARLY_DATA_ERROR) {
			result = crypto_tls_result (SSL_get_error (session->ssl, 0));
			if (result != CRYPTO_TLS_RESULT_WANT_READ) result = CRYPTO_TLS_RESULT_FAILED;
		}
	}

	return result;

}

CryptoTlsResult cerver_crypto_provider_tls_session_read (
	CryptoTlsSession *session, void *buffer, const size_t size, size_t *read
) {

	ERR_clear_error ();

	CryptoTlsResult result = CRYPTO_TLS_RESULT_DONE;

	const int value = SSL_read_ex (session->ssl, buffer, size, read);
	if (value != 1) {
		result = crypto_tls_result (SSL_get_error (session->ssl, value));
		ERR_clear_error ();
	}

	return result;

}

CryptoTlsResult cerver_crypto_provider_tls_session_write (
	CryptoTlsSession *session, const void *data, const size_t size
) {

	ERR_clear_error ();

	size_t written = 0;
	const int value = SSL_write_ex (session->ssl, data, size, &written);

	if (value != 1) ERR_clear_error ();

	return ((value == 1) && (written == size)) ? CRYPTO_TLS_RESULT_DONE : CRYPTO_TLS_RESULT_FAILED;

}

bool cerver_crypto_provider_tls_session_pending (const CryptoTlsSession *session) {

	return SSL_pending (session->ssl) > 0;

}

void cerver_crypto_provider_tls_session_close (CryptoTlsSession *session) {

	ERR_clear_error ();

	(void) SSL_shutdown (session->ssl);

	ERR_clear_error ();

}

bool cerver_crypto_provider_tls_session_resumed (const CryptoTlsSession *session) {

	return SSL_session_reused (session->ssl) == 1;

}

bool cerver_crypto_provider_tls_session_early_data_accepted (const CryptoTlsSession *session) {

	return SSL_get_early_data_status (session->ssl) == SSL_EARLY_DATA_ACCEPTED;

}

const char *cerver_crypto_provider_tls_session_server_name (const CryptoTlsSession *session) {

	return SSL_get_servername (session->ssl, TLSEXT_NAMETYPE_host_name);

}

bool cerver_crypto_provider_tls_session_covers (const CryptoTlsSession *session, const char *name) {

	const CryptoTlsContext *context = session->context;
	const SSL_CTX *shown = SSL_get_SSL_CTX (session->ssl);

	bool covers = false;

	for (size_t index = 0; !covers && (index < context->n_certificates); index++) {
		const CryptoTlsCertificate *certificate = &context->certificates[index];

		// another certificate of the cerver can have the name: it is not the one that this client verified
		if (certificate->ctx != shown) continue;

		for (size_t name_index = 0; !covers && (name_index < certificate->n_names); name_index++) {
			covers = crypto_tls_name_matches (certificate->names[name_index], name, false)
				|| crypto_tls_name_matches (certificate->names[name_index], name, true);
		}
	}

	return covers;

}

bool cerver_crypto_provider_tls_session_offers (const CryptoTlsSession *session, const char *protocol) {

	const CryptoTlsContext *context = session->context;

	return crypto_tls_alpn_offers (
		context->alpn, context->alpn_size, (const u8 *) protocol, strlen (protocol)
	);

}

const u8 *cerver_crypto_provider_tls_session_alpn (
	const CryptoTlsSession *session, unsigned int *size
) {

	const unsigned char *protocol = NULL;
	SSL_get0_alpn_selected (session->ssl, &protocol, size);

	return protocol;

}

TlsVersion cerver_crypto_provider_tls_session_version (const CryptoTlsSession *session) {

	TlsVersion version = TLS_VERSION_NONE;

	const int value = SSL_version (session->ssl);
	if (value == TLS1_3_VERSION) version = TLS_VERSION_1_3;
	else if (value == TLS1_2_VERSION) version = TLS_VERSION_1_2;

	return version;

}

#pragma endregion

#pragma region certificate

// a name of the certificate in the one line form of RFC 2253
static char *crypto_tls_name_string (const X509_NAME *name) {

	char *string = NULL;

	BIO *memory = BIO_new (BIO_s_mem ());
	if (memory && (X509_NAME_print_ex (memory, name, 0, XN_FLAG_RFC2253) >= 0)) {
		char *data = NULL;
		const long size = BIO_get_mem_data (memory, &data);
		string = strndup (data ? data : "", (size_t) size);
	}

	BIO_free (memory);

	return string;

}

static char *crypto_tls_serial_string (X509 *certificate) {

	char *string = NULL;

	BIGNUM *number = ASN1_INTEGER_to_BN (X509_get0_serialNumber (certificate), NULL);
	char *hex = number ? BN_bn2hex (number) : NULL;
	if (hex) string = strdup (hex);

	OPENSSL_free (hex);
	BN_free (number);

	return string;

}

// keeps a name of the subject alternative name with its kind and its length: its bytes can be any, a NUL too
static bool crypto_tls_alternative_keep (
	TlsCertificate *certificate, const TlsCertificateNameType type, const char *value, const size_t length
) {

	bool retval = false;

	char *copy = (char *) malloc (length + 1);
	if (copy) {
		(void) memcpy (copy, value, length);
		copy[length] = '\0';

		TlsCertificateName *name = &certificate->names[certificate->n_names];
		name->type = type;
		name->value = copy;
		name->length = length;

		certificate->n_names += 1;

		retval = true;
	}

	return retval;

}

// an address that is not one of IPv4 or of IPv6 is not a name
static bool crypto_tls_alternative_address (TlsCertificate *certificate, const ASN1_OCTET_STRING *octets) {

	char address[CRYPTO_TLS_ADDRESS_SIZE] = { 0 };

	const int length = ASN1_STRING_length (octets);
	const int family = (length == CRYPTO_TLS_IPV6_SIZE) ? AF_INET6 : AF_INET;

	bool retval = true;
	if (((length == CRYPTO_TLS_IPV6_SIZE) || (length == CRYPTO_TLS_IPV4_SIZE))
		&& inet_ntop (family, ASN1_STRING_get0_data (octets), address, sizeof (address))) {
		retval = crypto_tls_alternative_keep (
			certificate, TLS_CERTIFICATE_NAME_TYPE_IP, address, strlen (address)
		);
	}

	return retval;

}

static TlsCertificateNameType crypto_tls_alternative_type (const int type) {

	TlsCertificateNameType retval = TLS_CERTIFICATE_NAME_TYPE_NONE;

	switch (type) {
		case GEN_DNS: retval = TLS_CERTIFICATE_NAME_TYPE_DNS; break;
		case GEN_EMAIL: retval = TLS_CERTIFICATE_NAME_TYPE_EMAIL; break;
		case GEN_URI: retval = TLS_CERTIFICATE_NAME_TYPE_URI; break;
		case GEN_IPADD: retval = TLS_CERTIFICATE_NAME_TYPE_IP; break;
		default: break;
	}

	return retval;

}

static bool crypto_tls_alternative_name (TlsCertificate *certificate, const GENERAL_NAME *name) {

	bool retval = true;

	const TlsCertificateNameType type = crypto_tls_alternative_type (name->type);

	if (type == TLS_CERTIFICATE_NAME_TYPE_IP) {
		retval = crypto_tls_alternative_address (certificate, name->d.iPAddress);
	}

	else if (type != TLS_CERTIFICATE_NAME_TYPE_NONE) {
		const ASN1_IA5STRING *text = name->d.ia5;
		retval = crypto_tls_alternative_keep (
			certificate, type, (const char *) ASN1_STRING_get0_data (text), (size_t) ASN1_STRING_length (text)
		);
	}

	return retval;

}

// the names of the subject alternative name of a certificate
// returns false without memory: a certificate with some of its names is never given
static bool crypto_tls_alternative_names (TlsCertificate *certificate, X509 *peer) {

	bool valid = true;

	GENERAL_NAMES *names = (GENERAL_NAMES *) X509_get_ext_d2i (peer, NID_subject_alt_name, NULL, NULL);
	const int count = names ? sk_GENERAL_NAME_num (names) : 0;

	if (count > 0) {
		certificate->names = (TlsCertificateName *) calloc ((size_t) count, sizeof (TlsCertificateName));
		valid = (certificate->names != NULL);
	}

	for (int index = 0; valid && (index < count); index++) {
		valid = crypto_tls_alternative_name (certificate, sk_GENERAL_NAME_value (names, index));
	}

	GENERAL_NAMES_free (names);

	return valid;

}

static void crypto_tls_fingerprint (X509 *certificate, char fingerprint[TLS_CERTIFICATE_FINGERPRINT_SIZE]) {

	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int size = 0;

	fingerprint[0] = '\0';
	if (X509_digest (certificate, EVP_sha256 (), digest, &size) == 1) {
		for (unsigned int index = 0; index < size; index++) {
			(void) snprintf (fingerprint + (index * (CRYPTO_TLS_HEX_BYTE_SIZE - 1)), CRYPTO_TLS_HEX_BYTE_SIZE, "%02x", digest[index]);
		}
	}

}

static time_t crypto_tls_time (const ASN1_TIME *asn1) {

	struct tm when;
	(void) memset (&when, 0, sizeof (struct tm));

	return (ASN1_TIME_to_tm (asn1, &when) == 1) ? timegm (&when) : 0;

}

TlsCertificate *cerver_crypto_provider_tls_session_peer_certificate (
	const CryptoTlsSession *session
) {

	TlsCertificate *certificate = NULL;

	X509 *peer = SSL_get0_peer_certificate (session->ssl);
	if (peer && (SSL_get_verify_result (session->ssl) == CRYPTO_TLS_VERIFY_OK)) {
		certificate = (TlsCertificate *) calloc (1, sizeof (TlsCertificate));
	}

	if (certificate) {
		certificate->subject = crypto_tls_name_string (X509_get_subject_name (peer));
		certificate->issuer = crypto_tls_name_string (X509_get_issuer_name (peer));
		certificate->serial = crypto_tls_serial_string (peer);
		const bool named = crypto_tls_alternative_names (certificate, peer);
		crypto_tls_fingerprint (peer, certificate->fingerprint);
		certificate->not_before = crypto_tls_time (X509_get0_notBefore (peer));
		certificate->not_after = crypto_tls_time (X509_get0_notAfter (peer));

		if (X509_up_ref (peer) == 1) certificate->provider_certificate = peer;

		if (!certificate->subject || !certificate->issuer || !certificate->serial || !named) {
			tls_certificate_delete (certificate);
			certificate = NULL;
		}
	}

	return certificate;

}

char *cerver_crypto_provider_tls_certificate_pem (const void *provider_certificate) {

	char *pem = NULL;

	BIO *memory = BIO_new (BIO_s_mem ());
	if (memory && (PEM_write_bio_X509 (memory, (X509 *) provider_certificate) == 1)) {
		char *data = NULL;
		const long size = BIO_get_mem_data (memory, &data);
		pem = strndup (data ? data : "", (size_t) size);
	}

	BIO_free (memory);

	return pem;

}

void cerver_crypto_provider_tls_certificate_release (void *provider_certificate) {

	X509_free ((X509 *) provider_certificate);

}

#pragma endregion

#endif
