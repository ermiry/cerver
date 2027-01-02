#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/crypto/memory.h"
#include "cerver/crypto/provider.h"
#include "cerver/crypto/random.h"
#include "cerver/crypto/signature.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#define QUIC_PROTECTION_LONG_BIT				0x80

// what the mask changes of the first byte: the reserved bits, the size of the number and, in a short header, the phase
#define QUIC_PROTECTION_LONG_MASK				0x0f
#define QUIC_PROTECTION_SHORT_MASK				0x1f

#define QUIC_PROTECTION_LONG_RESERVED			0x0c
#define QUIC_PROTECTION_SHORT_RESERVED			0x18

#define QUIC_PROTECTION_PHASE_BIT				0x04
#define QUIC_PROTECTION_NUMBER_MASK				0x03

#define QUIC_PROTECTION_BYTE_BITS				8

// the bytes of a number of 62 bits in the nonce
#define QUIC_PROTECTION_NONCE_NUMBER_SIZE		8

// the label of HKDF-Expand-Label: the size of the output, the label with its prefix and an empty context
#define QUIC_PROTECTION_LABEL_PREFIX			"tls13 "
#define QUIC_PROTECTION_LABEL_PREFIX_LENGTH		(sizeof (QUIC_PROTECTION_LABEL_PREFIX) - 1)
#define QUIC_PROTECTION_LABEL_SIZE				64

// a block of HKDF-Expand ends with its number, and only the first one is used
#define QUIC_PROTECTION_BLOCK					0x01

#define QUIC_PROTECTION_KEY_SIZE_128			16
#define QUIC_PROTECTION_SECRET_SIZE_256			32

// RFC 9001 section 5.2
static const u8 quic_initial_salt[] = {
	0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3, 0x4d, 0x17, 0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad, 0xcc, 0xbb, 0x7f, 0x0a
};

// RFC 9001 section 5.8
static const u8 quic_retry_key[] = {
	0xbe, 0x0c, 0x69, 0x0b, 0x9f, 0x66, 0x57, 0x5a, 0x1d, 0x76, 0x6b, 0x54, 0xe3, 0x68, 0xc8, 0x4e
};

static const u8 quic_retry_nonce[] = {
	0x46, 0x15, 0x99, 0xd3, 0x5d, 0x63, 0x2b, 0xf2, 0x23, 0x98, 0x25, 0xbb
};

#pragma region secrets

static size_t quic_cipher_key_size (const QuicCipher cipher) {

	return (cipher == QUIC_CIPHER_AES_128_GCM) ? QUIC_PROTECTION_KEY_SIZE_128 : QUIC_KEY_SIZE_MAX;

}

size_t quic_cipher_secret_size (const QuicCipher cipher) {

	return (cipher == QUIC_CIPHER_AES_256_GCM) ? QUIC_SECRET_SIZE_MAX : QUIC_PROTECTION_SECRET_SIZE_256;

}

static CerverCryptoSignature quic_cipher_mac (const QuicCipher cipher) {

	return (cipher == QUIC_CIPHER_AES_256_GCM) ?
		CERVER_CRYPTO_SIGNATURE_HMAC_SHA384 : CERVER_CRYPTO_SIGNATURE_HMAC_SHA256;

}

u8 quic_secret_expand (
	const QuicCipher cipher, const u8 *secret, const size_t secret_size,
	const char *label, u8 *output, const size_t output_size
) {

	u8 retval = 1;

	const size_t label_length = strlen (label);

	u8 info[QUIC_PROTECTION_LABEL_SIZE];
	QuicWriter writer;
	quic_writer_init (&writer, info, sizeof (info));

	const bool written = !quic_writer_byte (&writer, 0)
		&& !quic_writer_byte (&writer, (u8) output_size)
		&& !quic_writer_byte (&writer, (u8) (QUIC_PROTECTION_LABEL_PREFIX_LENGTH + label_length))
		&& !quic_writer_put (&writer, QUIC_PROTECTION_LABEL_PREFIX, QUIC_PROTECTION_LABEL_PREFIX_LENGTH)
		&& !quic_writer_put (&writer, label, label_length)
		&& !quic_writer_byte (&writer, 0)
		&& !quic_writer_byte (&writer, QUIC_PROTECTION_BLOCK);

	if (written && (output_size <= quic_cipher_secret_size (cipher))) {
		u8 block[CERVER_CRYPTO_MAC_SIZE_MAX];
		size_t block_size = 0;

		if (cerver_crypto_provider_mac (
			quic_cipher_mac (cipher), secret, secret_size, info, writer.length, block, &block_size
		)) {
			(void) memcpy (output, block, output_size);
			retval = 0;
		}

		cerver_crypto_cleanse (block, sizeof (block));
	}

	return retval;

}

