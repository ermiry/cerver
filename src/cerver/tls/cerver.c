#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libgen.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"
#include "cerver/core/cerver.h"
#include "cerver/core/internal.h"
#include "cerver/core/listener.h"
#include "cerver/handler/internal.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/http.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/internal.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

#include "cerver/tls/cerver.h"
#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

#include "cerver/utils/log.h"

// the TLS of the cervers and of their listeners whose eventfd a reload signal writes: 2^6
#define CERVER_TLS_SIGNAL_SLOTS				64

// what the logs and the sessions of a listener with its own TLS have after the ones of its cerver
#define CERVER_TLS_LABEL_FORMAT				" listener %u"
#define CERVER_TLS_SESSION_CONTEXT_FORMAT	"cerver-listener-%u"

// the events of the folders of the certificates that a renewal makes
#define CERVER_TLS_WATCH_EVENTS				(IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE)

// and the ones of the folder of the authorities, where a file that is removed is a change too
#define CERVER_TLS_WATCH_AUTHORITIES_EVENTS	(CERVER_TLS_WATCH_EVENTS | IN_DELETE | IN_MOVED_FROM)

// the bytes of the events of inotify that are read at once
#define CERVER_TLS_WATCH_BUFFER_SIZE		4096

// the milliseconds of a second
#define CERVER_TLS_MILLISECONDS_PER_SECOND	1000

// the name of the threads of the handshakes and of the maintenance
#define CERVER_TLS_HANDSHAKES_NAME			"tls"
#define CERVER_TLS_MAINTENANCE_NAME			"tls-maintenance"

// the protocols of a web cerver that serves HTTP/2, in the order in which it prefers them
#define CERVER_TLS_HTTP2_ALPN				HTTP2_ALPN_PROTOCOL ",http/1.1"
#define CERVER_TLS_ALPN_SEPARATOR			','

// a poll () of the maintenance that waits forever
#define CERVER_TLS_WAIT_FOREVER				(-1)

// wakes up the maintenance only for the time of the OCSP answers: a reload and the stop add 1 to its eventfd
#define CERVER_TLS_WAKE_OCSP				((u64) 1 << 32)

// the fds of the maintenance: its eventfd, and the one of inotify when it watches the files
#define CERVER_TLS_MAINTENANCE_FDS			2
#define CERVER_TLS_MAINTENANCE_WAKE_FDS		1

// the eventfds of the cervers that reload with a signal: the handler only writes them
static int cerver_tls_signal_fds[CERVER_TLS_SIGNAL_SLOTS] = {
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
};

#pragma region settings

static CerverTls *cerver_tls_create (TlsSettings *settings) {

	CerverTls *tls = (CerverTls *) calloc (1, sizeof (CerverTls));
	if (tls) {
		tls->settings = settings;
		tls->wake_fd = -1;
		tls->reload_debounce_milliseconds = TLS_RELOAD_DEBOUNCE_MILLISECONDS_DEFAULT;

		(void) pthread_mutex_init (&tls->mutex, NULL);
		(void) pthread_mutex_init (&tls->reload_mutex, NULL);
	}

	return tls;

}

void cerver_tls_delete (void *tls_ptr) {

	CerverTls *tls = (CerverTls *) tls_ptr;
	if (tls) {
		cerver_crypto_provider_tls_context_release (tls->context);
		tls_settings_delete (tls->settings);

		(void) pthread_mutex_destroy (&tls->mutex);
		(void) pthread_mutex_destroy (&tls->reload_mutex);

		free (tls);
	}

}

u8 cerver_set_tls (Cerver *cerver, TlsSettings *settings) {

	u8 retval = 1;

	const bool valid = cerver && settings && (cerver->protocol == PROTOCOL_TCP);

	CerverTls *tls = valid ? cerver_tls_create (settings) : NULL;
	if (tls) {
		cerver_tls_delete (cerver->tls);
		cerver->tls = tls;
		retval = 0;
	}

	else {
		tls_settings_delete (settings);
	}

	return retval;

}

bool cerver_has_tls (const Cerver *cerver) {

	return cerver && cerver->tls;

}

static u8 cerver_tls_reload_signal_set (CerverTls *tls, const int signal_number) {

	if (tls) tls->reload_signal = signal_number;

	return tls ? 0 : 1;

}

