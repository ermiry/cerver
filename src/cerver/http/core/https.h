/**
 * @file http/core/https.h
 * @internal
 * @brief What HTTP does with the TLS of the connection of a request: what the request knows of it, and the
 * certificate of its client that a route asks for.
 *
 * The transport of TLS is in http/core/connection.c: nothing here encrypts, decrypts or moves bytes.
 */
#ifndef _CERVER_HTTP_HTTPS_H_
#define _CERVER_HTTP_HTTPS_H_

#include <stdbool.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/internal.h"

#include "cerver/http/routes/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Tells a request what the TLS of its connection knows: a stream has the one of the connection that carries
 * it.
 *
 * @param[in,out] http_receive the receive of the request; a connection in the clear changes nothing
 * @threadsafety Only in the loop of the connection, that is the only one that uses its session. What it sets lives
 * as long as the connection, so the thread that handles the request reads it without a lock.
 */
CERVER_HIDDEN void http_receive_tls_request (HttpReceive *http_receive);

#ifdef __cplusplus
}
#endif

#endif
