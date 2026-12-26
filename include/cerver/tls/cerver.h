/**
 * @file cerver/tls/cerver.h
 * @brief TLS of a cerver: its settings, its reload without a restart and its stats.
 */

#ifndef _CERVER_TLS_CERVER_H_
#define _CERVER_TLS_CERVER_H_

#include <stdbool.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/tls/tls.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _CerverTls;

/**
 * @defgroup tls_cerver Cerver
 * @ingroup tls
 * @brief TLS for the web cervers, and for the CUSTOM and FILES ones with CERVER_HANDLER_TYPE_POLL or
 * CERVER_HANDLER_TYPE_THREADS.
 *
 * Every connection of a cerver with TLS uses it, unless its listener has its own or none (see
 * cerver_listener_set_tls () and cerver_listener_disable_tls ()). The handshake of a web cerver runs in its event
 * loops; the one of any other cerver in threads of its own, before its info packet is sent and before any code of
 * the application runs for the connection.
 *
 * A game cerver, whose lobbies read its connections, a load balancer and a cerver with admins do not serve TLS:
 * cerver_start () fails for them instead of serving their connections without it.
 *
 * The handshake of a web cerver chooses the protocol of a connection (ALPN), it is never guessed from its first
 * bytes: a cerver that serves HTTP/2 (cerver_http_set_http2 ()) offers `h2` before `http/1.1` when its settings have
 * no protocols of their own, and one that does not serve it never offers `h2`, whatever its settings say. HTTP/2 is
 * not chosen over a cipher of TLS 1.2 that it forbids (RFC 9113 section 9.2.2). A WebSocket whose upgrade came
 * through TLS goes on over the session of its request (`wss`).
 * @{
 */

/**
 * @brief Sets the TLS of a cerver; the cerver takes the settings.
 *
 * The certificates, the keys and the settings are read and validated in cerver_start (), and an error stops it:
 * a certificate that expired, a key that does not match, a chain out of order, a name in two certificates, or a
 * cerver that asks its clients for a certificate without the authorities that sign them.
 *
 * @param[in,out] cerver a TCP cerver that has not started
 * @param[in] settings the settings, owned by the cerver even when it fails
 * @retval 0 the cerver uses TLS
 * @retval 1 a NULL argument, an UDP cerver, a cerver that already started or no memory
 * @warning cerver_start () takes a copy of the settings, with the protocols of the cerver: the cerver and its
 * reloads use that copy, so a setter of the settings that is called after the start has no effect.
 * @warning It succeeds in any TCP cerver, but cerver_start () returns 1 without listening for a game cerver, a load
 * balancer, a cerver with admins, a web one without CERVER_HANDLER_TYPE_EVENTS and any other one with it.
 * @warning In a cerver that is not a web one, the application is told of a connection (its info packet,
 * CERVER_EVENT_CLIENT_CONNECTED) by a few threads after its handshake. Two or more callbacks can run at once: one
 * that does not support it needs its own lock. A callback that takes long holds the ones that follow, and a
 * connection that can not wait for its turn is closed and counted as TLS_FAILURE_REJECTED, also with
 * CERVER_OVERLOAD_POLICY_WAIT.
 * @warning cerver_teardown () waits for those callbacks, without a limit: none of them can call it.
 */
CERVER_EXPORT u8 cerver_set_tls (struct _Cerver *cerver, TlsSettings *settings);

/**
 * @brief Returns whether a cerver uses TLS.
 *
 * @param[in] cerver the cerver
 * @return true when it has TLS
 */
CERVER_EXPORT bool cerver_has_tls (const struct _Cerver *cerver);