void cerver_tls_set_reload_signal (Cerver *cerver, const int signal_number) {

	if (cerver) (void) cerver_tls_reload_signal_set (cerver->tls, signal_number);

}

static u8 cerver_tls_reload_watch_set (
	CerverTls *tls, const bool enable, const unsigned int debounce_milliseconds
) {

	if (tls) {
		tls->reload_watch = enable;
		tls->reload_debounce_milliseconds = debounce_milliseconds ?
			debounce_milliseconds : TLS_RELOAD_DEBOUNCE_MILLISECONDS_DEFAULT;
	}

	return tls ? 0 : 1;

}

void cerver_tls_set_reload_watch (
	Cerver *cerver, const bool enable, const unsigned int debounce_milliseconds
) {

	if (cerver) (void) cerver_tls_reload_watch_set (cerver->tls, enable, debounce_milliseconds);

}

static u8 cerver_tls_stats_copy (const CerverTls *tls, TlsStats *stats) {

	const bool copies = tls && stats;
	if (copies) tls_counters_copy (&tls->counters, stats);

	return copies ? 0 : 1;

}

u8 cerver_tls_get_stats (const Cerver *cerver, TlsStats *stats) {

	return cerver ? cerver_tls_stats_copy (cerver->tls, stats) : 1;

}

#pragma endregion

#pragma region listeners

// the choice of a listener, NULL when the cerver does not have it
static CerverListenerTls *cerver_listener_tls_choice (const Cerver *cerver, const u32 listener_id) {

	if (listener_id == CERVER_LISTENER_MAIN) return (CerverListenerTls *) &cerver->listener_tls;

	CerverListener *listener = cerver_listener_with_id (cerver, listener_id);

	return listener ? &listener->tls : NULL;

}

CerverTls *cerver_listener_tls (const Cerver *cerver, const u32 listener_id) {

	const CerverListenerTls *choice = cerver_listener_tls_choice (cerver, listener_id);
	if (!choice || choice->disabled) return NULL;

	return choice->own ? choice->own : cerver->tls;

}

// the choice of a listener that can still change: the connections of a cerver that runs use its TLS
static CerverListenerTls *cerver_listener_tls_choice_get (const Cerver *cerver, const u32 listener_id) {

	return (cerver && !cerver_is_running (cerver)) ? cerver_listener_tls_choice (cerver, listener_id) : NULL;

}

// the TLS that belongs to a listener, NULL when it uses the one of its cerver
static CerverTls *cerver_listener_tls_own (const Cerver *cerver, const u32 listener_id) {

	const CerverListenerTls *choice = cerver ? cerver_listener_tls_choice (cerver, listener_id) : NULL;

	return choice ? choice->own : NULL;

}

// each action runs for every TLS, also after one of them failed
// returns 0 when all of them ended well, 1 when one failed
static u8 cerver_tls_each (Cerver *cerver, u8 (*action) (Cerver *cerver, CerverTls *tls)) {

	u8 errors = 0;

	if (cerver->tls) errors |= action (cerver, cerver->tls);

	const u32 n_listeners = cerver_get_n_listeners (cerver);
	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		CerverTls *own = cerver_listener_tls_own (cerver, id);
		if (own) errors |= action (cerver, own);
	}

	return errors;

}

// whether the cerver or one of its listeners has a TLS
static bool cerver_tls_any (const Cerver *cerver) {

	bool any = cerver_has_tls (cerver);

	const u32 n_listeners = cerver_get_n_listeners (cerver);
	for (u32 id = CERVER_LISTENER_MAIN; (id < n_listeners) && !any; id++) {
		any = (cerver_listener_tls_own (cerver, id) != NULL);
	}

	return any;

}

// the sessions of a listener with its own TLS are never resumed in another one:
// two listeners can share the keys of their tickets and ask for different certificates of their clients
static void cerver_listener_tls_identify (CerverTls *tls, const u32 listener_id) {

	(void) snprintf (tls->label, CERVER_TLS_LABEL_SIZE, CERVER_TLS_LABEL_FORMAT, listener_id);

	(void) snprintf (
		tls->settings->session_context, TLS_SESSION_CONTEXT_SIZE, CERVER_TLS_SESSION_CONTEXT_FORMAT, listener_id
	);

}

