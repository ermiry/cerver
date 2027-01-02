/**
 * @file crypto/provider.h
 * @internal
 * @brief What the provider of the cryptography implements; the build selects it with CRYPTO (only openssl).
 */

#ifndef _CERVER_CRYPTO_PROVIDER_H_
#define _CERVER_CRYPTO_PROVIDER_H_

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/crypto/key.h"
#include "cerver/crypto/signature.h"

#include "cerver/tls/tls.h"

#if !defined (CERVER_CRYPTO_OPENSSL)
#error "cerver needs a provider of the cryptography: CRYPTO=openssl"
#endif

/** @internal @brief The bytes of the largest HMAC, the one with SHA-512. */
#define CERVER_CRYPTO_MAC_SIZE_MAX				64

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Some bytes of a key, like one of the numbers of a JWK: a big endian integer, a coordinate or a seed.
 */
typedef struct CryptoBytes {

	/** @internal @brief The bytes, NULL for a part that a key does not have. */
	const u8 *bytes;
	/** @internal @brief How many. */
	size_t size;

} CryptoBytes;

/**
 * @internal
 * @brief The numbers of a key of RSA, as a JWK has them (RFC 7518 section 6.3), each one a big endian integer.
 */
typedef struct CryptoRsaParts {

	/** @internal @brief The modulus, `n`. */
	CryptoBytes modulus;
	/** @internal @brief The public exponent, `e`. */
	CryptoBytes exponent;
	/** @internal @brief The private exponent, `d`; without it the key is a public one. */
	CryptoBytes private_exponent;
	/** @internal @brief The first prime factor, `p`. */
	CryptoBytes first_prime;
	/** @internal @brief The second prime factor, `q`. */
	CryptoBytes second_prime;
	/** @internal @brief The exponent of the first factor, `dp`. */
	CryptoBytes first_exponent;
	/** @internal @brief The exponent of the second factor, `dq`. */
	CryptoBytes second_exponent;
	/** @internal @brief The coefficient of the first factor, `qi`. */
	CryptoBytes coefficient;

} CryptoRsaParts;

/**
 * @internal
 * @brief Compares two buffers in a time that does not depend on their bytes.
 *
 * @param[in] first a buffer
 * @param[in] second another one
 * @param[in] size the bytes of each one
 * @return true when they have the same bytes
 */
CERVER_HIDDEN bool cerver_crypto_provider_equal (
	const void *first, const void *second, const size_t size
);

/**
 * @internal
 * @brief Reads the key of a PEM.
 *
 * @param[in] pem the text of the PEM
 * @param[in] size its bytes
 * @param[in] is_private true to read a private key, false to read a public one
 * @return the key of the provider, released with cerver_crypto_provider_key_delete (); NULL for a text that is not
 * that PEM (one with a passphrase is never decrypted) and without memory
 */
CERVER_HIDDEN void *cerver_crypto_provider_key_read_pem (
	const void *pem, const size_t size, const bool is_private
);

/**
 * @internal
 * @brief Creates a key of RSA from its numbers.
 *
 * @param[in] parts the numbers: the modulus and the public exponent; with the private exponent a private key, that
 * has the two primes, their exponents and the coefficient or none of them
 * @return the key of the provider, released with cerver_crypto_provider_key_delete (); NULL when they are not a
 * key and without memory
 */
CERVER_HIDDEN void *cerver_crypto_provider_key_create_rsa (
	const CryptoRsaParts *parts
);

/**
 * @internal
 * @brief Creates a key of an elliptic curve from the coordinates of its point.
 *
 * @param[in] curve the curve
 * @param[in] x the first coordinate of the public point, with the bytes of the curve
 * @param[in] y the second one, with the bytes of the curve
 * @param[in] secret the private number, with the bytes of the curve; without bytes the key is a public one
 * @return the key of the provider, released with cerver_crypto_provider_key_delete (); NULL when a number does not
 * have the bytes of the curve, the point is not of the curve, the private number is not the one of the point, and
 * without memory
 */
CERVER_HIDDEN void *cerver_crypto_provider_key_create_curve (
	const CerverCryptoCurve curve,
	const CryptoBytes x, const CryptoBytes y, const CryptoBytes secret
);

