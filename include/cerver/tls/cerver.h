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
 * @brief TLS for every TCP cerver: CUSTOM, GAME, WEB, FILES and BALANCER.
 *
 * Every listener of a cerver with TLS uses it, unless the listener has a TLS of its own (cerver_listener_set_tls ())
 * or does not use it (cerver_listener_disable_tls ()); a listener never takes both. The handshake of a web cerver runs in the thread of its thpool
 * that receives the connection, or in its event loop with CERVER_HANDLER_TYPE_EVENTS (since 2.1b-23: the loop waits
 * for the records of the client in its poller, until the deadline of the handshake); the one of any other cerver in
 * a pool of its own, before its info packet is sent. When a web cerver with threads is full, a connection is closed
 * without its handshake; one with an event loop stops accepting at its limit of connections.
 * @{
 */

/**
 * @brief Sets the TLS of a cerver; the cerver takes the settings.
 *
 * The certificates, the keys and the settings are read and validated in cerver_start (), and an error stops it:
 * a certificate that expired, a key that does not match, a chain out of order or a name in two certificates.
 *
 * In a cerver that is not a web one, the actions of the events of a new connection run in a thread of the handshakes,
 * and cerver_teardown () waits for it without a limit: none of them can call it, they use cerver_shutdown ().
 *
 * @param[in,out] cerver a TCP cerver that has not started
 * @param[in] settings the settings, owned by the cerver even when it fails
 * @retval 0 the cerver uses TLS
 * @retval 1 a NULL argument, an UDP cerver or no memory
 * @since 2.1b-22 (with CERVER_HANDLER_TYPE_EVENTS since 2.1b-23)
 */
CERVER_EXPORT u8 cerver_set_tls (struct _Cerver *cerver, TlsSettings *settings);

/**
 * @brief Returns whether a cerver uses TLS.
 *
 * @param[in] cerver the cerver
 * @return true when it has TLS
 * @since 2.1b-22
 */
CERVER_EXPORT bool cerver_has_tls (const struct _Cerver *cerver);

/**
 * @brief Reads and validates the certificates and the settings again; the new connections use them, and the ones
 * that are alive end with the previous ones. When they fail, the previous ones are kept and the reason is logged.
 *
 * The TLS of the cerver and the ones of its listeners are reloaded, each one keeps its own when it fails. A key with a
 * password can not be read, nobody is asked for it.
 *
 * @param[in,out] cerver a cerver with TLS, or with a listener that has its own, that is running
 * @retval 0 the new certificates are in use
 * @retval 1 a cerver without any TLS, or at least one of them failed
 * @threadsafety Safe from any thread.
 * @since 2.1b-22
 */
CERVER_EXPORT u8 cerver_tls_reload (struct _Cerver *cerver);

/**
 * @brief Reloads the certificates when the process gets a signal, off by default.
 *
 * The signal only marks the reload, that the thread of the TLS of the cerver does. That thread takes it, and the
 * other ones of cerver block it, also the one of cerver_start () until it returns: send it to the process, with
 * kill ().
 *
 * @param[in,out] cerver a cerver with TLS that has not started
 * @param[in] signal_number the signal, like SIGHUP; 0 turns it off
 * @since 2.1b-22
 */
CERVER_EXPORT void cerver_tls_set_reload_signal (struct _Cerver *cerver, const int signal_number);

/**
 * @brief Reloads the certificates when their files change (inotify, Linux), off by default.
 *
 * The files of the authorities are watched too (tls_settings_set_ca ()): ca_file, and the ones of ca_path also when one
 * of them is removed.
 *
 * The folders of the files are watched, because a renewal replaces them with rename (); the reload waits until no
 * file changed for the debounce.
 *
 * @param[in,out] cerver a cerver with TLS that has not started
 * @param[in] enable true to watch
 * @param[in] debounce_milliseconds the wait, 0 uses #TLS_RELOAD_DEBOUNCE_MILLISECONDS_DEFAULT
 * @since 2.1b-22
 */
CERVER_EXPORT void cerver_tls_set_reload_watch (
	struct _Cerver *cerver, const bool enable, const unsigned int debounce_milliseconds
);

/**
 * @brief Copies the stats of TLS of a cerver.
 *
 * @param[in] cerver a cerver with TLS
 * @param[out] stats where they are copied
 * @retval 0 copied
 * @retval 1 a NULL argument or a cerver without TLS
 * @threadsafety Safe from any thread.
 * @since 2.1b-22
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
 * @{
 */

/**
 * @brief The choice of a listener, set with cerver_listener_set_tls () and cerver_listener_disable_tls ().
 *
 * @since 2.1b-30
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
 * @retval 1 a NULL argument, an UDP cerver, one that is running, a listener that does not exist or no memory
 * @since 2.1b-30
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
 * @retval 1 a NULL cerver, one that is running or a listener that does not exist
 * @since 2.1b-30
 */
CERVER_EXPORT u8 cerver_listener_disable_tls (struct _Cerver *cerver, const u32 listener_id);

/**
 * @brief Returns whether the connections of a listener use TLS, its own or the one of its cerver.
 *
 * @param[in] cerver the cerver
 * @param[in] listener_id the listener
 * @return true with TLS, false without it or for a listener that does not exist
 * @since 2.1b-30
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
 * @since 2.1b-30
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
 * @retval 1 the listener does not have its own TLS
 * @since 2.1b-30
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
 * @retval 1 the listener does not have its own TLS
 * @since 2.1b-30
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
