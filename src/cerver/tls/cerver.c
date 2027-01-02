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
#include "cerver/core/cerver.h"
#include "cerver/core/internal.h"
#include "cerver/core/listener.h"
#include "cerver/network/network.h"

#include "cerver/http/core/http.h"
#include "cerver/http/http2/http2.h"

#include "cerver/threads/thread.h"

#include "cerver/tls/cerver.h"
#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

#include "cerver/utils/log.h"

// what does not work with TLS yet, as the error of a start tells it
#define CERVER_TLS_UNSUPPORTED_GAME			"a game cerver: its lobbies do not read connections with TLS"
#define CERVER_TLS_UNSUPPORTED_BALANCER		"a load balancer: its routes do not read connections with TLS"
#define CERVER_TLS_UNSUPPORTED_ADMIN		"a cerver with an admin cerver: its admins do not connect with TLS"
#define CERVER_TLS_UNSUPPORTED_WEB			"a web cerver without CERVER_HANDLER_TYPE_EVENTS"
#define CERVER_TLS_UNSUPPORTED_EVENTS		"a cerver with CERVER_HANDLER_TYPE_EVENTS that is not a web one"

// the TLS of the cervers and of their listeners whose eventfd a reload signal writes: 2^6
#define CERVER_TLS_SIGNAL_SLOTS				64

// a slot has its signal over the bits of its fd, so the handler reads the two of them at once; 0 is a free one
#define CERVER_TLS_SIGNAL_SHIFT				32

// what the logs and the sessions of a listener with its own TLS have
#define CERVER_TLS_LABEL_FORMAT				" listener %u"
#define CERVER_TLS_SESSION_CONTEXT_FORMAT	"cerver-listener-%u"

// what separates the protocols of a handshake (ALPN) in the settings, and the ones of a web cerver that serves
// HTTP/2, in the order in which it prefers them
#define CERVER_TLS_ALPN_SEPARATOR			','
#define CERVER_TLS_ALPN_WEB_HTTP2			TLS_ALPN_HTTP2 ",http/1.1"

// the signals that reload the TLS of a cerver of the process, each with the handler that it had: 2^3
#define CERVER_TLS_SIGNALS_MAX				8

// the events of the folders of the certificates that a renewal makes
#define CERVER_TLS_WATCH_EVENTS				(IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE)

// and the ones of the folder of the authorities, where a file that is removed is a change too
#define CERVER_TLS_WATCH_AUTHORITIES_EVENTS	(CERVER_TLS_WATCH_EVENTS | IN_DELETE | IN_MOVED_FROM)

// the bytes of the events of inotify that are read at once
#define CERVER_TLS_WATCH_BUFFER_SIZE		4096

// the milliseconds of a second, and the nanoseconds of a millisecond
#define CERVER_TLS_MILLISECONDS_PER_SECOND	1000
#define CERVER_TLS_NANOSECONDS_PER_MILLISECOND	1000000

// the wait of a retry doubles each time that it fails
#define CERVER_TLS_RETRY_GROWTH				2

// the name of the thread of the maintenance
#define CERVER_TLS_MAINTENANCE_NAME			"tls-maintenance"

// a poll () of the maintenance that waits forever
#define CERVER_TLS_WAIT_FOREVER				(-1)

// the fds of the maintenance: its two eventfds, and the one of inotify when it watches the files
#define CERVER_TLS_MAINTENANCE_FDS			3
#define CERVER_TLS_MAINTENANCE_WAKE_FDS		2
#define CERVER_TLS_MAINTENANCE_WAKE			0
#define CERVER_TLS_MAINTENANCE_RETRY		1
#define CERVER_TLS_MAINTENANCE_WATCH		2

// the signals and the eventfds of the TLS that reload with one: the handler only writes the ones of its signal
static u64 cerver_tls_signal_slots[CERVER_TLS_SIGNAL_SLOTS];

// a signal that reloads, the cervers that use it and the handler that the process had for it
typedef struct CerverTlsSignal {

	int number;
	unsigned int users;
	struct sigaction previous;

} CerverTlsSignal;

static pthread_mutex_t cerver_tls_signals_mutex = PTHREAD_MUTEX_INITIALIZER;
static CerverTlsSignal cerver_tls_signals[CERVER_TLS_SIGNALS_MAX];

static i64 cerver_tls_now_milliseconds (void) {

	struct timespec now;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((i64) now.tv_sec * CERVER_TLS_MILLISECONDS_PER_SECOND)
		+ (now.tv_nsec / CERVER_TLS_NANOSECONDS_PER_MILLISECOND);

}

static void cerver_tls_wake (const int fd) {

	const u64 one = 1;
	if (fd >= 0) (void) !write (fd, &one, sizeof (one));

}

#pragma region settings

static CerverTls *cerver_tls_create (TlsSettings *settings) {

	CerverTls *tls = (CerverTls *) calloc (1, sizeof (CerverTls));
	if (tls) {
		tls->settings = settings;
		tls->wake_fd = -1;
		tls->retry_fd = -1;
		tls->reload_debounce_milliseconds = TLS_RELOAD_DEBOUNCE_MILLISECONDS_DEFAULT;

		(void) pthread_mutex_init (&tls->mutex, NULL);
		(void) pthread_mutex_init (&tls->reload_mutex, NULL);
		(void) pthread_cond_init (&tls->reloads_ended, NULL);
	}

	return tls;

}

void cerver_tls_delete (void *tls_ptr) {

	CerverTls *tls = (CerverTls *) tls_ptr;
	if (tls) {
		tls_handshakes_delete (tls->handshakes);

		cerver_crypto_provider_tls_context_release (tls->context);
		tls_settings_delete (tls->frozen);
		tls_settings_delete (tls->settings);

		(void) pthread_mutex_destroy (&tls->mutex);
		(void) pthread_mutex_destroy (&tls->reload_mutex);
		(void) pthread_cond_destroy (&tls->reloads_ended);

		free (tls);
	}

}

