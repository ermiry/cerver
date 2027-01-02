#ifndef _CERVER_TESTS_QUIC_SIDE_H_
#define _CERVER_TESTS_QUIC_SIDE_H_

#include <stdbool.h>
#include <stddef.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/quic/internal.h"

#include "../tls/tls.h"

#define QUIC_TEST_SERVER_NAME			"localhost"
#define QUIC_TEST_DESTINATION			"localhost:443"
#define QUIC_TEST_ALPN					"h3"
#define QUIC_TEST_ID_LENGTH				8
#define QUIC_TEST_DATA					262144
#define QUIC_TEST_STREAMS				10

// the settings of a cerver with the certificate of the tests, and the ones of a client that trusts it
extern TlsSettings *quic_test_server_settings (const TestCertificates *certificates);

extern TlsSettings *quic_test_client_settings (const TestCertificates *certificates);

extern CryptoTlsContext *quic_test_context (TlsSettings *settings, const bool server);

// a client without its peer, or the server of a client; original is the first id that the server thinks that the client
// chose, NULL for the right one
extern QuicConnection *quic_test_side (
	CryptoTlsContext *context, const QuicConnection *client, const QuicConnectionId *original
);

// the same with the source and the destination of the first packet of a client, both NULL for a client
extern QuicConnection *quic_test_side_of (
	CryptoTlsContext *context, const QuicConnectionId *peer, const QuicConnectionId *original
);

// the tag of a Retry, with OpenSSL and not with the code of cerver
extern void quic_test_retry_tag (
	const QuicConnectionId *original, const u8 *retry, const size_t length, u8 tag[QUIC_TAG_SIZE]
);

#endif