u8 quic_secret_initial (
	const QuicConnectionId *id, u8 client[QUIC_SECRET_SIZE_MAX], u8 server[QUIC_SECRET_SIZE_MAX]
) {

	u8 retval = 1;

	u8 initial[CERVER_CRYPTO_MAC_SIZE_MAX];
	size_t size = 0;

	// HKDF-Extract
	if (cerver_crypto_provider_mac (
		CERVER_CRYPTO_SIGNATURE_HMAC_SHA256,
		quic_initial_salt, sizeof (quic_initial_salt), id->bytes, id->length, initial, &size
	)) {
		retval = quic_secret_expand (
			QUIC_CIPHER_AES_128_GCM, initial, size, "client in", client, QUIC_PROTECTION_SECRET_SIZE_256
		) || quic_secret_expand (
			QUIC_CIPHER_AES_128_GCM, initial, size, "server in", server, QUIC_PROTECTION_SECRET_SIZE_256
		);
	}

	cerver_crypto_cleanse (initial, sizeof (initial));

	return retval;

}

#pragma endregion

#pragma region keys

static void quic_key_end (QuicKey *key) {

	quic_provider_aead_delete (key->aead);
	cerver_crypto_cleanse (key, sizeof (QuicKey));
	key->aead = NULL;

}

static u8 quic_key_create (QuicKey *key, const QuicCipher cipher, const u8 *secret, const bool seal) {

	u8 retval = 1;

	const size_t secret_size = quic_cipher_secret_size (cipher);

	u8 bytes[QUIC_KEY_SIZE_MAX];
	if (
		!quic_secret_expand (cipher, secret, secret_size, "quic key", bytes, quic_cipher_key_size (cipher))
		&& !quic_secret_expand (cipher, secret, secret_size, "quic iv", key->iv, sizeof (key->iv))
	) {
		key->aead = quic_provider_aead_create (cipher, bytes, seal);
		retval = key->aead ? 0 : 1;
	}

	cerver_crypto_cleanse (bytes, sizeof (bytes));

	return retval;

}

static u8 quic_keys_mask (QuicKeys *keys, const u8 *secret) {

	u8 retval = 1;

	u8 bytes[QUIC_KEY_SIZE_MAX];
	if (!quic_secret_expand (
		keys->cipher, secret, quic_cipher_secret_size (keys->cipher), "quic hp", bytes, quic_cipher_key_size (keys->cipher)
	)) {
		keys->mask = quic_provider_mask_create (keys->cipher, bytes);
		retval = keys->mask ? 0 : 1;
	}

	cerver_crypto_cleanse (bytes, sizeof (bytes));

	return retval;

}

// the secret of the phase after the one that the keys have
static u8 quic_keys_secret_advance (QuicKeys *keys) {

	u8 next[QUIC_SECRET_SIZE_MAX];
	const u8 retval = quic_secret_expand (
		keys->cipher, keys->secret, keys->secret_size, "quic ku", next, keys->secret_size
	);

	if (!retval) (void) memcpy (keys->secret, next, keys->secret_size);

	cerver_crypto_cleanse (next, sizeof (next));

	return retval;

}

u8 quic_keys_create (
	QuicKeys *keys, const QuicCipher cipher, const u8 *secret,
	const bool seal, const bool updates, u64 *failed
) {

	keys->cipher = cipher;
	keys->seal = seal;
	keys->failed = failed;

	u8 retval = quic_key_create (&keys->current, cipher, secret, seal) || quic_keys_mask (keys, secret);

	if (!retval && updates) {
		keys->secret_size = quic_cipher_secret_size (cipher);
		(void) memcpy (keys->secret, secret, keys->secret_size);

		retval = quic_keys_secret_advance (keys) || quic_keys_prepare (keys);
	}

	if (!retval) keys->ready = true;
	else quic_keys_end (keys);

	return retval;

}

void quic_keys_end (QuicKeys *keys) {

	quic_key_end (&keys->current);
	quic_key_end (&keys->next);
	quic_key_end (&keys->previous);

	quic_provider_mask_delete (keys->mask);

	cerver_crypto_cleanse (keys, sizeof (QuicKeys));
	(void) memset (keys, 0, sizeof (QuicKeys));

}

u8 quic_keys_prepare (QuicKeys *keys) {

	u8 retval = 0;

	if (!keys->next.aead) {
		QuicKey next;
		(void) memset (&next, 0, sizeof (QuicKey));

		retval = quic_key_create (&next, keys->cipher, keys->secret, keys->seal);

		// the secret moves only with its key: without memory it can be tried again
		if (!retval) retval = quic_keys_secret_advance (keys);

		if (!retval) keys->next = next;
		else quic_key_end (&next);
	}

	return retval;

}

