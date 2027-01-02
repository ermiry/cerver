#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

// pieces of the bytes of a handshake in any order, against a model of them: each step is four bytes, what it does with
// the offset of a piece, and its length
// the byte of each offset is always the same one, so a byte in another place is seen

#define FUZZ_CRYPTO_STEP				4
#define FUZZ_CRYPTO_LIMIT				4096
#define FUZZ_CRYPTO_TOTAL				(1 << 15)
#define FUZZ_CRYPTO_PIECE				1024

#define FUZZ_CRYPTO_LEND_BIT			0x80
#define FUZZ_CRYPTO_RELEASE_BIT			0x40
#define FUZZ_CRYPTO_OFFSET_BITS			0x1F

static u8 fuzz_crypto_bytes[FUZZ_CRYPTO_TOTAL + FUZZ_CRYPTO_PIECE];

// the offsets that came
static bool fuzz_crypto_known[FUZZ_CRYPTO_TOTAL + FUZZ_CRYPTO_PIECE];

static void fuzz_crypto_check (const bool right) {

	if (!right) abort ();

}

static u8 fuzz_crypto_byte (const size_t offset) {

	return (u8) ((offset * 31) ^ (offset >> 8));

}

static void fuzz_crypto_compare (const u8 *bytes, const u64 offset, const size_t length) {

	for (size_t i = 0; i < length; i++) fuzz_crypto_check (bytes[i] == fuzz_crypto_byte ((size_t) offset + i));

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	for (size_t i = 0; i < sizeof (fuzz_crypto_bytes); i++) fuzz_crypto_bytes[i] = fuzz_crypto_byte (i);
	(void) memset (fuzz_crypto_known, 0, sizeof (fuzz_crypto_known));

	QuicCrypto crypto;
	(void) memset (&crypto, 0, sizeof (QuicCrypto));

	const u8 *lent = NULL;
	size_t lent_length = 0;
	u64 lent_offset = 0;

	bool failed = false;
	for (size_t i = 0; !failed && ((i + FUZZ_CRYPTO_STEP) <= size); i += FUZZ_CRYPTO_STEP) {
		const u8 *step = data + i;

		const size_t offset = (((size_t) (step[0] & FUZZ_CRYPTO_OFFSET_BITS)) << 8) | step[1];
		const size_t length = ((((size_t) step[2]) << 8) | step[3]) % FUZZ_CRYPTO_PIECE;

		// from the start, or from what was used
		const u64 at = (step[2] & 0x80) ? (crypto.read + offset) : offset;

		if ((at + length) <= FUZZ_CRYPTO_TOTAL) {
			const QuicError error = quic_crypto_receive (&crypto, at, fuzz_crypto_bytes + at, length, FUZZ_CRYPTO_LIMIT);
			failed = (error != QUIC_ERROR_NONE);

			if (!failed) (void) memset (fuzz_crypto_known + at, 1, length);
		}

		fuzz_crypto_check (quic_crypto_held (&crypto) <= FUZZ_CRYPTO_LIMIT);
		fuzz_crypto_check (crypto.ready <= quic_crypto_held (&crypto));
		fuzz_crypto_check (crypto.n_pieces <= QUIC_CRYPTO_PIECES_MAX);

		if (step[0] & FUZZ_CRYPTO_LEND_BIT) {
			if (!lent) {
				lent_offset = crypto.read;
				lent_length = quic_crypto_lend (&crypto, &lent);
			}
		}

		if (lent) fuzz_crypto_compare (lent, lent_offset, lent_length);

		if (step[0] & FUZZ_CRYPTO_RELEASE_BIT) {
			quic_crypto_release (&crypto);
			lent = NULL;
			lent_length = 0;
		}

		// what is ready ends exactly where the first offset that did not come is
		if (!failed) {
			size_t end = 0;
			while (fuzz_crypto_known[end]) end += 1;
			fuzz_crypto_check ((crypto.read + crypto.ready) == end);
			if (crypto.ready) fuzz_crypto_compare (crypto.bytes, crypto.read, crypto.ready);
		}
	}

	quic_crypto_end (&crypto);

	return 0;

}
