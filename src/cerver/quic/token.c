#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include <netinet/in.h>
#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/crypto/memory.h"
#include "cerver/crypto/provider.h"
#include "cerver/crypto/random.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

// a token has the low byte of its period, its nonce, what is encrypted and its tag
#define QUIC_TOKEN_HEADER_SIZE				(sizeof (u8) + QUIC_NONCE_SIZE)

// the family, the port and the longest address
#define QUIC_TOKEN_ADDRESS_SIZE				19

#define QUIC_TOKEN_TIME_SIZE				8

#define QUIC_TOKEN_KEY_SIZE					16

// the key of the tokens changes each hour, the one before it is good for one minute more
#define QUIC_TOKEN_PERIOD					3600000000
#define QUIC_TOKEN_PERIOD_EXTRA				60000000
#define QUIC_TOKEN_PERIOD_MASK				0xff

// a client answers a Retry at once
#define QUIC_TOKEN_LIFE						10000000

#define QUIC_TOKEN_BYTE_BITS				8

static const char quic_token_label[] = "cerver quic retry";

u8 quic_secrets_init (QuicSecrets *secrets) {

	return cerver_crypto_random_bytes (secrets, sizeof (QuicSecrets)) ? 0 : 1;

}

void quic_secrets_end (QuicSecrets *secrets) {

	cerver_crypto_cleanse (secrets, sizeof (QuicSecrets));

}

static u8 quic_secrets_mac (
	const u8 *secret, const void *message, const size_t length, u8 *output, const size_t size
) {

	u8 retval = 1;

	u8 mac[CERVER_CRYPTO_MAC_SIZE_MAX];
	size_t mac_size = 0;
	if (
		cerver_crypto_provider_mac (
			CERVER_CRYPTO_SIGNATURE_HMAC_SHA256, secret, QUIC_SECRETS_SIZE, message, length, mac, &mac_size
		) && (size <= mac_size)
	) {
		(void) memcpy (output, mac, size);
		retval = 0;
	}

	cerver_crypto_cleanse (mac, sizeof (mac));

	return retval;

}

u8 quic_secrets_reset (const QuicSecrets *secrets, const QuicConnectionId *id, u8 token[QUIC_RESET_TOKEN_SIZE]) {

	return quic_secrets_mac (secrets->reset, id->bytes, id->length, token, QUIC_RESET_TOKEN_SIZE);

}

static void quic_token_address (const struct sockaddr_storage *address, u8 bytes[QUIC_TOKEN_ADDRESS_SIZE]) {

	(void) memset (bytes, 0, QUIC_TOKEN_ADDRESS_SIZE);

	bytes[0] = (u8) address->ss_family;
	if (address->ss_family == AF_INET) {
		const struct sockaddr_in *four = (const struct sockaddr_in *) address;
		(void) memcpy (bytes + 1, &four->sin_port, sizeof (four->sin_port));
		(void) memcpy (bytes + 1 + sizeof (four->sin_port), &four->sin_addr, sizeof (four->sin_addr));
	}

	else if (address->ss_family == AF_INET6) {
		const struct sockaddr_in6 *six = (const struct sockaddr_in6 *) address;
		(void) memcpy (bytes + 1, &six->sin6_port, sizeof (six->sin6_port));
		(void) memcpy (bytes + 1 + sizeof (six->sin6_port), &six->sin6_addr, sizeof (six->sin6_addr));
	}

}

u8 quic_secrets_hash (
	const QuicSecrets *secrets, const QuicConnectionId *id, const struct sockaddr_storage *peer, u64 *hash
) {

	u8 message[QUIC_TOKEN_ADDRESS_SIZE + QUIC_CONNECTION_ID_SIZE];
	quic_token_address (peer, message);
	(void) memcpy (message + QUIC_TOKEN_ADDRESS_SIZE, id->bytes, id->length);

	return quic_secrets_mac (
		secrets->table, message, QUIC_TOKEN_ADDRESS_SIZE + id->length, (u8 *) hash, sizeof (u64)
	);

}

// the context of a period: each thread makes the same key, without asking the others
static void *quic_token_aead (const QuicSecrets *secrets, const u64 period, const bool seal) {

	void *aead = NULL;

	u8 message[sizeof (quic_token_label) + sizeof (period)];
	(void) memcpy (message, quic_token_label, sizeof (quic_token_label));
	(void) memcpy (message + sizeof (quic_token_label), &period, sizeof (period));

	u8 key[QUIC_TOKEN_KEY_SIZE];
	if (!quic_secrets_mac (secrets->token, message, sizeof (message), key, sizeof (key))) {
		aead = quic_provider_aead_create (QUIC_CIPHER_AES_128_GCM, key, seal);
	}

	cerver_crypto_cleanse (key, sizeof (key));

	return aead;

}

static u8 quic_token_write_id (QuicWriter *writer, const QuicConnectionId *id) {

	return quic_writer_byte (writer, id->length) || quic_writer_put (writer, id->bytes, id->length);

}