u8 quic_keys_update (QuicKeys *keys, const u64 number) {

	u8 retval = 1;

	if (keys->next.aead) {
		quic_key_end (&keys->previous);

		if (keys->seal) quic_key_end (&keys->current);
		else keys->previous = keys->current;

		keys->current = keys->next;
		(void) memset (&keys->next, 0, sizeof (QuicKey));

		keys->phase = !keys->phase;
		keys->phase_start = number;
		keys->sealed = 0;

		retval = 0;
	}

	return retval;

}

void quic_keys_forget (QuicKeys *keys) {

	const bool forgotten = (keys->previous.aead != NULL);
	quic_key_end (&keys->previous);

	// a random key takes the same time to fail: how long it takes does not tell the change (RFC 9001 section 6.3)
	u8 secret[QUIC_SECRET_SIZE_MAX];
	if (forgotten && cerver_crypto_random_bytes (secret, sizeof (secret))) {
		if (quic_key_create (&keys->previous, keys->cipher, secret, keys->seal)) quic_key_end (&keys->previous);
	}

	cerver_crypto_cleanse (secret, sizeof (secret));

}

u64 quic_keys_left (const QuicKeys *keys) {

	// the numbers of the packets end before the limit of ChaCha20-Poly1305
	const u64 limit = (keys->cipher == QUIC_CIPHER_CHACHA20_POLY1305) ? QUIC_VARINT_MAX : QUIC_SEAL_LIMIT_AES;

	return (keys->sealed < limit) ? (limit - keys->sealed) : 0;

}

#pragma endregion

#pragma region packets

// the nonce of a packet: the iv with its number (RFC 9001 section 5.3)
static void quic_protection_nonce (const QuicKey *key, const u64 number, u8 nonce[QUIC_NONCE_SIZE]) {

	(void) memcpy (nonce, key->iv, QUIC_NONCE_SIZE);

	for (size_t i = 0; i < QUIC_PROTECTION_NONCE_NUMBER_SIZE; i++) {
		const u8 byte = (u8) (number >> (i * QUIC_PROTECTION_BYTE_BITS));
		nonce[QUIC_NONCE_SIZE - 1 - i] = (u8) (nonce[QUIC_NONCE_SIZE - 1 - i] ^ byte);
	}

}

static u8 quic_protection_first_mask (const u8 first) {

	return (first & QUIC_PROTECTION_LONG_BIT) ? QUIC_PROTECTION_LONG_MASK : QUIC_PROTECTION_SHORT_MASK;

}

u8 quic_protection_seal (
	QuicKeys *keys, u8 *packet, const size_t number_offset, const size_t number_length,
	const size_t payload_length, const u64 number
) {

	u8 retval = 1;

	const bool possible = keys->ready && keys->seal && quic_keys_left (keys)
		&& (number <= QUIC_VARINT_MAX)
		&& ((number_length + payload_length) >= QUIC_NUMBER_SIZE_MAX);

	if (possible) {
		const size_t header_length = number_offset + number_length;
		u8 *payload = packet + header_length;

		u8 nonce[QUIC_NONCE_SIZE];
		quic_protection_nonce (&keys->current, number, nonce);

		// it counts also when it fails: the nonce of a key is never used twice
		keys->sealed += 1;

		u8 mask[QUIC_MASK_SIZE];
		retval = quic_provider_aead_seal (
			keys->current.aead, nonce, packet, header_length, payload, payload_length, payload + payload_length
		) || quic_provider_mask (
			keys->mask, keys->cipher, packet + number_offset + QUIC_NUMBER_SIZE_MAX, mask
		);

		if (!retval) {
			packet[0] = (u8) (packet[0] ^ (mask[0] & quic_protection_first_mask (packet[0])));

			for (size_t i = 0; i < number_length; i++) {
				packet[number_offset + i] = (u8) (packet[number_offset + i] ^ mask[1 + i]);
			}
		}
	}

	return retval;

}

// the key of a packet by its phase: one of the other phase is a late one when its number is lower than the first one
// of the phase in use, and if not it starts the next one (RFC 9001 section 6.3)
static QuicKey *quic_protection_key (QuicKeys *keys, const bool phase, const u64 number) {

	QuicKey *key = &keys->current;

	if (phase != keys->phase) key = (number < keys->phase_start) ? &keys->previous : &keys->next;

	return key;

}

static u64 quic_protection_open_limit (const QuicKeys *keys) {

	return (keys->cipher == QUIC_CIPHER_CHACHA20_POLY1305) ? QUIC_OPEN_LIMIT_CHACHA20 : QUIC_OPEN_LIMIT_AES;

}