// the cerver started with it and has not ended it: the copy of its settings and its certificates are there, and
// its maintenance runs. Another reload can be replacing its certificates meanwhile
static bool cerver_tls_is_started (CerverTls *tls) {

	(void) pthread_mutex_lock (&tls->mutex);
	const bool started = tls->started && (tls->context != NULL);
	(void) pthread_mutex_unlock (&tls->mutex);

	return started;

}

static void cerver_tls_set_started (CerverTls *tls, const bool started) {

	(void) pthread_mutex_lock (&tls->mutex);
	tls->started = started;
	(void) pthread_mutex_unlock (&tls->mutex);

}

// a cerver that stopped and was not torn down still has the thread of the maintenance of the TLS that it started
// with: it is not replaced
static bool cerver_tls_can_change (const Cerver *cerver, CerverTls *tls) {

	return !cerver_is_running (cerver) && !(tls && cerver_tls_is_started (tls));

}

static void cerver_tls_maintenance_stop (CerverTls *tls);

// one that did not start, or that ended: what a start that failed left of its maintenance is closed
static void cerver_tls_discard (CerverTls *tls) {

	if (tls) cerver_tls_maintenance_stop (tls);

	cerver_tls_delete (tls);

}

u8 cerver_set_tls (Cerver *cerver, TlsSettings *settings) {

	u8 retval = 1;

	const bool valid = cerver && settings && (cerver->protocol == PROTOCOL_TCP)
		&& cerver_tls_can_change (cerver, cerver->tls);

	CerverTls *tls = valid ? cerver_tls_create (settings) : NULL;
	if (tls) {
		cerver_tls_discard (cerver->tls);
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

CerverTls *cerver_tls_of (const Cerver *cerver) {

	return cerver ? cerver->tls : NULL;

}

// the settings of the reloads are the ones of before the start, as the others: the copy of the settings is there
// once the cerver started
static bool cerver_tls_is_before_start (const Cerver *cerver, const CerverTls *tls) {

	return tls && !tls->frozen && !cerver_is_running (cerver);

}

static u8 cerver_tls_reload_signal_set (const Cerver *cerver, CerverTls *tls, const int signal_number) {

	const bool sets = cerver_tls_is_before_start (cerver, tls);
	if (sets) tls->reload_signal = signal_number;

	return sets ? 0 : 1;

}

void cerver_tls_set_reload_signal (Cerver *cerver, const int signal_number) {

	(void) cerver_tls_reload_signal_set (cerver, cerver_tls_of (cerver), signal_number);

}

static u8 cerver_tls_reload_watch_set (
	const Cerver *cerver, CerverTls *tls, const bool enable, const unsigned int debounce_milliseconds
) {

	const bool sets = cerver_tls_is_before_start (cerver, tls);
	if (sets) {
		tls->reload_watch = enable;
		tls->reload_debounce_milliseconds = debounce_milliseconds ?
			debounce_milliseconds : TLS_RELOAD_DEBOUNCE_MILLISECONDS_DEFAULT;
	}

	return sets ? 0 : 1;

}

void cerver_tls_set_reload_watch (
	Cerver *cerver, const bool enable, const unsigned int debounce_milliseconds
) {

	(void) cerver_tls_reload_watch_set (cerver, cerver_tls_of (cerver), enable, debounce_milliseconds);

}

const TlsSettings *cerver_tls_settings (const CerverTls *tls) {

	return tls->frozen;

}

TlsCounters *cerver_tls_counters (CerverTls *tls) {

	return &tls->counters;

}

void cerver_tls_reject (CerverTls *tls) {

	tls_counter_add (&tls->counters.stats.failures[TLS_FAILURE_REJECTED], 1);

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

// the TLS that belongs to a listener, NULL when it uses the one of its cerver
static CerverTls *cerver_listener_tls_own (const Cerver *cerver, const u32 listener_id) {

	const CerverListenerTls *choice = cerver ? cerver_listener_tls_choice (cerver, listener_id) : NULL;

	return choice ? choice->own : NULL;

}

// the choice of a listener that can still change: the connections of a cerver that runs use its TLS
static CerverListenerTls *cerver_listener_tls_choice_get (const Cerver *cerver, const u32 listener_id) {

	CerverListenerTls *choice = cerver ? cerver_listener_tls_choice (cerver, listener_id) : NULL;

	// a listener without its own TLS has no thread that tells that the cerver started, and its socket does: the
	// loops of a cerver that stops can still take a connection of it
	const bool can_change = choice && (cerver_listener_get_sock (cerver, listener_id) < 0)
		&& cerver_tls_can_change (cerver, choice->own);

	return can_change ? choice : NULL;

}

bool cerver_tls_any (const Cerver *cerver) {

	bool any = cerver_has_tls (cerver);

	const u32 n_listeners = cerver_get_n_listeners (cerver);
	for (u32 id = CERVER_LISTENER_MAIN; (id < n_listeners) && !any; id++) {
		any = (cerver_listener_tls_own (cerver, id) != NULL);
	}

	return any;

}

u8 cerver_listener_set_tls (Cerver *cerver, const u32 listener_id, TlsSettings *settings) {

	u8 retval = 1;

	CerverListenerTls *choice = (cerver && settings && (cerver->protocol == PROTOCOL_TCP)) ?
		cerver_listener_tls_choice_get (cerver, listener_id) : NULL;

	CerverTls *tls = choice ? cerver_tls_create (settings) : NULL;
	if (tls) {
		(void) snprintf (tls->label, CERVER_TLS_LABEL_SIZE, CERVER_TLS_LABEL_FORMAT, listener_id);
		(void) snprintf (
			settings->session_context, TLS_SESSION_CONTEXT_SIZE, CERVER_TLS_SESSION_CONTEXT_FORMAT, listener_id
		);

		cerver_tls_discard (choice->own);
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
		cerver_tls_discard (choice->own);
		choice->own = NULL;
		choice->disabled = true;
	}

	return choice ? 0 : 1;

}

bool cerver_listener_has_tls (const Cerver *cerver, const u32 listener_id) {

	return cerver && cerver_listener_tls (cerver, listener_id);

}

u8 cerver_listener_tls_set_reload_signal (Cerver *cerver, const u32 listener_id, const int signal_number) {

	return cerver_tls_reload_signal_set (cerver, cerver_listener_tls_own (cerver, listener_id), signal_number);

}

u8 cerver_listener_tls_set_reload_watch (
	Cerver *cerver, const u32 listener_id, const bool enable, const unsigned int debounce_milliseconds
) {

	return cerver_tls_reload_watch_set (
		cerver, cerver_listener_tls_own (cerver, listener_id), enable, debounce_milliseconds
	);

}

#pragma endregion

#pragma region context

CryptoTlsContext *cerver_tls_context_get (CerverTls *tls) {

	(void) pthread_mutex_lock (&tls->mutex);
	CryptoTlsContext *context = cerver_crypto_provider_tls_context_reference (tls->context);
	(void) pthread_mutex_unlock (&tls->mutex);

	return context;

}

// the new context replaces the current one: the connections that are alive keep their reference to the previous one
// takes the reference of the caller, that can not use the context afterwards: another reload can release it
static void cerver_tls_context_set (CerverTls *tls, CryptoTlsContext *context) {

	(void) pthread_mutex_lock (&tls->mutex);
	CryptoTlsContext *previous = tls->context;
	tls->context = context;
	(void) pthread_mutex_unlock (&tls->mutex);

	cerver_crypto_provider_tls_context_release (previous);

}

static u8 cerver_tls_stats_copy (CerverTls *tls, TlsStats *stats) {

	u8 retval = 1;

	if (tls && stats) {
		tls_counters_copy (&tls->counters, stats);

		// from the certificates that serve now, not from the ones of the start
		CryptoTlsContext *context = cerver_tls_context_get (tls);
		stats->certificate_expiry_seconds = cerver_crypto_provider_tls_context_expiry_seconds (context);
		cerver_crypto_provider_tls_context_release (context);

		retval = 0;
	}

	return retval;

}

u8 cerver_tls_get_stats (const Cerver *cerver, TlsStats *stats) {

	return cerver_tls_stats_copy (cerver_tls_of (cerver), stats);

}

u8 cerver_listener_tls_get_stats (const Cerver *cerver, const u32 listener_id, TlsStats *stats) {

	return cerver_tls_stats_copy (cerver ? cerver_listener_tls (cerver, listener_id) : NULL, stats);

}

// from the copy of the settings of the start: the files are read again, the settings are not
static CryptoTlsContext *cerver_tls_context_build (const Cerver *cerver, const CerverTls *tls) {

	char error[TLS_ERROR_SIZE] = { 0 };

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (
		tls->frozen, true, cerver->type == CERVER_TYPE_WEB, error, sizeof (error)
	);

	if (!context) cerver_log_error ("Cerver %s%s TLS - %s", cerver->info->name, tls->label, error);

	return context;

}

// asks for the OCSP answers of a context, it can take the seconds of the responder. The next time is the one of the
// current context: another one that a reload replaced meanwhile does not move it
static void cerver_tls_ocsp_refresh (CerverTls *tls, CryptoTlsContext *context) {

	time_t next = 0;
	const u8 result = cerver_crypto_provider_tls_context_refresh_ocsp (context, &next);

	(void) pthread_mutex_lock (&tls->mutex);
	if (tls->context == context) tls->ocsp_at = next ? (time (NULL) + next) : 0;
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

// a reload that failed is tried again, each time after a longer wait; one that ended well forgets it
static void cerver_tls_retry_update (CerverTls *tls, const bool failed) {

	(void) pthread_mutex_lock (&tls->mutex);

	if (failed) {
		const unsigned int wait = tls->retry_pending ?
			(tls->retry_wait_milliseconds * CERVER_TLS_RETRY_GROWTH) : TLS_RELOAD_RETRY_MILLISECONDS_MIN;

		tls->retry_wait_milliseconds = (wait > TLS_RELOAD_RETRY_MILLISECONDS_MAX) ?
			TLS_RELOAD_RETRY_MILLISECONDS_MAX : wait;
		tls->retry_at = cerver_tls_now_milliseconds () + tls->retry_wait_milliseconds;
		tls->retry_pending = true;
	}

	else {
		tls->retry_pending = false;
	}

	(void) pthread_mutex_unlock (&tls->mutex);

	// the maintenance waits again, with or without the retry
	cerver_tls_wake (tls->retry_fd);

}

// reads the files and gives the new certificates to the new connections, one reload at a time
// returns the new context with a reference for the caller, NULL when the previous certificates were kept
static CryptoTlsContext *cerver_tls_context_replace (const Cerver *cerver, CerverTls *tls) {

	(void) pthread_mutex_lock (&tls->reload_mutex);

	CryptoTlsContext *context = cerver_tls_context_build (cerver, tls);
	if (context) {
		// the tickets of before are still taken: only this reload writes the context, so its keys are the last ones
		cerver_crypto_provider_tls_context_ticket_keys_inherit (context, tls->context);

		cerver_tls_context_set (tls, cerver_crypto_provider_tls_context_reference (context));
	}

	else {
		tls_counter_add (&tls->counters.stats.reload_failures, 1);
	}

	cerver_tls_retry_update (tls, context == NULL);

	// at the end: who sees it counted already gets the new certificates, and can replace the files again
	if (context) tls_counter_add (&tls->counters.stats.reloads, 1);

	(void) pthread_mutex_unlock (&tls->reload_mutex);

	return context;

}

// returns the new context with a reference for the caller, NULL when the previous certificates were kept
static CryptoTlsContext *cerver_tls_context_renew (const Cerver *cerver, CerverTls *tls) {

	CryptoTlsContext *context = cerver_tls_context_replace (cerver, tls);

	if (context) cerver_log_success ("Cerver %s%s reloaded its certificates", cerver->info->name, tls->label);
	else cerver_log_warning ("Cerver %s%s kept its previous certificates", cerver->info->name, tls->label);

	return context;

}

// takes the reference of the caller. Without the mutex: another reload does not wait for the responder, and each
// one asks for its own context. A cerver that ends does not ask: its end waits for the reload
static void cerver_tls_context_staple (CerverTls *tls, CryptoTlsContext *context) {

	if (context) {
		if (!__atomic_load_n (&tls->stopping, __ATOMIC_ACQUIRE)) {
			cerver_tls_ocsp_refresh (tls, context);

			// the maintenance waits again, until the next answers of the new certificates
			cerver_tls_wake (tls->retry_fd);
		}

		cerver_crypto_provider_tls_context_release (context);
	}

}

// a reload of the application is counted while it runs, from the same look that finds the TLS started: the end
// either sees it and waits for it, or it does not begin
static bool cerver_tls_reload_begin (CerverTls *tls) {

	(void) pthread_mutex_lock (&tls->mutex);

	const bool begins = tls->started && (tls->context != NULL);
	if (begins) tls->reloads_running += 1;

	(void) pthread_mutex_unlock (&tls->mutex);

	return begins;

}

// the TLS can be deleted as soon as the mutex is released
static void cerver_tls_reload_finish (CerverTls *tls) {

	(void) pthread_mutex_lock (&tls->mutex);

	tls->reloads_running -= 1;
	if (!tls->reloads_running) (void) pthread_cond_broadcast (&tls->reloads_ended);

	(void) pthread_mutex_unlock (&tls->mutex);

}

// the TLS is not started anymore, so no other reload begins meanwhile
static void cerver_tls_reloads_wait (CerverTls *tls) {

	(void) pthread_mutex_lock (&tls->mutex);

	while (tls->reloads_running) {
		(void) pthread_cond_wait (&tls->reloads_ended, &tls->mutex);
	}

	(void) pthread_mutex_unlock (&tls->mutex);

}

// the reload of one TLS, from the ones of a cerver that are reloaded together
typedef struct CerverTlsReload {

	CerverTls *tls;
	// the new one, until its answer of OCSP is asked for
	CryptoTlsContext *context;

} CerverTlsReload;

// begins the reload of a TLS, returns 0 when it began or without a TLS, 1 when it is not started
static u8 cerver_tls_reloads_add (CerverTls *tls, CerverTlsReload *reloads, unsigned int *n_reloads) {

	const bool begins = tls && cerver_tls_reload_begin (tls);
	if (begins) {
		reloads[*n_reloads].tls = tls;
		*n_reloads += 1;
	}

	return (tls && !begins) ? 1 : 0;

}

// begins a reload of every TLS of a cerver, returns 0 when all of them began, 1 when one is not started
static u8 cerver_tls_reloads_begin (const Cerver *cerver, CerverTlsReload *reloads, unsigned int *n_reloads) {

	u8 errors = cerver_tls_reloads_add (cerver_tls_of (cerver), reloads, n_reloads);

	const u32 n_listeners = cerver_get_n_listeners (cerver);
	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		errors |= cerver_tls_reloads_add (cerver_listener_tls_own (cerver, id), reloads, n_reloads);
	}

	return errors;

}

// returns 0 when all of them have their new certificates, 1 when one kept the previous ones
static u8 cerver_tls_reloads_run (const Cerver *cerver, CerverTlsReload *reloads, const unsigned int n_reloads) {

	u8 errors = 0;

	// the new certificates of a listener do not wait for the OCSP responders of the others
	for (unsigned int index = 0; index < n_reloads; index++) {
		reloads[index].context = cerver_tls_context_renew (cerver, reloads[index].tls);
		if (!reloads[index].context) errors = 1;
	}

	for (unsigned int index = 0; index < n_reloads; index++) {
		cerver_tls_context_staple (reloads[index].tls, reloads[index].context);

		cerver_tls_reload_finish (reloads[index].tls);
	}

	return errors;

}

u8 cerver_tls_reload (Cerver *cerver) {

	u8 errors = 1;

	// the one of the cerver and the ones of its listeners
	CerverTlsReload *reloads = (cerver && cerver_tls_any (cerver)) ?
		(CerverTlsReload *) calloc ((size_t) cerver_get_n_listeners (cerver) + 1, sizeof (CerverTlsReload)) : NULL;

	if (reloads) {
		// all of them begin before the first one runs: the end of the cerver waits for each one, so the cerver is
		// there until the last one finishes
		unsigned int n_reloads = 0;
		errors = cerver_tls_reloads_begin (cerver, reloads, &n_reloads);
		errors |= cerver_tls_reloads_run (cerver, reloads, n_reloads);

		free (reloads);
	}

	return errors;

}

#pragma endregion

#pragma region connections

CerverTls *cerver_connection_tls (const Cerver *cerver, const Connection *connection) {

	return cerver_listener_tls (cerver, connection_get_listener (connection));

}

#pragma endregion

#pragma region signal

static u64 cerver_tls_signal_slot (const int fd, const int signal_number) {

	return ((u64) (u32) signal_number << CERVER_TLS_SIGNAL_SHIFT) | (u32) fd;

}

static void cerver_tls_signal_handler (int signal_number) {

	const int saved = errno;

	const u64 one = 1;
	for (unsigned int index = 0; index < CERVER_TLS_SIGNAL_SLOTS; index++) {
		const u64 slot = __atomic_load_n (&cerver_tls_signal_slots[index], __ATOMIC_ACQUIRE);

		// another TLS can reload with another signal; no signal is 0, so a free slot is never the one of this one
		if ((slot >> CERVER_TLS_SIGNAL_SHIFT) == (u64) (u32) signal_number) {
			(void) !write ((int) (u32) slot, &one, sizeof (one));
		}
	}

	errno = saved;

}

// the entry of a signal, or a free one for it; NULL when there is no room
static CerverTlsSignal *cerver_tls_signal_entry (const int signal_number) {

	CerverTlsSignal *entry = NULL;

	for (unsigned int index = 0; index < CERVER_TLS_SIGNALS_MAX; index++) {
		CerverTlsSignal *candidate = &cerver_tls_signals[index];
		if (candidate->users && (candidate->number == signal_number)) return candidate;
		if (!candidate->users && !entry) entry = candidate;
	}

	return entry;

}

// the first cerver of a signal sets the handler and keeps the one that the process had
static bool cerver_tls_signal_handle (const int signal_number) {

	bool handled = false;

	(void) pthread_mutex_lock (&cerver_tls_signals_mutex);

	CerverTlsSignal *entry = cerver_tls_signal_entry (signal_number);
	if (entry && entry->users) {
		entry->users += 1;
		handled = true;
	}

	else if (entry) {
		struct sigaction action;
		(void) memset (&action, 0, sizeof (struct sigaction));
		action.sa_handler = cerver_tls_signal_handler;
		action.sa_flags = SA_RESTART;
		(void) sigemptyset (&action.sa_mask);

		if (!sigaction (signal_number, &action, &entry->previous)) {
			entry->number = signal_number;
			entry->users = 1;
			handled = true;
		}
	}

	(void) pthread_mutex_unlock (&cerver_tls_signals_mutex);

	return handled;

}

// the last cerver of a signal gives it back the handler that the process had
static void cerver_tls_signal_release (const int signal_number) {

	(void) pthread_mutex_lock (&cerver_tls_signals_mutex);

	CerverTlsSignal *entry = cerver_tls_signal_entry (signal_number);
	if (entry && entry->users && (entry->number == signal_number)) {
		entry->users -= 1;
		if (!entry->users) (void) sigaction (signal_number, &entry->previous, NULL);
	}

	(void) pthread_mutex_unlock (&cerver_tls_signals_mutex);

}

// returns true when the slot was there
static bool cerver_tls_signal_free (const u64 slot) {

	bool freed = false;

	for (unsigned int index = 0; index < CERVER_TLS_SIGNAL_SLOTS; index++) {
		u64 expected = slot;
		if (__atomic_compare_exchange_n (
			&cerver_tls_signal_slots[index], &expected, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		)) freed = true;
	}

	return freed;

}

static bool cerver_tls_signal_register (const int fd, const int signal_number) {

	bool registered = false;

	const u64 slot = cerver_tls_signal_slot (fd, signal_number);

	for (unsigned int index = 0; !registered && (index < CERVER_TLS_SIGNAL_SLOTS); index++) {
		u64 expected = 0;
		registered = __atomic_compare_exchange_n (
			&cerver_tls_signal_slots[index], &expected, slot, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		);
	}

	if (registered && !cerver_tls_signal_handle (signal_number)) {
		(void) cerver_tls_signal_free (slot);

		registered = false;
	}

	return registered;

}

// the handler never writes the eventfd again, and the signal has the handler of before: only then the eventfd can
// be closed, a handler that still ran would write the fd of someone else
static void cerver_tls_signal_unregister (const int fd, const int signal_number) {

	// without a signal there is no slot: the one of a signal 0 would be the bits of its fd
	if (signal_number && cerver_tls_signal_free (cerver_tls_signal_slot (fd, signal_number))) {
		cerver_tls_signal_release (signal_number);
	}

}

#pragma endregion

#pragma region watch

// watches the folder of a file, a renewal replaces the file; returns false when it can not be watched
static bool cerver_tls_watch_file (const int fd, const char *path) {

	bool watched = false;

	char *copy = strdup (path);
	if (copy) {
		watched = (inotify_add_watch (fd, dirname (copy), CERVER_TLS_WATCH_EVENTS) >= 0);
		free (copy);
	}

	return watched;

}

// what a path of the settings needs: nothing without it or for the URI of a key store
static bool cerver_tls_watch_path (const int fd, const char *path) {

	return !path || tls_settings_key_is_uri (path) || cerver_tls_watch_file (fd, path);

}

// the folders of the certificates, of their keys, of the authorities and of the keys of the tickets
// returns the fd of inotify, -1 when one of them can not be watched
static int cerver_tls_watch_create (const Cerver *cerver, const CerverTls *tls) {

	const TlsSettings *settings = tls->frozen;

	int fd = inotify_init1 (IN_NONBLOCK | IN_CLOEXEC);

	bool watched = (fd >= 0);

	for (size_t index = 0; watched && (index < settings->n_certificates); index++) {
		const TlsCertificatePaths *paths = &settings->certificates[index];
		watched = cerver_tls_watch_path (fd, paths->chain) && cerver_tls_watch_path (fd, paths->key);
	}

	if (watched) {
		watched = cerver_tls_watch_path (fd, settings->ca_file)
			&& cerver_tls_watch_path (fd, settings->ticket_keys_file)
			// the last one: its events replace the ones of the same folder
			&& (
				!settings->ca_path
				|| (inotify_add_watch (fd, settings->ca_path, CERVER_TLS_WATCH_AUTHORITIES_EVENTS) >= 0)
			);
	}

	if (!watched) {
		cerver_log_error (
			"Cerver %s%s TLS - the files of its certificates can not be watched", cerver->info->name, tls->label
		);

		if (fd >= 0) (void) close (fd);
		fd = -1;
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

// what the thread of the maintenance waits for: the stop, a signal, a change of the files, the retry of a reload,
// the next OCSP answers and the next rotation of the keys of the tickets
typedef struct CerverTlsMaintenance {

	Cerver *cerver;
	CerverTls *tls;
	int watch_fd;

	// a change of the files waits for the debounce, and never more than its maximum since the first change
	bool reload_pending;
	i64 reload_at;
	i64 reload_latest;

	time_t tickets_at;

} CerverTlsMaintenance;

// the milliseconds until a time of the wall clock, never negative
static i64 cerver_tls_until_seconds (const time_t at) {

	const i64 left = ((i64) (at - time (NULL))) * CERVER_TLS_MILLISECONDS_PER_SECOND;

	return (left < 0) ? 0 : left;

}

// returns when the retry of a reload runs, in the milliseconds of the monotonic clock; false without one
static bool cerver_tls_retry_get (CerverTls *tls, i64 *at) {

	(void) pthread_mutex_lock (&tls->mutex);
	const bool pending = tls->retry_pending;
	*at = tls->retry_at;
	(void) pthread_mutex_unlock (&tls->mutex);

	return pending;

}

// the earliest of the waits, false when there was none
static bool cerver_tls_earliest (const bool waits, i64 *timeout, const i64 candidate) {

	if (!waits || (candidate < *timeout)) *timeout = candidate;

	return true;

}

// the milliseconds until the next thing that the maintenance does
static int cerver_tls_maintenance_timeout (const CerverTlsMaintenance *maintenance) {

	bool waits = false;
	i64 timeout = 0;

	const i64 now = cerver_tls_now_milliseconds ();

	if (maintenance->reload_pending) waits = cerver_tls_earliest (waits, &timeout, maintenance->reload_at - now);

	i64 retry_at = 0;
	if (cerver_tls_retry_get (maintenance->tls, &retry_at)) {
		waits = cerver_tls_earliest (waits, &timeout, retry_at - now);
	}

	const time_t ocsp_at = cerver_tls_ocsp_at_get (maintenance->tls);
	if (ocsp_at) waits = cerver_tls_earliest (waits, &timeout, cerver_tls_until_seconds (ocsp_at));

	if (maintenance->tickets_at) {
		waits = cerver_tls_earliest (waits, &timeout, cerver_tls_until_seconds (maintenance->tickets_at));
	}

	if (timeout < 0) timeout = 0;
	if (timeout > INT_MAX) timeout = INT_MAX;

	return waits ? (int) timeout : CERVER_TLS_WAIT_FOREVER;

}

static void cerver_tls_maintenance_ocsp (CerverTls *tls) {

	// a reload that replaces the context meanwhile asks for its own answers, and sets their next time
	(void) pthread_mutex_lock (&tls->mutex);
	tls->ocsp_at = 0;
	(void) pthread_mutex_unlock (&tls->mutex);

	CryptoTlsContext *context = cerver_tls_context_get (tls);

	cerver_tls_ocsp_refresh (tls, context);

	cerver_crypto_provider_tls_context_release (context);

}

// the keys of the tickets rotate here, with the clock of this thread: never while a ticket is made
static void cerver_tls_maintenance_tickets (CerverTlsMaintenance *maintenance) {

	CryptoTlsContext *context = cerver_tls_context_get (maintenance->tls);

	const time_t now = time (NULL);
	const time_t next = cerver_crypto_provider_tls_context_ticket_keys_refresh (context, now);
	maintenance->tickets_at = next ? (now + next) : 0;

	cerver_crypto_provider_tls_context_release (context);

}

// a change of the files waits for the debounce, so both the certificate and the key are there; files that never
// stop changing do not hold the reload forever
static void cerver_tls_maintenance_schedule_reload (CerverTlsMaintenance *maintenance) {

	const i64 now = cerver_tls_now_milliseconds ();

	if (!maintenance->reload_pending) {
		maintenance->reload_pending = true;
		maintenance->reload_latest = now + TLS_RELOAD_DEBOUNCE_MILLISECONDS_MAX;
	}

	const i64 at = now + maintenance->tls->reload_debounce_milliseconds;
	maintenance->reload_at = (at > maintenance->reload_latest) ? maintenance->reload_latest : at;

}

static void cerver_tls_maintenance_due (CerverTlsMaintenance *maintenance) {

	CerverTls *tls = maintenance->tls;

	const i64 now = cerver_tls_now_milliseconds ();

	i64 retry_at = 0;
	const bool retry = cerver_tls_retry_get (tls, &retry_at) && (now >= retry_at);

	if ((maintenance->reload_pending && (now >= maintenance->reload_at)) || retry) {
		maintenance->reload_pending = false;
		cerver_tls_context_staple (tls, cerver_tls_context_renew (maintenance->cerver, tls));
	}

	const time_t ocsp_at = cerver_tls_ocsp_at_get (tls);
	if (ocsp_at && (time (NULL) >= ocsp_at)) cerver_tls_maintenance_ocsp (tls);

	if (maintenance->tickets_at && (time (NULL) >= maintenance->tickets_at)) {
		cerver_tls_maintenance_tickets (maintenance);
	}

}

static void cerver_tls_maintenance_events (CerverTlsMaintenance *maintenance, const struct pollfd *fds) {

	CerverTls *tls = maintenance->tls;

	u64 value = 0;

	if (fds[CERVER_TLS_MAINTENANCE_WAKE].revents & POLLIN) {
		(void) !read (tls->wake_fd, &value, sizeof (value));

		// a signal reloads at once
		if (!__atomic_load_n (&tls->stopping, __ATOMIC_ACQUIRE)) {
			cerver_tls_context_staple (tls, cerver_tls_context_renew (maintenance->cerver, tls));
		}
	}

	// only to wait again: a reload changed what the retry waits for
	if (fds[CERVER_TLS_MAINTENANCE_RETRY].revents & POLLIN) (void) !read (tls->retry_fd, &value, sizeof (value));

	if (
		(maintenance->watch_fd >= 0)
		&& (fds[CERVER_TLS_MAINTENANCE_WATCH].revents & POLLIN)
		&& cerver_tls_watch_drain (maintenance->watch_fd)
	) {
		cerver_tls_maintenance_schedule_reload (maintenance);
	}

}

static void *cerver_tls_maintenance_thread (void *maintenance_ptr) {

	CerverTlsMaintenance *maintenance = (CerverTlsMaintenance *) maintenance_ptr;
	CerverTls *tls = maintenance->tls;

	(void) thread_set_name ("%s", CERVER_TLS_MAINTENANCE_NAME);
	(void) cerver_thread_enter (maintenance->cerver);

	while (!__atomic_load_n (&tls->stopping, __ATOMIC_ACQUIRE)) {
		struct pollfd fds[CERVER_TLS_MAINTENANCE_FDS] = {
			{ tls->wake_fd, POLLIN, 0 },
			{ tls->retry_fd, POLLIN, 0 },
			{ maintenance->watch_fd, POLLIN, 0 }
		};

		// without the watch only the eventfds are waited
		const nfds_t n_fds = (maintenance->watch_fd >= 0) ? CERVER_TLS_MAINTENANCE_FDS : CERVER_TLS_MAINTENANCE_WAKE_FDS;
		const int ready = poll (fds, n_fds, cerver_tls_maintenance_timeout (maintenance));

		if (ready > 0) cerver_tls_maintenance_events (maintenance, fds);

		if (!__atomic_load_n (&tls->stopping, __ATOMIC_ACQUIRE)) cerver_tls_maintenance_due (maintenance);
	}

	if (maintenance->watch_fd >= 0) (void) close (maintenance->watch_fd);
	free (maintenance);

	return NULL;

}

// the eventfds and the watch of the maintenance; returns false when one of them could not be made
static bool cerver_tls_maintenance_prepare (Cerver *cerver, CerverTls *tls, CerverTlsMaintenance *maintenance) {

	maintenance->cerver = cerver;
	maintenance->tls = tls;
	maintenance->watch_fd = -1;

	tls->wake_fd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);
	tls->retry_fd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);

	bool prepared = (tls->wake_fd >= 0) && (tls->retry_fd >= 0);

	if (prepared && tls->reload_watch) {
		maintenance->watch_fd = cerver_tls_watch_create (cerver, tls);
		prepared = (maintenance->watch_fd >= 0);
	}

	if (prepared && tls->reload_signal && !cerver_tls_signal_register (tls->wake_fd, tls->reload_signal)) {
		cerver_log_error ("Cerver %s%s TLS - the reload signal could not be set", cerver->info->name, tls->label);
		prepared = false;
	}

	return prepared;

}

static u8 cerver_tls_maintenance_start (Cerver *cerver, CerverTls *tls) {

	u8 retval = 1;

	__atomic_store_n (&tls->stopping, false, __ATOMIC_RELEASE);

	CerverTlsMaintenance *maintenance = (CerverTlsMaintenance *) calloc (1, sizeof (CerverTlsMaintenance));
	if (maintenance && cerver_tls_maintenance_prepare (cerver, tls, maintenance)) {
		// the first OCSP answers are asked for at once by the thread: a responder that does not answer never holds
		// the start, and the first handshakes go without a staple
		(void) pthread_mutex_lock (&tls->mutex);
		tls->ocsp_at = tls->frozen->ocsp_stapling ? time (NULL) : 0;
		(void) pthread_mutex_unlock (&tls->mutex);

		// the thread asks the context when its keys rotate
		maintenance->tickets_at = time (NULL);

		if (!thread_create_joinable (&tls->maintenance, cerver_tls_maintenance_thread, maintenance)) {
			tls->maintenance_running = true;
			retval = 0;
		}
	}

	if (retval && maintenance) {
		if (maintenance->watch_fd >= 0) (void) close (maintenance->watch_fd);
		free (maintenance);
	}

	return retval;

}

static void cerver_tls_maintenance_close (int *fd) {

	if (*fd >= 0) (void) close (*fd);
	*fd = -1;

}

static void cerver_tls_maintenance_stop (CerverTls *tls) {

	// before the eventfd is closed: the handler does not have it and the signal is the one of before
	if (tls->wake_fd >= 0) cerver_tls_signal_unregister (tls->wake_fd, tls->reload_signal);

	if (tls->maintenance_running) {
		__atomic_store_n (&tls->stopping, true, __ATOMIC_RELEASE);
		cerver_tls_wake (tls->wake_fd);

		(void) pthread_join (tls->maintenance, NULL);
		tls->maintenance_running = false;
	}

	// after the join, so both waits run at once; before the eventfds are closed, a reload writes one of them
	cerver_tls_reloads_wait (tls);

	cerver_tls_maintenance_close (&tls->wake_fd);
	cerver_tls_maintenance_close (&tls->retry_fd);

}

#pragma endregion

#pragma region lifecycle

// the settings that the cerver runs with: a copy, so what the application does with its own afterwards changes
// nothing. The protocols of the cerver are the ones of the copy
static bool cerver_tls_settings_freeze (CerverTls *tls) {

	tls_settings_delete (tls->frozen);
	tls->frozen = tls_settings_clone (tls->settings);

	return (tls->frozen != NULL);

}

// takes a protocol out of the protocols of ALPN of some settings, that are theirs to change
// returns how many protocols are left
static unsigned int cerver_tls_alpn_remove (TlsSettings *settings, const char *protocol) {

	unsigned int left = 0;

	const size_t length = strlen (protocol);

	const char *read = settings->alpn;
	char *write = settings->alpn;

	while (*read) {
		const char *end = strchr (read, CERVER_TLS_ALPN_SEPARATOR);
		const size_t size = end ? (size_t) (end - read) : strlen (read);

		if ((size != length) || memcmp (read, protocol, length)) {
			if (left) *write++ = CERVER_TLS_ALPN_SEPARATOR;

			(void) memmove (write, read, size);
			write += size;

			left += 1;
		}

		read += size + (end ? 1 : 0);
	}

	*write = '\0';

	return left;

}

// the protocols of the handshake of a web cerver (ALPN), in the copy of its settings, so its reloads keep them.
// One that serves HTTP/2 offers it before HTTP/1.1 when its settings have no protocols of their own; the ones
// that they have are kept as they are. One that does not serve HTTP/2 never offers it, whatever its settings
// say, so no client chooses a protocol that it would not be answered in: one that only offered HTTP/2 does not
// start
static bool cerver_tls_settings_protocols (const Cerver *cerver, CerverTls *tls) {

	bool retval = true;

	TlsSettings *settings = tls->frozen;

	if (cerver->type == CERVER_TYPE_WEB) {
		const bool http2 = cerver_http_get_http2 ((const CerverHttp *) cerver->cerver_data);

		if (http2 && !settings->alpn) {
			retval = !tls_settings_set_alpn (settings, CERVER_TLS_ALPN_WEB_HTTP2);
		}

		else if (!http2 && settings->alpn && strstr (settings->alpn, TLS_ALPN_HTTP2)) {
			const size_t before = strlen (settings->alpn);

			retval = cerver_tls_alpn_remove (settings, TLS_ALPN_HTTP2) > 0;

			if (!retval) {
				cerver_log_error (
					"Cerver %s%s TLS - HTTP/2 is the only protocol of its handshake and the cerver does not serve it",
					cerver->info->name, tls->label
				);
			}

			else if (strlen (settings->alpn) != before) {
				cerver_log_warning (
					"Cerver %s%s does not serve HTTP/2: it is not offered in its handshake", cerver->info->name, tls->label
				);
			}
		}
	}

	return retval;

}

// what a cerver has that does not work with TLS yet: each one reads its connections in threads that do not know
// about what a session keeps
// returns its name, NULL when the cerver can start with TLS
static const char *cerver_tls_unsupported (const Cerver *cerver) {

	const char *unsupported = NULL;

	const bool events = (cerver->handler_type == CERVER_HANDLER_TYPE_EVENTS);

	if (cerver->type == CERVER_TYPE_GAME) unsupported = CERVER_TLS_UNSUPPORTED_GAME;

	else if (cerver->type == CERVER_TYPE_BALANCER) unsupported = CERVER_TLS_UNSUPPORTED_BALANCER;

	else if (cerver->admin) unsupported = CERVER_TLS_UNSUPPORTED_ADMIN;

	else if ((cerver->type == CERVER_TYPE_WEB) && !events) unsupported = CERVER_TLS_UNSUPPORTED_WEB;

	else if ((cerver->type != CERVER_TYPE_WEB) && events) unsupported = CERVER_TLS_UNSUPPORTED_EVENTS;

	return unsupported;

}

bool cerver_tls_is_served (const Cerver *cerver) {

	const char *unsupported = cerver_tls_unsupported (cerver);
	if (unsupported) {
		cerver_log_error ("Cerver %s can not start - TLS is not supported in %s!", cerver->info->name, unsupported);
	}

	return !unsupported;

}

// no reload begins, and its maintenance ends after what it does now
static void cerver_tls_stop_ask (CerverTls *tls) {

	cerver_tls_set_started (tls, false);

	__atomic_store_n (&tls->stopping, true, __ATOMIC_RELEASE);
	cerver_tls_wake (tls->wake_fd);

}

static void cerver_tls_end_one (Cerver *cerver, CerverTls *tls) {

	cerver_tls_set_started (tls, false);

	tls_handshakes_end (cerver, tls);

	cerver_tls_maintenance_stop (tls);

}

static u8 cerver_tls_start_one (Cerver *cerver, CerverTls *tls) {

	u8 retval = 1;

	// a cerver that failed to start after its TLS did, and starts again: the maintenance of the first time ends
	// before the copy of the settings that it uses is replaced
	if (cerver_tls_is_started (tls)) cerver_tls_end_one (cerver, tls);

	const bool frozen = cerver_tls_settings_freeze (tls) && cerver_tls_settings_protocols (cerver, tls);

	CryptoTlsContext *context = frozen ? cerver_tls_context_build (cerver, tls) : NULL;
	if (context) {
		cerver_tls_context_set (tls, context);

		retval = cerver_tls_maintenance_start (cerver, tls);

		if (!retval) cerver_tls_set_started (tls, true);

		// a web cerver runs its handshakes in its event loops
		if (!retval && (cerver->type != CERVER_TYPE_WEB)) retval = tls_handshakes_start (cerver, tls);
	}

	return retval;

}

u8 cerver_tls_start (Cerver *cerver) {

	u8 errors = 0;

	if (cerver->tls) errors |= cerver_tls_start_one (cerver, cerver->tls);

	// also after an error: the reasons of all of them are logged at once
	const u32 n_listeners = cerver_get_n_listeners (cerver);
	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		CerverTls *own = cerver_listener_tls_own (cerver, id);
		if (own) errors |= cerver_tls_start_one (cerver, own);
	}

	// the ones that started do not reload for a cerver that did not
	if (errors) cerver_tls_end (cerver);

	return errors;

}

// a cerver that ended its TLS has nothing to reload, and can take another one
void cerver_tls_end (Cerver *cerver) {

	const u32 n_listeners = cerver_get_n_listeners (cerver);

	// the maintenance of all of them is asked to stop before the first one is waited for, so it ends at once;
	// the handshakes and the registrations of each one end in its turn
	if (cerver->tls) cerver_tls_stop_ask (cerver->tls);
	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		CerverTls *own = cerver_listener_tls_own (cerver, id);
		if (own) cerver_tls_stop_ask (own);
	}

	if (cerver->tls) cerver_tls_end_one (cerver, cerver->tls);
	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		CerverTls *own = cerver_listener_tls_own (cerver, id);
		if (own) cerver_tls_end_one (cerver, own);
	}

}

#pragma endregion