static u8 quic_token_read_id (QuicReader *reader, QuicConnectionId *id) {

	u8 length = 0;
	const u8 *bytes = NULL;

	return quic_reader_byte (reader, &length) || quic_reader_take (reader, length, &bytes)
		|| quic_connection_id_set (id, bytes, length);

}

u8 quic_token_write (
	const QuicSecrets *secrets, const struct sockaddr_storage *peer,
	const QuicConnectionId *original, const QuicConnectionId *retry, const u64 now,
	u8 token[QUIC_TOKEN_SIZE_MAX], size_t *length
) {

	u8 retval = 1;

	const u64 period = now / QUIC_TOKEN_PERIOD;

	u8 address[QUIC_TOKEN_ADDRESS_SIZE];
	quic_token_address (peer, address);

	token[0] = (u8) (period & QUIC_TOKEN_PERIOD_MASK);

	QuicWriter writer;
	quic_writer_init (
		&writer, token + QUIC_TOKEN_HEADER_SIZE, QUIC_TOKEN_SIZE_MAX - QUIC_TOKEN_HEADER_SIZE - QUIC_TAG_SIZE
	);

	u8 failed = quic_writer_put (&writer, address, sizeof (address))
		|| quic_token_write_id (&writer, original) || quic_token_write_id (&writer, retry);
	for (size_t i = QUIC_TOKEN_TIME_SIZE; !failed && (i > 0); i--) {
		failed = quic_writer_byte (&writer, (u8) (now >> ((i - 1) * QUIC_TOKEN_BYTE_BITS)));
	}

	if (!failed && cerver_crypto_random_bytes (token + sizeof (u8), QUIC_NONCE_SIZE)) {
		void *aead = quic_token_aead (secrets, period, true);
		if (aead) {
			retval = quic_provider_aead_seal (
				aead, token + sizeof (u8), token, sizeof (u8), writer.data, writer.length, writer.data + writer.length
			);
			*length = QUIC_TOKEN_HEADER_SIZE + writer.length + QUIC_TAG_SIZE;
		}

		quic_provider_aead_delete (aead);
	}

	return retval;

}

// what a token says, once it is known that this side wrote it
static QuicTokenResult quic_token_check (
	const u8 *data, const size_t length, const struct sockaddr_storage *peer,
	const QuicConnectionId *destination, const u64 now, QuicConnectionId *original
) {

	u8 address[QUIC_TOKEN_ADDRESS_SIZE];
	quic_token_address (peer, address);

	QuicReader reader;
	quic_reader_init (&reader, data, length);

	const u8 *bytes = NULL;
	QuicConnectionId retry;
	bool valid = !quic_reader_take (&reader, sizeof (address), &bytes) && !memcmp (bytes, address, sizeof (address))
		&& !quic_token_read_id (&reader, original) && !quic_token_read_id (&reader, &retry)
		&& quic_connection_id_equal (&retry, destination);

	if (valid && !quic_reader_take (&reader, QUIC_TOKEN_TIME_SIZE, &bytes)) {
		u64 time = 0;
		for (size_t i = 0; i < QUIC_TOKEN_TIME_SIZE; i++) time = (time << QUIC_TOKEN_BYTE_BITS) | bytes[i];

		valid = (time <= now) && ((now - time) <= QUIC_TOKEN_LIFE);
	}

	else valid = false;

	return valid ? QUIC_TOKEN_RESULT_VALID : QUIC_TOKEN_RESULT_INVALID;

}

QuicTokenResult quic_token_read (
	const QuicSecrets *secrets, const u8 *token, const size_t length, const struct sockaddr_storage *peer,
	const QuicConnectionId *destination, const u64 now, QuicConnectionId *original
) {

	QuicTokenResult result = QUIC_TOKEN_RESULT_NONE;

	if ((length > (QUIC_TOKEN_HEADER_SIZE + QUIC_TAG_SIZE)) && (length <= QUIC_TOKEN_SIZE_MAX)) {
		u64 period = now / QUIC_TOKEN_PERIOD;
		bool known = (token[0] == (u8) (period & QUIC_TOKEN_PERIOD_MASK));

		if (!known && period && ((now % QUIC_TOKEN_PERIOD) < QUIC_TOKEN_PERIOD_EXTRA)) {
			period -= 1;
			known = (token[0] == (u8) (period & QUIC_TOKEN_PERIOD_MASK));
		}

		void *aead = known ? quic_token_aead (secrets, period, false) : NULL;
		if (aead) {
			// the datagram stays as it came
			u8 data[QUIC_TOKEN_SIZE_MAX];
			const size_t size = length - QUIC_TOKEN_HEADER_SIZE - QUIC_TAG_SIZE;
			(void) memcpy (data, token + QUIC_TOKEN_HEADER_SIZE, size);

			if (!quic_provider_aead_open (
				aead, token + sizeof (u8), token, sizeof (u8), data, size, token + length - QUIC_TAG_SIZE
			)) result = quic_token_check (data, size, peer, destination, now, original);
		}

		quic_provider_aead_delete (aead);
	}

	return result;

}
