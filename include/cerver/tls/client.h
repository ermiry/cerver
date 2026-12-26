/**
 * @file cerver/tls/client.h
 * @brief TLS of a client: every TCP connection of the client runs its handshake after its connect ().
 */

#ifndef _CERVER_TLS_CLIENT_H_
#define _CERVER_TLS_CLIENT_H_

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/tls/tls.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Client;

/**
 * @defgroup tls_client Client
 * @ingroup tls
 * @brief TLS for the TCP connections of a client.
 *
 * The client asks for the host of each connection with SNI (or for the name of tls_settings_set_server_name ()),
 * and verifies the certificate of its cerver against the store of the system or the authorities of
 * tls_settings_set_ca (), with its name in the subject alternative name (RFC 9525); the verification is never off.
 * The sessions are kept by their destination and resumed in the next connections.
 *
 * A handshake that fails is a connect () that fails: the next address of the host is tried, and then the backoff
 * of the connection goes on, until connection_set_max_sleep (). Once it was started, one with
 * connection_set_attempt_reconnect () tries again without an end, also when the certificate of its cerver never
 * verifies. The client of a load balancer does not support TLS.
 *
 * Nothing of a TCP connection is sent nor read in the clear, and a send while the handshake runs fails at once. Once
 * a connection connects for a client with TLS it never connects without it, and nothing takes that back: when it is
 * taken out of its client (client_connection_remove (), client_connection_unregister ()), its thread still connects
 * again with the TLS of that client, and a new connect () fails until it belongs to a client with TLS. The client has
 * to outlive that thread and every connect () that is running. Its client_teardown () does not wake up the thread of
 * a connection that is not its own anymore: it waits for the end of its handshake, or of its wait before the next
 * attempt. The UDP connections have no TLS.
 *
 * Each address can take the timeout of the handshake (tls_settings_set_handshake_timeout_milliseconds ()) besides
 * the one of connection_set_connect_timeout (). client_teardown () stops the handshake of a first connect.
 *
 * With TLS 1.3 a cerver verifies the certificate of the client after the handshake of the client ended: when it is
 * refused, client_connect () has already returned 0 and the first read fails.
 * @{
 */

/**
 * @brief Sets the TLS of the TCP connections of a client; the client takes the settings.
 *
 * @param[in,out] client the client
 * @param[in] settings the settings, owned by the client even when it fails
 * @retval 0 the next connections use TLS
 * @retval 1 a NULL argument, no memory, or a client that already has TLS and connections
 * @note Call it before the client connects: a connection that is already connected stays as it is until it
 * connects again. The stats and the sessions of a TLS that is replaced are gone. An attempt to connect that is running,
 * of a connection that was taken out of the client, ends with the TLS that it started with.
 * @threadsafety Safe while a connection that was taken out of the client connects.
 * @since 3.0b-28
 */
CERVER_EXPORT u8 client_set_tls (struct _Client *client, TlsSettings *settings);

/**
 * @brief Copies the stats of TLS of a client.
 *
 * @param[in] client a client with TLS
 * @param[out] stats where they are copied
 * @retval 0 copied
 * @retval 1 a NULL argument or a client without TLS
 * @threadsafety Safe from any thread.
 * @since 3.0b-28
 */
CERVER_EXPORT u8 client_tls_get_stats (const struct _Client *client, TlsStats *stats);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