/**
 * @internal
 * @brief Creates a key of an Edwards curve from its bytes.
 *
 * @param[in] type CERVER_CRYPTO_KEY_TYPE_ED25519 or CERVER_CRYPTO_KEY_TYPE_ED448
 * @param[in] point the bytes of the public key
 * @param[in] seed the bytes of the private key; without bytes the key is a public one
 * @return the key of the provider, released with cerver_crypto_provider_key_delete (); NULL when the bytes are not
 * a key of that curve (also a private key whose public one is another) and without memory
 */
CERVER_HIDDEN void *cerver_crypto_provider_key_create_edwards (
	const CerverCryptoKeyType type,
	const CryptoBytes point, const CryptoBytes seed
);

/**
 * @internal
 * @brief Releases a key of the provider.
 *
 * @param[in,out] provider_key the key, it can be NULL
 */
CERVER_HIDDEN void cerver_crypto_provider_key_delete (
	void *provider_key
);

/**
 * @internal
 * @brief Tells what a key of the provider is.
 *
 * @param[in] provider_key the key
 * @param[out] type its type
 * @param[out] bits its bits
 * @param[out] curve the curve of an EC key, CERVER_CRYPTO_CURVE_NONE for the others
 * @return true for a key that cerver uses; false for a key of another type or of another curve
 */
CERVER_HIDDEN bool cerver_crypto_provider_key_describe (
	const void *provider_key,
	CerverCryptoKeyType *type, unsigned int *bits, CerverCryptoCurve *curve
);

/**
 * @internal
 * @brief Returns the bytes of the signatures of a key of the provider with an algorithm that takes it.
 *
 * @param[in] provider_key the key
 * @param[in] algorithm an algorithm of RSA, of ECDSA or of EdDSA
 * @return the bytes of a signature; 0 for an HMAC
 */
CERVER_HIDDEN size_t cerver_crypto_provider_signature_size (
	const void *provider_key, const CerverCryptoSignature algorithm
);

/**
 * @internal
 * @brief Computes the HMAC of a message.
 *
 * @param[in] algorithm one of the HMAC algorithms
 * @param[in] secret the bytes of the secret
 * @param[in] secret_size how many
 * @param[in] message the bytes of the message, NULL is taken as an empty one
 * @param[in] message_size how many
 * @param[out] mac where the HMAC is written
 * @param[out] mac_size its bytes
 * @return true on success
 */
CERVER_HIDDEN bool cerver_crypto_provider_mac (
	const CerverCryptoSignature algorithm,
	const u8 *secret, const size_t secret_size,
	const void *message, const size_t message_size,
	u8 mac[CERVER_CRYPTO_MAC_SIZE_MAX], size_t *mac_size
);

/**
 * @internal
 * @brief Signs a message with a private key of the provider; cerver_crypto_sign () already checked the arguments.
 *
 * @param[in] provider_key the key, the one that the algorithm takes
 * @param[in] algorithm an algorithm of RSA, of ECDSA or of EdDSA
 * @param[in] message the bytes of the message, NULL is taken as an empty one
 * @param[in] message_size how many
 * @param[out] signature where the signature is written, with at least the bytes of
 * cerver_crypto_provider_signature_size ()
 * @param[out] size the bytes of the signature
 * @return true on success
 */
CERVER_HIDDEN bool cerver_crypto_provider_sign (
	const void *provider_key, const CerverCryptoSignature algorithm,
	const void *message, const size_t message_size,
	u8 *signature, size_t *size
);

/**
 * @internal
 * @brief Verifies a signature with a key of the provider; cerver_crypto_verify () already checked the arguments.
 *
 * @param[in] provider_key the key, the one that the algorithm takes
 * @param[in] algorithm an algorithm of RSA, of ECDSA or of EdDSA
 * @param[in] message the bytes of the message, NULL is taken as an empty one
 * @param[in] message_size how many
 * @param[in] signature the bytes of the signature
 * @param[in] signature_size how many
 * @return true when the signature is the one of the message
 */
CERVER_HIDDEN bool cerver_crypto_provider_verify (
	const void *provider_key, const CerverCryptoSignature algorithm,
	const void *message, const size_t message_size,
	const u8 *signature, const size_t signature_size
);

/** @internal @brief The context of the provider for a cerver or a client, opaque. */
typedef struct CryptoTlsContext CryptoTlsContext;

/** @internal @brief The session of the provider of a connection, opaque. */
typedef struct CryptoTlsSession CryptoTlsSession;