/**
 * @brief Reads and validates the certificates again; the new connections use them, and the ones that are alive
 * end with the previous ones. When they fail, the previous ones are kept and the reason is logged.
 *
 * The files are read as they are when the reload runs, with the settings that the cerver had when it started.
 * The keys of the tickets that the cerver made in memory are kept, so the sessions of before are still resumed,
 * unless the authorities of the certificates of the clients changed or the cerver takes early data
 * (tls_settings_set_early_data ()), that does not resume the ones of TLS 1.3. TlsStats::reloads is added at the
 * end, when the new certificates already serve the new connections; a reload that failed is tried again by the
 * cerver, with a wait that grows, until one ends well.
 *
 * @param[in,out] cerver a cerver with TLS that is running
 * @retval 0 the new certificates of the cerver and of its listeners are in use
 * @retval 1 a cerver without TLS or whose TLS is not started, or the files of one of them failed: that one kept its
 * previous certificates, and the others have their new ones
 * @threadsafety Safe from any thread until cerver_set_tls (), cerver_listener_set_tls (),
 * cerver_listener_disable_tls (), cerver_teardown () or cerver_delete () of the cerver is called: it reads the TLS
 * of the cerver and of its listeners before anything else, and each of them can free one. Two reloads at once run
 * one after the other.
 * @warning The end of the cerver waits for the reloads that already run, before the timeout of its drain starts;
 * the thread of a reload is never cancelled (pthread_cancel ()), the end would wait for it forever.
 * @warning It blocks: it reads files and builds the contexts of the provider, and with OCSP stapling it asks the
 * responder, for #TLS_OCSP_REFRESH_SECONDS; what the name of the responder takes to resolve is not in them. It is
 * never called from an event loop nor from a handler.
 */
CERVER_EXPORT u8 cerver_tls_reload (struct _Cerver *cerver);

/**
 * @brief Reloads the certificates when the process gets a signal, off by default.
 *
 * The signal only marks the reload, that the thread of the TLS of the cerver does. The handler that the signal
 * had is set again when the last cerver that uses it ends.
 *
 * @param[in,out] cerver a cerver with TLS that has not started
 * @param[in] signal_number the signal, like SIGHUP; 0 turns it off
 */
CERVER_EXPORT void cerver_tls_set_reload_signal (struct _Cerver *cerver, const int signal_number);

/**
 * @brief Reloads the certificates when their files change (inotify), off by default.
 *
 * The folders of the certificates, of their keys, of the authorities and of the keys of the tickets are watched,
 * because a renewal replaces the files with rename (); the reload waits until no file changed for the debounce,
 * and never more than #TLS_RELOAD_DEBOUNCE_MILLISECONDS_MAX since the first change.
 *
 * @param[in,out] cerver a cerver with TLS that has not started
 * @param[in] enable true to watch
 * @param[in] debounce_milliseconds the wait, 0 uses #TLS_RELOAD_DEBOUNCE_MILLISECONDS_DEFAULT
 * @warning A folder that can not be watched stops cerver_start ().
 */
CERVER_EXPORT void cerver_tls_set_reload_watch (
	struct _Cerver *cerver, const bool enable, const unsigned int debounce_milliseconds
);

/**
 * @brief Copies the stats of TLS of a cerver.
 *
 * TlsStats::certificate_expiry_seconds is computed in the call, from the certificates that the cerver serves.
 *
 * @param[in] cerver a cerver with TLS
 * @param[out] stats where they are copied
 * @retval 0 copied
 * @retval 1 a NULL argument or a cerver without TLS
 * @threadsafety Safe from any thread.
 */
CERVER_EXPORT u8 cerver_tls_get_stats (const struct _Cerver *cerver, TlsStats *stats);

/** @} */

/**
 * @defgroup tls_listeners Listeners
 * @ingroup tls
 * @brief What each listener of a cerver does with TLS (see cerver_listener_add ()).
 *
 * A listener uses the TLS of its cerver by default. One with its own has its certificates, its mTLS, its reload and
 * its stats, and its sessions are never resumed in another listener, even when they share the keys of their tickets.
 * The certificates of every listener are validated in cerver_start (), and an error of one of them stops it.
 * #CERVER_LISTENER_MAIN is the listener of the port of the cerver.
 *
 * cerver_has_tls (), cerver_tls_get_stats (), cerver_tls_set_reload_signal () and cerver_tls_set_reload_watch ()
 * are only for the TLS of the cerver; cerver_tls_reload () reloads it and the ones of all its listeners.
 * @warning A listener with its own TLS does not reload with the signal nor with the watch of its cerver: set its
 * own, or its certificates stay until cerver_tls_reload ().
 * @warning The listeners that use the TLS of their cerver are the same one for the sessions: a session of one of
 * them is resumed in the others.
 * @warning The replicas of a cerver that share the keys of their tickets resume the sessions of a listener with its
 * own TLS by its id: they add their listeners in the same order.
 * @{
 */