u8 cerver_listener_set_tls (Cerver *cerver, const u32 listener_id, TlsSettings *settings) {

	u8 retval = 1;

	CerverListenerTls *choice = (cerver && settings && (cerver->protocol == PROTOCOL_TCP)) ?
		cerver_listener_tls_choice_get (cerver, listener_id) : NULL;

	CerverTls *tls = choice ? cerver_tls_create (settings) : NULL;
	if (tls) {
		cerver_listener_tls_identify (tls, listener_id);

		cerver_tls_delete (choice->own);
		choice->own = tls;
		choice->disabled = false;

		retval = 0;
	}

	else {
		tls_settings_delete (settings);
	}

	return retval;

}

u8 cerver_listener_disable_tls (Cerver *cerver, const u32 listener_id) {

	CerverListenerTls *choice = cerver_listener_tls_choice_get (cerver, listener_id);
	if (choice) {
		cerver_tls_delete (choice->own);
		choice->own = NULL;
		choice->disabled = true;
	}

	return choice ? 0 : 1;

}

bool cerver_listener_has_tls (const Cerver *cerver, const u32 listener_id) {

	return cerver && cerver_listener_tls (cerver, listener_id);

}

u8 cerver_listener_tls_get_stats (const Cerver *cerver, const u32 listener_id, TlsStats *stats) {

	return cerver ? cerver_tls_stats_copy (cerver_listener_tls (cerver, listener_id), stats) : 1;

}

u8 cerver_listener_tls_set_reload_signal (Cerver *cerver, const u32 listener_id, const int signal_number) {

	return cerver_tls_reload_signal_set (cerver_listener_tls_own (cerver, listener_id), signal_number);

}

u8 cerver_listener_tls_set_reload_watch (
	Cerver *cerver, const u32 listener_id, const bool enable, const unsigned int debounce_milliseconds
) {

	return cerver_tls_reload_watch_set (
		cerver_listener_tls_own (cerver, listener_id), enable, debounce_milliseconds
	);

}

#pragma endregion

#pragma region context

// the context of the new connections, with a reference for the caller
static CryptoTlsContext *cerver_tls_context_get (CerverTls *tls) {

	(void) pthread_mutex_lock (&tls->mutex);
	CryptoTlsContext *context = cerver_crypto_provider_tls_context_reference (tls->context);
	(void) pthread_mutex_unlock (&tls->mutex);

	return context;

}

// the new context replaces the current one: the connections that are alive keep their reference to the previous one
// takes the reference of the caller, that can not use the context afterwards: another reload can release it
static void cerver_tls_context_set (CerverTls *tls, CryptoTlsContext *context) {

	const i64 expiry = cerver_crypto_provider_tls_context_expiry_seconds (context);

	(void) pthread_mutex_lock (&tls->mutex);
	CryptoTlsContext *previous = tls->context;
	tls->context = context;
	__atomic_store_n (&tls->counters.stats.certificate_expiry_seconds, expiry, __ATOMIC_RELAXED);
	(void) pthread_mutex_unlock (&tls->mutex);

	cerver_crypto_provider_tls_context_release (previous);

}

// whether a list of protocols separated by commas has one
static bool cerver_tls_alpn_has (const char *protocols, const char *protocol) {

	const size_t length = strlen (protocol);

	bool found = false;

	const char *start = protocols;
	while (start && !found) {
		const char *end = strchr (start, CERVER_TLS_ALPN_SEPARATOR);
		const size_t size = end ? (size_t) (end - start) : strlen (start);

		found = (size == length) && !memcmp (start, protocol, length);

		start = end ? (end + 1) : NULL;
	}

	return found;

}

// a web cerver that serves HTTP/2 offers it before HTTP/1.1 when it has no protocols of its own; one that does
// not serve it can not offer it: its connections would choose a protocol that the cerver does not speak
// returns true when the protocols of the cerver can be offered
static bool cerver_tls_alpn_prepare (const Cerver *cerver, CerverTls *tls) {

	bool retval = true;

	if (cerver->type == CERVER_TYPE_WEB) {
		const bool http2 = http_cerver_get_http2 ((const HttpCerver *) cerver->cerver_data);
		const char *protocols = tls->settings->alpn;

		if (http2 && !protocols) retval = !tls_settings_set_alpn (tls->settings, CERVER_TLS_HTTP2_ALPN);

		else if (!http2 && protocols && cerver_tls_alpn_has (protocols, HTTP2_ALPN_PROTOCOL)) {
			cerver_log_error (
				"Cerver %s%s TLS - its ALPN offers %s and the cerver does not serve HTTP/2: http_cerver_set_http2 ()",
				cerver->info->name, tls->label, HTTP2_ALPN_PROTOCOL
			);

			retval = false;
		}
	}

	return retval;

}