struct _TlsConnection;

/**
 * @internal
 * @brief The X-macro table of the results of a step of a session: the number and the name of each one.
 */
#define CRYPTO_TLS_RESULT_MAP(XX)		\
	XX(0,	DONE)						\
	XX(1,	WANT_READ)					\
	XX(2,	CLOSED)						\
	XX(3,	FAILED)

/**
 * @internal
 * @brief The result of a step of a session, one `CRYPTO_TLS_RESULT_<name>` for each row of #CRYPTO_TLS_RESULT_MAP.
 */
typedef enum CryptoTlsResult {

	#define XX(num, name) CRYPTO_TLS_RESULT_##name = num,
	CRYPTO_TLS_RESULT_MAP (XX)
	#undef XX

} CryptoTlsResult;

/**
 * @internal
 * @brief Makes a context: it reads and validates the certificates, the keys and the settings.
 *
 * @param[in] settings the settings
 * @param[in] server true for a cerver, false for a client
 * @param[in] web true for a web cerver, that offers `http/1.1` when the settings have no ALPN
 * @param[out] error the reason when it fails, with its NUL
 * @param[in] error_size the size of error
 * @return the context with one reference, NULL on an error
 */
CERVER_PRIVATE CryptoTlsContext *cerver_crypto_provider_tls_context_create (
	const TlsSettings *settings, const bool server, const bool web,
	char *error, const size_t error_size
);

/**
 * @internal
 * @brief Takes a reference to a context.
 *
 * @param[in,out] context the context
 * @return the same context
 */
CERVER_HIDDEN CryptoTlsContext *cerver_crypto_provider_tls_context_reference (CryptoTlsContext *context);

/**
 * @internal
 * @brief Releases a reference to a context; it is deleted with the last one.
 *
 * @param[in] context the context, it can be NULL
 */
CERVER_PRIVATE void cerver_crypto_provider_tls_context_release (CryptoTlsContext *context);

/**
 * @internal
 * @brief Rotates the keys of the tickets of a context now, as its clock does every
 * #TLS_TICKET_KEYS_ROTATION_SECONDS: the tests of the rotation can not wait for it.
 *
 * @param[in,out] context the context of a cerver; a context with shared keys (a file of keys) keeps them
 * @since 2.1b-23
 */
CERVER_PRIVATE void cerver_crypto_provider_tls_context_rotate_ticket_keys (CryptoTlsContext *context);

/**
 * @internal
 * @brief Rotates the keys of the tickets of a context when #TLS_TICKET_KEYS_ROTATION_SECONDS passed since its last
 * rotation: the clock of the one that owns the context calls it, a ticket that is made never rotates them.
 *
 * @param[in,out] context the context of a cerver
 * @param[in] now the time
 * @return the seconds until the next rotation, 0 for a context with shared keys (a file of keys), that never rotates
 */
CERVER_PRIVATE time_t cerver_crypto_provider_tls_context_ticket_keys_refresh (
	CryptoTlsContext *context, const time_t now
);

/**
 * @internal
 * @brief Gives a new context the keys of the tickets that the previous one has in memory, with their clock: the
 * tickets of before a reload are still taken after it.
 *
 * @param[in,out] context the new context; nothing is done when one of the two has shared keys (a file of keys)
 * @param[in,out] previous the context that it replaces, it can be NULL
 */
CERVER_PRIVATE void cerver_crypto_provider_tls_context_ticket_keys_inherit (
	CryptoTlsContext *context, CryptoTlsContext *previous
);

/**
 * @internal
 * @brief Returns whether the memory of the keys of the tickets that a context does not use has no key: a key that
 * was retired is erased. For the tests.
 *
 * @param[in,out] context the context of a cerver
 * @return true when every key that is not in use is zero
 */
CERVER_PRIVATE bool cerver_crypto_provider_tls_context_ticket_keys_are_clean (CryptoTlsContext *context);

/**
 * @internal
 * @brief Returns the seconds until the first certificate of the context expires.
 *
 * @param[in] context the context of a cerver
 * @return the seconds, negative when it already expired, 0 without certificates
 */
CERVER_HIDDEN i64 cerver_crypto_provider_tls_context_expiry_seconds (const CryptoTlsContext *context);

