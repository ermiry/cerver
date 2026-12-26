/**
 * @file network/internal.h
 * @internal
 * @brief What the UDP peers share with the clients, never exported by libcerver.so.
 */

#ifndef _CERVER_NETWORK_INTERNAL_H_
#define _CERVER_NETWORK_INTERNAL_H_

#include <stdbool.h>

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _Client;

/**
 * @internal
 * @brief Asks the receive loop of an UDP cerver to remove every peer of a client, that is deleted with the last one.
 *
 * Only that thread changes the peers, and it can be using the client: it removes them after the datagram that it
 * handles, or when its poll ends.
 *
 * @param[in,out] cerver the cerver
 * @param[in,out] client the client
 * @return true if they will be removed, false when the client is not the one of a peer
 * @threadsafety Safe from any thread.
 */
CERVER_HIDDEN bool udp_client_drop (struct _Cerver *cerver, struct _Client *client);

#ifdef __cplusplus
}
#endif

#endif