static CryptoTlsContext *cerver_tls_context_build (const Cerver *cerver, CerverTls *tls) {

	char error[TLS_ERROR_SIZE] = { 0 };

	if (!cerver_tls_alpn_prepare (cerver, tls)) return NULL;

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (
		tls->settings, true, cerver->type == CERVER_TYPE_WEB, error, sizeof (error)
	);

	if (!context) {
		cerver_log_error ("Cerver %s%s TLS - %s", cerver->info->name, tls->label, error);
	}

	return context;

}

// asks for the OCSP answers of a context, it can take the seconds of the responder; the next time is the one of the
// current context: another one that a reload replaced meanwhile does not move it
static void cerver_tls_ocsp_refresh (CerverTls *tls, CryptoTlsContext *context) {

	time_t next = 0;
	const u8 result = cerver_crypto_provider_tls_context_refresh_ocsp (context, &next);

	(void) pthread_mutex_lock (&tls->mutex);

	if (tls->context == context) {
		tls->ocsp_at = next ? (time (NULL) + next) : 0;

		// the maintenance waits again, until the new time
		const u64 wake = CERVER_TLS_WAKE_OCSP;
		if (tls->wake_fd >= 0) (void) !write (tls->wake_fd, &wake, sizeof (wake));
	}

	(void) pthread_mutex_unlock (&tls->mutex);

	if (!result) tls_counter_add (&tls->counters.stats.ocsp_refreshes, 1);
	else if (result == 1) tls_counter_add (&tls->counters.stats.ocsp_failures, 1);

}

static time_t cerver_tls_ocsp_at_get (CerverTls *tls) {

	(void) pthread_mutex_lock (&tls->mutex);
	const time_t at = tls->ocsp_at;
	(void) pthread_mutex_unlock (&tls->mutex);

	return at;

}

static void cerver_tls_ocsp_at_set (CerverTls *tls, const time_t at) {

	(void) pthread_mutex_lock (&tls->mutex);
	tls->ocsp_at = at;
	(void) pthread_mutex_unlock (&tls->mutex);

}

// reads the files and gives the new certificates to the new connections, one reload at a time
// returns the new context with a reference for the caller, NULL when the previous certificates were kept
static CryptoTlsContext *cerver_tls_context_replace (const Cerver *cerver, CerverTls *tls) {

	(void) pthread_mutex_lock (&tls->reload_mutex);

	CryptoTlsContext *context = cerver_tls_context_build (cerver, tls);
	if (context) cerver_tls_context_set (tls, cerver_crypto_provider_tls_context_reference (context));
	else tls_counter_add (&tls->counters.stats.reload_failures, 1);

	// at the end: who sees it counted can replace the files, the reload does not read them anymore
	tls_counter_add (&tls->counters.stats.reloads, 1);

	(void) pthread_mutex_unlock (&tls->reload_mutex);

	return context;

}

// returns 0 on success, 1 when the previous certificates were kept
static u8 cerver_tls_context_reload (Cerver *cerver, CerverTls *tls) {

	CryptoTlsContext *context = cerver_tls_context_replace (cerver, tls);
	if (context) {
		// without the mutex: another reload does not wait for the responder
		if (tls->settings->ocsp_stapling) cerver_tls_ocsp_refresh (tls, context);
		cerver_crypto_provider_tls_context_release (context);

		cerver_log_success ("Cerver %s%s reloaded its certificates", cerver->info->name, tls->label);
	}

	else {
		cerver_log_warning ("Cerver %s%s kept its previous certificates", cerver->info->name, tls->label);
	}

	return context ? 0 : 1;

}

u8 cerver_tls_reload (Cerver *cerver) {

	return cerver_tls_any (cerver) ? cerver_tls_each (cerver, cerver_tls_context_reload) : 1;

}

#pragma endregion

#pragma region connections

CerverTls *cerver_connection_tls (const Cerver *cerver, const Connection *connection) {

	return cerver_listener_tls (cerver, connection_get_listener (connection));

}