/**
 * @internal
 * @brief Asks the OCSP responder for the status of each certificate of a context that staples and whose time came,
 * and keeps the answers that verified.
 *
 * All of them share TLS_OCSP_REFRESH_SECONDS: the first one that is left out is the first one of the next refresh.
 *
 * @param[in,out] context the context of a cerver
 * @param[out] next_seconds the seconds until the next refresh, 0 when there is none
 * @retval 0 every answer whose time came was refreshed
 * @retval 1 at least one failed or was left out (the previous answer stays while it is valid)
 * @retval 2 the context does not staple, or nothing was asked: no time came or no certificate has a responder
 */
CERVER_PRIVATE u8 cerver_crypto_provider_tls_context_refresh_ocsp (
	CryptoTlsContext *context, time_t *next_seconds
);

/**
 * @internal
 * @brief Makes the session of a connection.
 *
 * @param[in] context the context, the session takes a reference to it
 * @param[in] connection the connection whose buffers carry the records
 * @param[in] server_name the name that a client asks for and verifies, NULL in a cerver
 * @param[in] destination the host and port of a client, the key of its cache of sessions; NULL in a cerver
 * @return the session, NULL without memory
 */
CERVER_HIDDEN CryptoTlsSession *cerver_crypto_provider_tls_session_create (
	CryptoTlsContext *context, struct _TlsConnection *connection,
	const char *server_name, const char *destination
);

/**
 * @internal
 * @brief Deletes a session, without sending its close_notify.
 *
 * @param[in] session the session, it can be NULL
 */
CERVER_HIDDEN void cerver_crypto_provider_tls_session_delete (CryptoTlsSession *session);

/**
 * @internal
 * @brief Sets the only protocol of ALPN that a session of a server takes, instead of the ones of its context.
 *
 * @param[in,out] session the session, before its handshake
 * @param[in] protocol the protocol, that lives more than the session
 */
CERVER_HIDDEN void cerver_crypto_provider_tls_session_protocol_set (CryptoTlsSession *session, const char *protocol);

/**
 * @internal
 * @brief The session of the provider itself, for the part of it that speaks QUIC (quic/provider.h).
 *
 * @param[in] session the session
 * @return what the provider has, the session keeps it
 */
CERVER_HIDDEN void *cerver_crypto_provider_tls_session_handle (const CryptoTlsSession *session);

/**
 * @internal
 * @brief Runs the handshake as far as the received records allow.
 *
 * @param[in,out] session the session
 * @param[out] failure the reason when it fails
 * @return DONE when it ended, WANT_READ when it needs more records, CLOSED or FAILED
 */
CERVER_HIDDEN CryptoTlsResult cerver_crypto_provider_tls_session_handshake (
	CryptoTlsSession *session, TlsFailure *failure
);

/**
 * @internal
 * @brief Reads the early data of a cerver, before its handshake ends.
 *
 * @param[in,out] session the session of a cerver with early data
 * @param[out] buffer where the bytes are written
 * @param[in] size the size of the buffer
 * @param[out] read the bytes that were read
 * @return DONE when the early data ended (or there was none), WANT_READ when it needs more records or more room
 * (with read > 0), FAILED
 */
CERVER_HIDDEN CryptoTlsResult cerver_crypto_provider_tls_session_read_early (
	CryptoTlsSession *session, void *buffer, const size_t size, size_t *read
);

/**
 * @internal
 * @brief Decrypts what the received records allow.
 *
 * @param[in,out] session the session
 * @param[out] buffer where the bytes are written
 * @param[in] size the size of the buffer
 * @param[out] read the bytes that were read
 * @return DONE with bytes, WANT_READ when it needs more records, CLOSED after the close_notify of the peer, FAILED
 */
CERVER_HIDDEN CryptoTlsResult cerver_crypto_provider_tls_session_read (
	CryptoTlsSession *session, void *buffer, const size_t size, size_t *read
);

/**
 * @internal
 * @brief Encrypts bytes into the output of the connection (or, with kTLS, gives them to the kernel).
 *
 * @param[in,out] session the session
 * @param[in] data the bytes
 * @param[in] size how many
 * @return DONE or FAILED
 */
CERVER_HIDDEN CryptoTlsResult cerver_crypto_provider_tls_session_write (
	CryptoTlsSession *session, const void *data, const size_t size
);