// a packet that does not open is counted
static QuicOpenResult quic_protection_failed (QuicKeys *keys) {

	*keys->failed += 1;

	return (*keys->failed >= quic_protection_open_limit (keys)) ? QUIC_OPEN_RESULT_LIMIT : QUIC_OPEN_RESULT_DROPPED;

}

// the packet is authentic: only now its reserved bits say something (RFC 9000 section 17.2)
static QuicOpenResult quic_protection_opened (
	QuicKeys *keys, const QuicKey *key, const u8 first, QuicPayload *payload
) {

	const u8 reserved = (first & QUIC_PROTECTION_LONG_BIT) ? QUIC_PROTECTION_LONG_RESERVED : QUIC_PROTECTION_SHORT_RESERVED;

	if (key == &keys->next) {
		(void) quic_keys_update (keys, payload->number);
		payload->updated = true;
	}

	// a phase starts with its lowest number, also when it comes late
	else if ((key == &keys->current) && (payload->number < keys->phase_start)) keys->phase_start = payload->number;

	return (first & reserved) ? QUIC_OPEN_RESULT_VIOLATION : QUIC_OPEN_RESULT_DONE;

}

QuicOpenResult quic_protection_open (
	QuicKeys *keys, const QuicPacket *packet, u8 *datagram,
	const u64 expected, QuicPayload *payload
) {

	QuicOpenResult result = QUIC_OPEN_RESULT_DROPPED;

	(void) memset (payload, 0, sizeof (QuicPayload));

	u8 *bytes = datagram + packet->offset;
	u8 *protected_number = bytes + packet->number_offset;

	// the length was checked when the packet was parsed, the sample is always there
	u8 mask[QUIC_MASK_SIZE];
	if (
		keys->ready && !keys->seal
		&& !quic_provider_mask (keys->mask, keys->cipher, protected_number + QUIC_NUMBER_SIZE_MAX, mask)
	) {
		const u8 first = (u8) (bytes[0] ^ (mask[0] & quic_protection_first_mask (bytes[0])));
		bytes[0] = first;

		const size_t number_length = (size_t) (first & QUIC_PROTECTION_NUMBER_MASK) + 1;

		u64 truncated = 0;
		for (size_t i = 0; i < number_length; i++) {
			protected_number[i] = (u8) (protected_number[i] ^ mask[1 + i]);
			truncated = (truncated << QUIC_PROTECTION_BYTE_BITS) | protected_number[i];
		}

		payload->number = quic_number_decode (expected, truncated, number_length);

		// a long header has no phase
		const bool phase = (first & QUIC_PROTECTION_LONG_BIT) ? keys->phase : ((first & QUIC_PROTECTION_PHASE_BIT) != 0);
		QuicKey *key = quic_protection_key (keys, phase, payload->number);

		const size_t header_length = packet->number_offset + number_length;
		const size_t length = packet->length - header_length - QUIC_TAG_SIZE;
		u8 *data = bytes + header_length;

		u8 nonce[QUIC_NONCE_SIZE];
		quic_protection_nonce (key, payload->number, nonce);

		if (key->aead && !quic_provider_aead_open (key->aead, nonce, bytes, header_length, data, length, data + length)) {
			payload->data = data;
			payload->length = length;

			result = quic_protection_opened (keys, key, first, payload);
		}

		else result = quic_protection_failed (keys);
	}

	return result;

}

#pragma endregion

#pragma region retry

u8 quic_retry_tag (const QuicConnectionId *original, const u8 *retry, const size_t length, u8 tag[QUIC_TAG_SIZE]) {

	u8 retval = 1;

	// the id of the client before the packet, and nothing to encrypt
	const size_t size = sizeof (u8) + original->length + length;

	u8 *bytes = (u8 *) malloc (size);
	void *aead = bytes ? quic_provider_aead_create (QUIC_CIPHER_AES_128_GCM, quic_retry_key, true) : NULL;
	if (aead) {
		bytes[0] = original->length;
		(void) memcpy (bytes + sizeof (u8), original->bytes, original->length);
		(void) memcpy (bytes + sizeof (u8) + original->length, retry, length);

		u8 nothing = 0;
		retval = quic_provider_aead_seal (aead, quic_retry_nonce, bytes, size, &nothing, 0, tag);
	}

	quic_provider_aead_delete (aead);
	free (bytes);

	return retval;

}

bool quic_retry_is_valid (const QuicConnectionId *original, const u8 *retry, const size_t length) {

	bool retval = false;

	if (length > QUIC_TAG_SIZE) {
		u8 tag[QUIC_TAG_SIZE];
		const size_t signed_length = length - QUIC_TAG_SIZE;

		retval = !quic_retry_tag (original, retry, signed_length, tag)
			&& cerver_crypto_equal (tag, retry + signed_length, QUIC_TAG_SIZE);
	}

	return retval;

}

#pragma endregion