bool cerver_tls_attach (CerverTls *tls, Socket *socket) {

	CryptoTlsContext *context = cerver_tls_context_get (tls);
	TlsConnection *connection = context ? tls_connection_create (
		context, socket->sock_fd, true, tls->settings->ktls, NULL, NULL, &tls->counters
	) : NULL;

	cerver_crypto_provider_tls_context_release (context);

	if (connection) socket->tls = connection;
	else tls_counter_add (&tls->counters.stats.failures[TLS_FAILURE_MEMORY], 1);

	return (connection != NULL);

}

unsigned int cerver_tls_handshake_timeout (const CerverTls *tls) {

	return tls->settings->handshake_timeout_milliseconds;

}

bool cerver_tls_accept (CerverTls *tls, Socket *socket) {

	bool retval = false;

	if (socket->tls) {
		retval = socket->tls->established;
	}

	else if (cerver_tls_attach (tls, socket)) {
		retval = (tls_connection_handshake (socket->tls, cerver_tls_handshake_timeout (tls)) == TLS_FAILURE_NONE);
	}

	return retval;

}

// the job of a handshake of a cerver that is not a web one
typedef struct CerverTlsHandshake {

	Cerver *cerver;
	CerverTls *tls;
	Connection *connection;

} CerverTlsHandshake;

static void cerver_tls_handshake_work (void *handshake_ptr) {

	CerverTlsHandshake *handshake = (CerverTlsHandshake *) handshake_ptr;

	if (cerver_tls_accept (handshake->tls, handshake->connection->socket)) {
		cerver_register_new_connection_ready (handshake->cerver, handshake->connection);
	}

	else {
		connection_drop (handshake->cerver, handshake->connection);
	}

	free (handshake);

}

// a handshake that never ran because the cerver stopped
static void cerver_tls_handshake_reject (void *handshake_ptr) {

	CerverTlsHandshake *handshake = (CerverTlsHandshake *) handshake_ptr;

	cerver_tls_reject (handshake->tls);
	connection_drop (handshake->cerver, handshake->connection);

	free (handshake);

}

u8 cerver_tls_dispatch (Cerver *cerver, CerverTls *tls, Connection *connection) {

	u8 retval = 1;

	CerverTlsHandshake *handshake = (CerverTlsHandshake *) malloc (sizeof (CerverTlsHandshake));
	if (handshake) {
		handshake->cerver = cerver;
		handshake->tls = tls;
		handshake->connection = connection;

		if (!thpool_add_work_with_reject (
			tls->handshakes, cerver_tls_handshake_work, cerver_tls_handshake_reject, handshake
		)) {
			retval = 0;
		}

		else {
			free (handshake);
		}
	}

	if (retval) cerver_tls_reject (tls);

	return retval;

}

void cerver_tls_reject (CerverTls *tls) {

	tls_counter_add (&tls->counters.stats.failures[TLS_FAILURE_REJECTED], 1);

}

#pragma endregion

#pragma region signal

static void cerver_tls_signal_handler (int signal_number) {

	(void) signal_number;

	const int saved = errno;

	const u64 one = 1;
	for (unsigned int index = 0; index < CERVER_TLS_SIGNAL_SLOTS; index++) {
		const int fd = __atomic_load_n (&cerver_tls_signal_fds[index], __ATOMIC_ACQUIRE);
		if (fd >= 0) (void) !write (fd, &one, sizeof (one));
	}

	errno = saved;

}

static bool cerver_tls_signal_register (const int fd, const int signal_number) {

	bool registered = false;

	for (unsigned int index = 0; !registered && (index < CERVER_TLS_SIGNAL_SLOTS); index++) {
		int expected = -1;
		registered = __atomic_compare_exchange_n (
			&cerver_tls_signal_fds[index], &expected, fd, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		);
	}

	if (registered) {
		struct sigaction action;
		(void) memset (&action, 0, sizeof (struct sigaction));
		action.sa_handler = cerver_tls_signal_handler;
		action.sa_flags = SA_RESTART;
		(void) sigemptyset (&action.sa_mask);

		registered = !sigaction (signal_number, &action, NULL);

		// the threads of cerver never take the signal, the thread of the application does
		thread_signal_block_add (signal_number);
	}

	return registered;

}