/**
 * @brief The choice of a listener, set with cerver_listener_set_tls () and cerver_listener_disable_tls ().
 *
 * @since 3.0b-24
 */
typedef struct CerverListenerTls {

	/** @brief Its own TLS, NULL when it uses the one of its cerver. */
	struct _CerverTls *own;
	/** @brief The listener does not use TLS. */
	bool disabled;

} CerverListenerTls;

/**
 * @brief Sets the TLS of one listener, that does not use the one of its cerver anymore.
 *
 * @param[in,out] cerver a TCP cerver that has not started
 * @param[in] listener_id the listener
 * @param[in] settings the settings, owned by the cerver even when it fails
 * @retval 0 the listener uses its own TLS
 * @retval 1 a NULL argument, an UDP cerver, one that already started, a listener that does not exist or no memory
 * @since 3.0b-24
 */
CERVER_EXPORT u8 cerver_listener_set_tls (
	struct _Cerver *cerver, const u32 listener_id, TlsSettings *settings
);

/**
 * @brief The listener does not use TLS, even when its cerver does; a TLS of its own is deleted.
 *
 * @param[in,out] cerver a cerver that has not started
 * @param[in] listener_id the listener
 * @retval 0 the listener does not use TLS
 * @retval 1 a NULL cerver, one that already started or a listener that does not exist
 * @since 3.0b-24
 */
CERVER_EXPORT u8 cerver_listener_disable_tls (struct _Cerver *cerver, const u32 listener_id);

/**
 * @brief Returns whether the connections of a listener use TLS, its own or the one of its cerver.
 *
 * @param[in] cerver the cerver
 * @param[in] listener_id the listener
 * @return true with TLS, false without it or for a listener that does not exist
 * @since 3.0b-24
 */
CERVER_EXPORT bool cerver_listener_has_tls (const struct _Cerver *cerver, const u32 listener_id);

/**
 * @brief Copies the stats of the TLS that a listener uses; the listeners that use the one of their cerver share them.
 *
 * @param[in] cerver the cerver
 * @param[in] listener_id the listener
 * @param[out] stats where they are copied
 * @retval 0 copied
 * @retval 1 a NULL argument or a listener without TLS
 * @threadsafety Safe from any thread.
 * @since 3.0b-24
 */
CERVER_EXPORT u8 cerver_listener_tls_get_stats (
	const struct _Cerver *cerver, const u32 listener_id, TlsStats *stats
);

/**
 * @brief Works like cerver_tls_set_reload_signal () for the TLS of a listener.
 *
 * @param[in,out] cerver a cerver that has not started
 * @param[in] listener_id a listener with its own TLS
 * @param[in] signal_number the signal, like SIGHUP; 0 turns it off
 * @retval 0 set
 * @retval 1 the listener does not have its own TLS, or the cerver already started
 * @since 3.0b-24
 */
CERVER_EXPORT u8 cerver_listener_tls_set_reload_signal (
	struct _Cerver *cerver, const u32 listener_id, const int signal_number
);

/**
 * @brief Works like cerver_tls_set_reload_watch () for the TLS of a listener.
 *
 * @param[in,out] cerver a cerver that has not started
 * @param[in] listener_id a listener with its own TLS
 * @param[in] enable true to watch
 * @param[in] debounce_milliseconds the wait, 0 uses #TLS_RELOAD_DEBOUNCE_MILLISECONDS_DEFAULT
 * @retval 0 set
 * @retval 1 the listener does not have its own TLS, or the cerver already started
 * @since 3.0b-24
 */
CERVER_EXPORT u8 cerver_listener_tls_set_reload_watch (
	struct _Cerver *cerver, const u32 listener_id,
	const bool enable, const unsigned int debounce_milliseconds
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
