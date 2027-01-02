/**
 * @file quic/provider.h
 * @internal
 * @brief What the provider of the cryptography (crypto/provider.h) implements for QUIC.
 *
 * A provider without QUIC, like an OpenSSL before 3.5, has all of it and says so with quic_provider_available ():
 * no connection is made.
 */

#ifndef _CERVER_QUIC_PROVIDER_H_
#define _CERVER_QUIC_PROVIDER_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/quic/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

struct QuicConnection;

/** @internal @brief Whether the provider has the handshake of QUIC. */
CERVER_PRIVATE bool quic_provider_available (void);

/**
 * @internal
 * @brief The context of a key, for many packets.
 *
 * @param[in] seal true to encrypt, false to decrypt
 * @return the context, NULL without memory
 */
CERVER_HIDDEN void *quic_provider_aead_create (const QuicCipher cipher, const u8 *key, const bool seal);

/** @internal @brief Releases the context of a key and cleans it, it can be NULL. */
CERVER_HIDDEN void quic_provider_aead_delete (void *aead);

/**
 * @internal
 * @brief Encrypts some bytes in their place.
 *
 * @param[in] header the bytes that are only authenticated
 * @param[out] tag gets #QUIC_TAG_SIZE bytes
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN u8 quic_provider_aead_seal (
	void *aead, const u8 *nonce, const u8 *header, const size_t header_length,
	u8 *data, const size_t length, u8 *tag
);

/**
 * @internal
 * @brief Decrypts some bytes in their place.
 *
 * @return 0 on success, 1 when they are not authentic: the bytes must not be used
 */
CERVER_HIDDEN u8 quic_provider_aead_open (
	void *aead, const u8 *nonce, const u8 *header, const size_t header_length,
	u8 *data, const size_t length, const u8 *tag
);

/** @internal @brief The context of the protection of the headers. @return the context, NULL without memory */
CERVER_HIDDEN void *quic_provider_mask_create (const QuicCipher cipher, const u8 *key);

/** @internal @brief Releases the context of the protection of the headers and cleans it, it can be NULL. */
CERVER_HIDDEN void quic_provider_mask_delete (void *mask);

/**
 * @internal
 * @brief The mask of a header (RFC 9001 section 5.4).
 *
 * @param[in] sample #QUIC_SAMPLE_SIZE bytes of the packet
 * @param[out] output gets #QUIC_MASK_SIZE bytes
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN u8 quic_provider_mask (void *mask, const QuicCipher cipher, const u8 *sample, u8 *output);

/**
 * @internal
 * @brief The session of TLS gives its bytes and its secrets to a connection, and takes them from it.
 *
 * @param[in,out] connection the connection, with its TLS and its parameters
 * @return 0 on success, 1 on error
 */
CERVER_HIDDEN u8 quic_provider_session_start (struct QuicConnection *connection);

/**
 * @internal
 * @brief The connection ends: a session whose handshake was completed can still be resumed.
 *
 * @param[in,out] connection the connection, with its TLS
 */
CERVER_HIDDEN void quic_provider_session_end (struct QuicConnection *connection);

#ifdef __cplusplus
}
#endif

#endif