// SA_RESTART does not restart a poll (): the signal would interrupt the wait of the thread of cerver_start (), that
// stops the cerver, so only the thread of the maintenance and the ones of the application take it
static void cerver_tls_signal_block (CerverTls *tls) {

	sigset_t blocked;
	sigset_t previous;
	(void) sigemptyset (&blocked);
	(void) sigemptyset (&previous);
	(void) sigaddset (&blocked, tls->reload_signal);

	tls->reload_signal_blocked = !pthread_sigmask (SIG_BLOCK, &blocked, &previous)
		&& !sigismember (&previous, tls->reload_signal);

}

static void cerver_tls_signal_unblock (const CerverTls *tls) {

	sigset_t blocked;
	(void) sigemptyset (&blocked);
	(void) sigaddset (&blocked, tls->reload_signal);

	(void) pthread_sigmask (SIG_UNBLOCK, &blocked, NULL);

}

static void cerver_tls_signal_unregister (const int fd) {

	for (unsigned int index = 0; index < CERVER_TLS_SIGNAL_SLOTS; index++) {
		int expected = fd;
		(void) __atomic_compare_exchange_n (
			&cerver_tls_signal_fds[index], &expected, -1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		);
	}

}

#pragma endregion

#pragma region watch

// a file is watched in its folder, a renewal replaces it with rename ()
static void cerver_tls_watch_file (const int fd, const char *path) {

	char *copy = path ? strdup (path) : NULL;
	if (copy) {
		(void) inotify_add_watch (fd, dirname (copy), CERVER_TLS_WATCH_EVENTS);
		free (copy);
	}

}

// the files of the certificates, of the keys and of the authorities
static int cerver_tls_watch_create (const TlsSettings *settings) {

	int fd = inotify_init1 (IN_NONBLOCK | IN_CLOEXEC);

	for (size_t index = 0; (fd >= 0) && (index < settings->n_certificates); index++) {
		const TlsCertificatePaths *paths = &settings->certificates[index];
		const char *files[] = { paths->chain, paths->key };

		for (unsigned int file = 0; file < (sizeof (files) / sizeof (files[0])); file++) {
			if (!tls_settings_key_is_uri (files[file])) cerver_tls_watch_file (fd, files[file]);
		}
	}

	if (fd >= 0) {
		cerver_tls_watch_file (fd, settings->ca_file);

		// the last one: its events replace the ones of the same folder
		if (settings->ca_path) {
			(void) inotify_add_watch (fd, settings->ca_path, CERVER_TLS_WATCH_AUTHORITIES_EVENTS);
		}
	}

	return fd;

}

// reads the events, returns true when something changed
static bool cerver_tls_watch_drain (const int fd) {

	bool changed = false;

	char buffer[CERVER_TLS_WATCH_BUFFER_SIZE] __attribute__ ((aligned (__alignof__ (struct inotify_event))));
	while (read (fd, buffer, sizeof (buffer)) > 0) changed = true;

	return changed;

}

#pragma endregion

#pragma region maintenance

// what the thread of the maintenance waits for: the stop, a reload, a change of the files and the next OCSP
typedef struct CerverTlsMaintenance {

	Cerver *cerver;
	CerverTls *tls;
	int watch_fd;
	bool reload_pending;
	struct timespec reload_at;

} CerverTlsMaintenance;

static i64 cerver_tls_now_milliseconds (void) {

	struct timespec now;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((i64) now.tv_sec * CERVER_TLS_MILLISECONDS_PER_SECOND) + (now.tv_nsec / (SOCKET_NANOSECONDS_PER_MILLISECOND));

}

// the milliseconds until the next thing that the maintenance does
static int cerver_tls_maintenance_timeout (const CerverTlsMaintenance *maintenance) {

	bool waits = false;
	i64 timeout = 0;

	if (maintenance->reload_pending) {
		const i64 at = ((i64) maintenance->reload_at.tv_sec * CERVER_TLS_MILLISECONDS_PER_SECOND)
			+ (maintenance->reload_at.tv_nsec / SOCKET_NANOSECONDS_PER_MILLISECOND);
		timeout = at - cerver_tls_now_milliseconds ();
		waits = true;
	}

	const time_t ocsp_at = cerver_tls_ocsp_at_get (maintenance->tls);
	if (ocsp_at) {
		const i64 ocsp = ((i64) (ocsp_at - time (NULL))) * CERVER_TLS_MILLISECONDS_PER_SECOND;
		if (!waits || (ocsp < timeout)) timeout = ocsp;
		waits = true;
	}

	if (timeout < 0) timeout = 0;
	if (timeout > INT_MAX) timeout = INT_MAX;

	return waits ? (int) timeout : CERVER_TLS_WAIT_FOREVER;

}

