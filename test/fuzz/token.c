#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <netinet/in.h>
#include <sys/socket.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

// the bytes of a token that anyone can write, and one that is right with some of its bytes changed: only the one that
// this side wrote is valid

#define FUZZ_TOKEN_NOW					((u64) 5000000)
#define FUZZ_TOKEN_ID_SIZE				9

static void fuzz_token_check (const bool right) {

	if (!right) abort ();

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	static QuicSecrets secrets;
	(void) memset (&secrets, 7, sizeof (QuicSecrets));

	struct sockaddr_storage peer;
	(void) memset (&peer, 0, sizeof (struct sockaddr_storage));
	((struct sockaddr_in *) &peer)->sin_family = AF_INET;

	QuicConnectionId original;
	QuicConnectionId retry;
	(void) memset (&original, 1, sizeof (QuicConnectionId));
	(void) memset (&retry, 2, sizeof (QuicConnectionId));
	original.length = QUIC_CONNECTION_ID_SIZE;
	retry.length = FUZZ_TOKEN_ID_SIZE;

	QuicConnectionId found;
	fuzz_token_check (quic_token_read (
		&secrets, data, size, &peer, &retry, FUZZ_TOKEN_NOW, &found
	) != QUIC_TOKEN_RESULT_VALID);

	u8 token[QUIC_TOKEN_SIZE_MAX];
	size_t length = 0;
	if (!quic_token_write (&secrets, &peer, &original, &retry, FUZZ_TOKEN_NOW, token, &length)) {
		fuzz_token_check (length <= sizeof (token));

		bool changed = false;
		for (size_t i = 0; (i < size) && (i < length); i++) {
			token[i] ^= data[i];
			changed = changed || data[i];
		}

		const QuicTokenResult result = quic_token_read (&secrets, token, length, &peer, &retry, FUZZ_TOKEN_NOW, &found);
		fuzz_token_check ((result == QUIC_TOKEN_RESULT_VALID) == !changed);
		if (!changed) fuzz_token_check (quic_connection_id_equal (&found, &original));
	}

	return 0;

}
