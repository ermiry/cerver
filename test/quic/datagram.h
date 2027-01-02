#ifndef _CERVER_TESTS_QUIC_DATAGRAM_H_
#define _CERVER_TESTS_QUIC_DATAGRAM_H_

#include <stddef.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/network/datagram.h"

#include "cerver/quic/internal.h"

// a datagram that comes from the address in use
static inline void quic_test_receive (QuicConnection *connection, u8 *bytes, const size_t length, const u64 now) {

	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.peer = connection->path->peer;
	datagram.local = connection->path->local;
	datagram.data = bytes;
	datagram.length = length;

	quic_connection_receive (connection, &datagram, now);

}

// returns the bytes of the next datagram, 0 without one
static inline size_t quic_test_send (QuicConnection *connection, u8 *bytes, const size_t size, const u64 now) {

	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = bytes;

	return quic_connection_send (connection, &datagram, size, now) ? datagram.length : 0;

}

#endif