static void cerver_tls_maintenance_ocsp (CerverTls *tls) {

	// a reload that replaces the context meanwhile asks for its own answers, and sets their next time
	cerver_tls_ocsp_at_set (tls, 0);

	CryptoTlsContext *context = cerver_tls_context_get (tls);
	cerver_tls_ocsp_refresh (tls, context);
	cerver_crypto_provider_tls_context_release (context);

}

// a change of the files waits for the debounce, so both the certificate and the key are there
static void cerver_tls_maintenance_schedule_reload (CerverTlsMaintenance *maintenance) {

	maintenance->reload_pending = true;
	socket_deadline_create_milliseconds (
		&maintenance->reload_at, maintenance->tls->reload_debounce_milliseconds
	);

}

static void cerver_tls_maintenance_due (CerverTlsMaintenance *maintenance) {

	if (maintenance->reload_pending && !socket_deadline_remaining (&maintenance->reload_at)) {
		maintenance->reload_pending = false;
		(void) cerver_tls_context_reload (maintenance->cerver, maintenance->tls);
	}

	const time_t ocsp_at = cerver_tls_ocsp_at_get (maintenance->tls);
	if (ocsp_at && (time (NULL) >= ocsp_at)) cerver_tls_maintenance_ocsp (maintenance->tls);

}

static void cerver_tls_maintenance_events (CerverTlsMaintenance *maintenance, const struct pollfd *fds) {

	CerverTls *tls = maintenance->tls;

	if (fds[0].revents & POLLIN) {
		u64 value = 0;
		(void) !read (tls->wake_fd, &value, sizeof (value));

		// a signal reloads at once
		if ((value % CERVER_TLS_WAKE_OCSP) && !__atomic_load_n (&tls->stopping, __ATOMIC_ACQUIRE)) {
			(void) cerver_tls_context_reload (maintenance->cerver, tls);
		}
	}

	if ((maintenance->watch_fd >= 0) && (fds[1].revents & POLLIN) && cerver_tls_watch_drain (maintenance->watch_fd)) {
		cerver_tls_maintenance_schedule_reload (maintenance);
	}

}

static void *cerver_tls_maintenance_thread (void *maintenance_ptr) {

	CerverTlsMaintenance *maintenance = (CerverTlsMaintenance *) maintenance_ptr;
	CerverTls *tls = maintenance->tls;

	(void) cerver_thread_enter (maintenance->cerver);

	if (tls->reload_signal) cerver_tls_signal_unblock (tls);

	while (!__atomic_load_n (&tls->stopping, __ATOMIC_ACQUIRE)) {
		struct pollfd fds[CERVER_TLS_MAINTENANCE_FDS] = {
			{ tls->wake_fd, POLLIN, 0 },
			{ maintenance->watch_fd, POLLIN, 0 }
		};

		// without the watch only the eventfd is waited
		const nfds_t n_fds = (maintenance->watch_fd >= 0) ? CERVER_TLS_MAINTENANCE_FDS : CERVER_TLS_MAINTENANCE_WAKE_FDS;
		const int ready = poll (fds, n_fds, cerver_tls_maintenance_timeout (maintenance));

		if (ready > 0) cerver_tls_maintenance_events (maintenance, fds);

		if (!__atomic_load_n (&tls->stopping, __ATOMIC_ACQUIRE)) cerver_tls_maintenance_due (maintenance);
	}

	if (maintenance->watch_fd >= 0) (void) close (maintenance->watch_fd);
	free (maintenance);

	return NULL;

}

static bool cerver_tls_maintenance_needed (const CerverTls *tls) {

	return tls->reload_signal || tls->reload_watch || tls->settings->ocsp_stapling;

}