/**
 * @internal
 * @brief Returns whether the session has decrypted bytes that were not read yet.
 *
 * @param[in] session the session
 * @return true when a read gives bytes without receiving
 */
CERVER_HIDDEN bool cerver_crypto_provider_tls_session_pending (const CryptoTlsSession *session);

/**
 * @internal
 * @brief Writes the close_notify of the session into the output of the connection.
 *
 * @param[in,out] session the session
 */
CERVER_HIDDEN void cerver_crypto_provider_tls_session_close (CryptoTlsSession *session);

/**
 * @internal
 * @brief Returns whether the handshake resumed a session.
 *
 * @param[in] session the session
 * @return true when it was resumed
 */
CERVER_HIDDEN bool cerver_crypto_provider_tls_session_resumed (const CryptoTlsSession *session);

/**
 * @internal
 * @brief Returns the reason of a handshake that an alert ended, of the peer or of this side.
 *
 * @param[in] alert the number of the alert (RFC 8446 section 6)
 * @return the reason, #TLS_FAILURE_PROTOCOL for any alert without its own one
 */
CERVER_HIDDEN TlsFailure cerver_crypto_provider_tls_alert_failure (const int alert);

/**
 * @internal
 * @brief Returns whether the early data of a cerver was accepted.
 *
 * @param[in] session the session
 * @return true when the client sent early data and the cerver took it
 */
CERVER_HIDDEN bool cerver_crypto_provider_tls_session_early_data_accepted (const CryptoTlsSession *session);

/**
 * @internal
 * @brief Returns the name that the client asked for (SNI).
 *
 * @param[in] session the session of a cerver
 * @return the name, owned by the session; NULL when the client did not send it
 */
CERVER_HIDDEN const char *cerver_crypto_provider_tls_session_server_name (const CryptoTlsSession *session);

/**
 * @internal
 * @brief Returns whether the certificate that a cerver showed in a session has a name, exactly or by a wildcard of
 * one level.
 *
 * @param[in] session the session of a cerver, after its handshake
 * @param[in] name the name of a host, without a port; an IP never matches
 * @return true when it has it
 */
CERVER_HIDDEN bool cerver_crypto_provider_tls_session_covers (const CryptoTlsSession *session, const char *name);

/**
 * @internal
 * @brief Returns the application protocol that was negotiated (ALPN).
 *
 * @param[in] session the session
 * @param[out] size the bytes of the protocol
 * @return the protocol, owned by the session and without a NUL; NULL without ALPN
 */
CERVER_HIDDEN const u8 *cerver_crypto_provider_tls_session_alpn (
	const CryptoTlsSession *session, unsigned int *size
);

/**
 * @internal
 * @brief Returns whether the settings of a session offer an application protocol (ALPN).
 *
 * @param[in] session the session
 * @param[in] protocol the protocol, like `h2`
 * @return true when it is one of them; false without ALPN in the settings
 */
CERVER_HIDDEN bool cerver_crypto_provider_tls_session_offers (const CryptoTlsSession *session, const char *protocol);

/**
 * @internal
 * @brief Returns the version that was negotiated.
 *
 * @param[in] session the session
 * @return TLS_VERSION_1_2 or TLS_VERSION_1_3, TLS_VERSION_NONE before the handshake
 */
CERVER_HIDDEN TlsVersion cerver_crypto_provider_tls_session_version (const CryptoTlsSession *session);

/**
 * @internal
 * @brief Makes the certificate of the peer, when it sent one and it verified.
 *
 * @param[in] session the session
 * @return a new certificate (deleted with tls_certificate_delete ()), NULL without one or without memory
 */
CERVER_HIDDEN TlsCertificate *cerver_crypto_provider_tls_session_peer_certificate (
	const CryptoTlsSession *session
);

/**
 * @internal
 * @brief Writes a certificate of the provider in PEM.
 *
 * @param[in] provider_certificate the certificate of the provider
 * @return the PEM (freed with free ()), NULL without memory
 */
CERVER_HIDDEN char *cerver_crypto_provider_tls_certificate_pem (const void *provider_certificate);

/**
 * @internal
 * @brief Releases a certificate of the provider.
 *
 * @param[in] provider_certificate the certificate, it can be NULL
 */
CERVER_HIDDEN void cerver_crypto_provider_tls_certificate_release (void *provider_certificate);

#ifdef __cplusplus
}
#endif

#endif