static u8 cerver_tls_maintenance_start (Cerver *cerver, CerverTls *tls) {

	u8 retval = 1;

	CerverTlsMaintenance *maintenance = (CerverTlsMaintenance *) calloc (1, sizeof (CerverTlsMaintenance));
	tls->wake_fd = maintenance ? eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC) : -1;

	if (tls->wake_fd >= 0) {
		maintenance->cerver = cerver;
		maintenance->tls = tls;
		maintenance->watch_fd = tls->reload_watch ? cerver_tls_watch_create (tls->settings) : -1;

		// the first OCSP answer is asked for at once by the thread: a responder that does not answer never holds the
		// start, and the first handshakes go without a staple
		cerver_tls_ocsp_at_set (tls, tls->settings->ocsp_stapling ? time (NULL) : 0);

		if (tls->reload_signal && !cerver_tls_signal_register (tls->wake_fd, tls->reload_signal)) {
			cerver_log_warning ("Cerver %s%s TLS - the reload signal could not be set", cerver->info->name, tls->label);
		}

		if (!thread_create_joinable (&tls->maintenance, cerver_tls_maintenance_thread, maintenance)) {
			tls->maintenance_running = true;
			retval = 0;

			if (tls->reload_signal) cerver_tls_signal_block (tls);
		}
	}

	if (retval) {
		if (maintenance && (tls->wake_fd >= 0) && (maintenance->watch_fd >= 0)) (void) close (maintenance->watch_fd);
		free (maintenance);
	}

	return retval;

}

static void cerver_tls_maintenance_stop (CerverTls *tls) {

	if (tls->wake_fd >= 0) {
		cerver_tls_signal_unregister (tls->wake_fd);

		__atomic_store_n (&tls->stopping, true, __ATOMIC_RELEASE);

		const u64 one = 1;
		(void) !write (tls->wake_fd, &one, sizeof (one));

		if (tls->maintenance_running) (void) pthread_join (tls->maintenance, NULL);
		tls->maintenance_running = false;

		// a reload of the application can still end, and it wakes up the maintenance
		(void) pthread_mutex_lock (&tls->mutex);
		(void) close (tls->wake_fd);
		tls->wake_fd = -1;
		(void) pthread_mutex_unlock (&tls->mutex);
	}

}

#pragma endregion

#pragma region lifecycle

static u8 cerver_tls_handshakes_start (const Cerver *cerver, CerverTls *tls) {

	u8 retval = 0;

	// a web cerver runs its handshakes in the threads that receive
	if (cerver->type != CERVER_TYPE_WEB) {
		tls->handshakes = thpool_create (tls->settings->handshake_threads);
		if (tls->handshakes) thpool_set_name (tls->handshakes, CERVER_TLS_HANDSHAKES_NAME);

		retval = !tls->handshakes || thpool_init_of (tls->handshakes, cerver);
	}

	return retval;

}

static u8 cerver_tls_context_start (Cerver *cerver, CerverTls *tls) {

	u8 retval = 1;

	CryptoTlsContext *context = cerver_tls_context_build (cerver, tls);
	if (context) {
		cerver_tls_context_set (tls, context);

		retval = cerver_tls_handshakes_start (cerver, tls);
		if (!retval && cerver_tls_maintenance_needed (tls)) retval = cerver_tls_maintenance_start (cerver, tls);
	}

	return retval;

}

u8 cerver_tls_start (Cerver *cerver) {

	return cerver_tls_each (cerver, cerver_tls_context_start);

}

static u8 cerver_tls_context_signal_restore (Cerver *cerver, CerverTls *tls) {

	(void) cerver;

	if (tls->reload_signal_blocked) cerver_tls_signal_unblock (tls);
	tls->reload_signal_blocked = false;

	return 0;

}

void cerver_tls_signals_restore (Cerver *cerver) {

	(void) cerver_tls_each (cerver, cerver_tls_context_signal_restore);

}

static u8 cerver_tls_context_end (Cerver *cerver, CerverTls *tls) {

	(void) cerver;

	cerver_tls_maintenance_stop (tls);

	// the handshakes that wait drop their connections, the ones that run end with their deadline
	if (tls->handshakes) {
		(void) thpool_drain (tls->handshakes, false, THPOOL_DRAIN_TIMEOUT_NONE);
		thpool_destroy (tls->handshakes);
		tls->handshakes = NULL;
	}

	return 0;

}

void cerver_tls_end (Cerver *cerver) {

	(void) cerver_tls_each (cerver, cerver_tls_context_end);

}

#pragma endregion
